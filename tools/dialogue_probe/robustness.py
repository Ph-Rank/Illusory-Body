# SPDX-License-Identifier: GPL-3.0-only
"""Probe dialogue proposals after controlled source encoding and resampling."""

import argparse
from dataclasses import replace
import json
from pathlib import Path
import sys

import numpy as np
from PIL import Image

from evaluate import composite_text, cross_check, draw_masks, file_sha, get_box, original_truth, panel_image, score, sheet, Specimen, write_fixture
from proposal import Box, exact_point_proposal, extend_rows, suggest, suggest_baseline


def cases(dataset, decoded, output, holdout):
    transforms = {
        "reduce75": lambda im: im.resize(tuple(round(axis * .75) for axis in im.size), Image.Resampling.BILINEAR),
        "expand125": lambda im: im.resize(tuple(round(axis * 1.25) for axis in im.size), Image.Resampling.BILINEAR),
        "subpixel-shift": lambda im: im.transform(im.size, Image.Transform.AFFINE, (1, 0, -.42, 0, 1, .37),
                                                  Image.Resampling.BILINEAR),
    }
    if holdout:
        transforms.update({
            "holdout_reduce60": lambda im: im.resize(tuple(round(axis * .60) for axis in im.size), Image.Resampling.BILINEAR),
            "holdout_reduce85": lambda im: im.resize(tuple(round(axis * .85) for axis in im.size), Image.Resampling.BILINEAR),
            "holdout_expand110": lambda im: im.resize(tuple(round(axis * 1.10) for axis in im.size), Image.Resampling.BILINEAR),
            "holdout_expand145": lambda im: im.resize(tuple(round(axis * 1.45) for axis in im.size), Image.Resampling.BILINEAR),
            "holdout_point200": lambda im: im.resize(tuple(axis * 2 for axis in im.size), Image.Resampling.NEAREST),
            "holdout_phase2": lambda im: im.transform(im.size, Image.Transform.AFFINE, (1, 0, .67, 0, 1, -.81),
                                                       Image.Resampling.BILINEAR),
        })
    for original in original_truth(dataset):
        yield replace(original, name=f"{original.name}_clean", category="clean")
        for kind, path in (("clean", original.source), ("crf34", decoded / original.source.name)):
            if kind == "crf34":
                yield replace(original, name=f"{original.name}_{kind}", category=kind, source=path)
            with Image.open(path) as opened:
                frame = opened.convert("RGB")
            for transform, apply in transforms.items():
                result = apply(frame)
                name = f"{original.name}_{kind}_{transform}"
                yield Specimen(name, f"{kind}_{transform}", write_fixture(output, name, result),
                               {layout: apply(mask) for layout, mask in original.truth.items()}, "optional")
    for original in sorted((dataset / "artwork").glob("*.png")):
        with Image.open(original) as opened:
            image = opened.convert("RGB").resize(tuple(axis // 2 for axis in opened.size), Image.Resampling.BOX)
        for transform, apply in transforms.items():
            name = f"{original.stem}_art_only_{transform}"
            yield Specimen(name, "resampled-no-text", write_fixture(output, name, apply(image)), {}, "abstain")


def control_layouts(dataset, output):
    root = Path(__file__).resolve().parents[2]
    sys.path.insert(0, str(root / "tools/visual_bench"))
    from fixtures import font_pair

    fonts = font_pair(None, None)
    labels = [("「ここまで読んだら、次へ。」", .07, .782, 18, 1), ("把这封信收回原处。", .07, .865, 18, 0)]
    specimens, distractors = [], {}
    for index, path in enumerate(sorted((dataset / "artwork").glob("*.png"))):
        with Image.open(path) as opened:
            image = opened.convert("RGB").resize(tuple(axis // 2 for axis in opened.size), Image.Resampling.BOX)
        w, h = image.size
        panel = Box(round(.045 * w), round(.73 * h), round(.96 * w), round(.96 * h))
        background = panel_image(image, [panel], 238)
        body = draw_masks(image.size, labels, fonts)
        bounds = get_box(body)
        hud = draw_masks(image.size, [("歷史　記錄　跳過", (bounds.right + 44) / w, .782, 17, 0)], fonts)
        flat = composite_text(composite_text(background, body, (245, 238, 220)), hud, (222, 209, 226))
        name = f"unseen-{index + 1}-same-row-controls"
        specimens.append(Specimen(name, "nearby-excluded-hud", write_fixture(output, name, flat), {"adv": body}, panel=panel))
        distractors[name] = hud

        doubled = flat.resize((w * 2, h * 2), Image.Resampling.NEAREST)
        # A mutation in the outer art must prevent point-grid normalization.
        color = doubled.getpixel((5, 4))
        doubled.putpixel((5, 4), (color[0] ^ 1, color[1], color[2]))
        name = f"unseen-{index + 1}-near-duplicate"
        specimens.append(Specimen(name, "inexact-point-control", write_fixture(output, name, doubled),
                                  {"adv": body.resize(doubled.size, Image.Resampling.NEAREST)}, "optional"))
    return specimens, distractors


def observed_score(item, proposal, distractors):
    result = score(item, proposal)
    result["draft_unchanged_or_complete"] = proposal.get("proposal") is None or any(
        record.get("fully_contains", False) and kind == proposal["proposal"]["layout"]
        for kind, record in result["coverage"].items())
    if item.name in distractors and proposal.get("proposal"):
        box = Box(*proposal["proposal"]["box"])
        ink = np.asarray(distractors[item.name]) > 0
        result["unrelated_ui_ink_in_proposal"] = int(np.count_nonzero(ink[box.top:box.bottom, box.left:box.right]))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("dataset", "decoded", "work"):
        parser.add_argument(f"--{name}", type=Path, required=True)
    parser.add_argument("--native", type=Path)
    parser.add_argument("--refine", action="store_true", help="Compare an experimental post-proposal row extension")
    parser.add_argument("--exact-point", action="store_true", help="Also recover exactly doubled point-sampled input")
    parser.add_argument("--holdout", action="store_true", help="Include additional phases, ratios and point doubling")
    parser.add_argument("--nearby-controls", action="store_true", help="Probe neighboring non-dialogue labels and near-duplicates")
    args = parser.parse_args()
    if args.exact_point and not args.refine:
        parser.error("--exact-point requires --refine")
    dataset, decoded = args.dataset.resolve(strict=True), args.decoded.resolve(strict=True)
    output = args.work.resolve()
    output.mkdir(parents=True)
    variants = output / "variants"
    variants.mkdir()
    if args.native is not None:
        runner = args.native.resolve(strict=True)
        raw = output / "native-check"
        raw.mkdir()
    specimens = list(cases(dataset, decoded, variants, args.holdout))
    distractors = {}
    if args.nearby_controls:
        additional, distractors = control_layouts(dataset, variants)
        specimens.extend(additional)
    results = []
    experiments = []
    for item in specimens:
        with Image.open(item.source) as frame:
            proposal = suggest_baseline(frame, item.polarity)
            improved = None
            if args.refine:
                point = exact_point_proposal(frame, item.polarity) if args.exact_point else None
                improved = extend_rows(point if point is not None else proposal, frame.size)
                experiments.append(observed_score(item, improved, distractors))
            if args.native is not None:
                canonical = improved if improved is not None and args.exact_point else suggest(frame, item.polarity)
                cross_check(runner, raw, item.name, item.polarity, frame, canonical)
        results.append(observed_score(item, proposal, distractors))
    report = output / "robustness.json"
    report.write_text(json.dumps({"schema": 1, "codec": "H.264 CRF34 suite's existing decoded frames", "cases": results,
                                  "native_runner_sha256": file_sha(runner) if args.native is not None else None,
                                  "refined_cases": experiments or None}, indent=2) + "\n", encoding="utf-8")
    sheet(output / "robustness.png", specimens, results)
    if args.refine:
        sheet(output / "refined.png", specimens, experiments)
    print(report)


if __name__ == "__main__":
    main()
