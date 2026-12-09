"""Render the checked palette prefilter through the unmodified native CuNNy stage."""

import argparse
import json
from pathlib import Path
import shutil

import numpy as np
from PIL import Image

from artwork_suite import save_contact_sheet
from codec_text_study import read_rgb, score, target
from compare_upscalers import candidate_paths
from effectlab import render, sha256, stage_effect


METHODS = ("identity", "checked-profile", "checked-wrong-ink")


def outside_support_matches(actual, baseline, palette):
    different = np.any(actual != baseline, axis=-1)
    h, w = different.shape
    for (x0, y0, x1, y1), _ in palette:
        different[max(0, 2 * (y0 - 6)):min(h, 2 * (y1 + 6)),
                  max(0, 2 * (x0 - 6)):min(w, 2 * (x1 + 6))] = False
    return not np.any(different)


def compare(args, scenes, cfg, gauges):
    root = Path(__file__).resolve().parents[2]
    executable = Path(shutil.copy2(args.runner, args.work / "EffectLab.exe"))
    runner_hash = sha256(executable)
    if runner_hash != gauges["runner_sha256"]:
        raise ValueError("Native control matrix was rendered with a different EffectLab binary")
    program = args.work / "program"
    shader, companions = candidate_paths(root, root)["cunny-4x16"]
    model = stage_effect(program, shader, root / "src/Effects", companions)
    if model["shader_sha256"] != gauges["model"]["shader_sha256"] or model["companions"] != gauges["model"]["companions"]:
        raise ValueError("Native control matrix was rendered with a different shader")
    registered = {(row["condition"], row["scene"], row["method"]): row for row in cfg["cases"]}
    controls = {(row["condition"], row["scene"]): row for row in gauges["cases"] if row["method"] == "stock-cunny"}
    cases = []
    preview = {condition: [] for condition in args.conditions}
    for scene in scenes:
        name = scene["name"]
        reference, bare, mask, image = target(args.dataset, scene, 2)
        left, top, right, bottom = mask.getbbox()
        view = (max(left - 6, 0), max(top - 6, 0), min(right + 6, image.width), min(bottom + 6, image.height))
        for condition in args.conditions:
            output = args.work / "renders" / condition / name
            output.mkdir(parents=True)
            native_control = args.control / "renders" / condition / name / "stock-cunny.png"
            baseline = read_rgb(native_control)
            control_run = controls[(condition, name)]["model_run"]
            crops = {"reference": image.crop(view)}
            for method in METHODS:
                inp = args.palette / "corrected" / condition / f"{name}-{method}.png"
                record = registered[(condition, name, method)]
                if sha256(inp) != record["output_sha256"]:
                    raise ValueError(f"Palette output no longer matches its recorded digest: {inp.name}")
                path = output / f"{method}.png"
                assert path != native_control
                if method == "identity" or not record["changed_pixels"]:
                    # The prefilter asserts exact RGB identity when it reports zero changes.
                    path = native_control
                    actual, run = baseline, control_run
                else:
                    run = render(executable, program, inp, path, image.size, "native")
                    actual = read_rgb(path)
                if run != control_run:
                    raise ValueError("GPU or precision differs from the native control")
                if not outside_support_matches(actual, baseline, cfg["profiles"][name]):
                    raise ValueError(f"CuNNy changed RGB outside both line rectangles and their halo: {condition}/{name}/{method}")
                crops[method] = Image.fromarray(actual.astype(np.uint8)).crop(view)
                cases.append({"scene": name, "condition": condition, "bitmap": scene["bitmap"], "method": method,
                              "rendered": path != native_control, "output_sha256": sha256(path),
                              "source_changed_pixels": record["changed_pixels"], "outside_support_rgb_exact": True,
                              "metrics": score(actual, reference, bare, mask)})
            preview[condition].append((name, crops))
    labels = {"reference": "2x reference", "identity": "CuNNy", "checked-profile": "Correct ink + CuNNy",
              "checked-wrong-ink": "Wrong ink + CuNNy"}
    for condition, rows in preview.items():
        save_contact_sheet(args.work / f"native-palette-{condition}.png", f"Known-ink color recovery | {condition}", rows, labels)
    return {"runner_sha256": runner_hash, "model": model, "cases": cases}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dataset", required=True, type=Path)
    parser.add_argument("--palette", required=True, type=Path)
    parser.add_argument("--control", required=True, type=Path)
    parser.add_argument("--runner", required=True, type=Path)
    parser.add_argument("--work", required=True, type=Path)
    parser.add_argument("--conditions", default=("clean", "crf34_420"), nargs="+")
    args = parser.parse_args()
    args.work.mkdir(parents=True)
    manifest = args.dataset / "manifest.json"
    palette_report = args.palette / "codec-text-palette.json"
    native_report = args.control / "codec-text.json"
    dataset_hash = sha256(manifest)
    cfg = json.loads(palette_report.read_text(encoding="utf-8"))
    control = json.loads(native_report.read_text(encoding="utf-8"))
    if cfg["dataset_sha256"] != dataset_hash or control["dataset_sha256"] != dataset_hash:
        raise ValueError("Control runs belong to a different dataset")
    scenes = json.loads(manifest.read_text(encoding="utf-8"))["scenes"]
    report = {"schema": 1, "dataset_sha256": dataset_hash, "palette_sha256": sha256(palette_report),
              "control_sha256": sha256(native_report), **compare(args, scenes, cfg, control["filters"])}
    path = args.work / "codec-text-palette-native.json"
    path.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print(path)


if __name__ == "__main__":
    main()
