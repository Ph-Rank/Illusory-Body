"""Verify a manually chosen ink profile against a trusted uncompressed screenshot."""

import argparse
import json
from pathlib import Path

import numpy as np

from codec_text_palette import authored_profiles, line_samples
from codec_text_study import LUMA, read_rgb
from effectlab import sha256


MIN_CORE_SAMPLES = 12


def measure_line(image, rect, ink):
    region, background, neighboring_agreement = line_samples(image, rect)
    actual = region - background
    expected = np.asarray(ink, dtype=np.float32) - background
    expected_luma = expected @ LUMA
    actual_luma = actual @ LUMA
    valid_contrast = abs(expected_luma) >= 42
    opacity = actual_luma / np.where(valid_contrast, expected_luma, 1)
    # The color fit is measured on high-opacity pixels selected by luma first.
    candidate = valid_contrast & (opacity >= .68) & (opacity <= 1.085) & (neighboring_agreement <= 13)[None, ...]
    opacity = opacity[candidate]
    if len(opacity) < MIN_CORE_SAMPLES:
        return {"verified": False, "reason": "insufficient near-core samples on a stable background", "core_samples": len(opacity)}
    residual = np.max(abs(actual[candidate] - expected[candidate] * opacity[:, None]), axis=-1)
    opacity_p90 = float(np.percentile(opacity, 90))
    residual_median = float(np.median(residual))
    residual_p80 = float(np.percentile(residual, 80))
    verified = opacity_p90 >= .85 and residual_median <= 2.5 and residual_p80 <= 4.5
    return {"verified": verified, "reason": "clean evidence agrees" if verified else "ink anchor disagrees or lacks near-opaque samples",
            "core_samples": len(opacity), "opacity_p90": opacity_p90,
            "chroma_residual_median": residual_median, "chroma_residual_p80": residual_p80}


def verify(image, profile):
    if not profile:
        raise ValueError("Provide at least one line")
    rows = []
    for rect, ink in profile:
        if len(rect) != 4 or any(type(value) is not int for value in rect):
            raise ValueError("Line rectangles require four integer source pixel coordinates")
        if len(ink) != 3 or any(type(value) is not int or not 0 <= value <= 255 for value in ink):
            raise ValueError("Ink colors require three RGB8 integers from 0 to 255")
        rows.append({"rect": rect, "ink": ink, **measure_line(image, rect, ink)})
    return {"verified": all(row["verified"] for row in rows), "lines": rows}


def evaluate(dataset, work):
    manifest = dataset / "manifest.json"
    scenarios = json.loads(manifest.read_text(encoding="utf-8"))["scenes"]
    profiles = authored_profiles(scenarios)
    rows = []
    work.mkdir(parents=True)
    for scene in scenarios:
        name = scene["name"]
        for label, folder, scale in (("source-1x", "source", 1), ("native-reference-2x", "reference", 2)):
            png = dataset / folder / f"{name}.png"
            pixels = read_rgb(png)
            profile = [([scale * edge for edge in rect], ink) for rect, ink in profiles[name]]
            wrong = [(rect, ink) for (rect, _), ink in zip(profile, [ink for _, ink in reversed(profile)], strict=True)]
            near = [(rect, tuple(max(0, min(255, code + delta)) for code, delta in zip(ink, (10, -3, 7), strict=True)))
                    for rect, ink in profile]
            digest = sha256(png)
            for case, selected in (("authored", profile), ("swapped", wrong), ("nearby", near)):
                rows.append({"scene": name, "reference": label, "case": case, "source_sha256": digest,
                             **verify(pixels, selected)})
            sample = {"lines": [{"rect": rect, "ink": ink} for rect, ink in profile]}
            (work / f"{name}-{label}.json").write_text(json.dumps(sample, indent=2) + "\n", encoding="utf-8")
    record = work / "palette-check.json"
    record.write_text(json.dumps({"schema": 1, "dataset_sha256": sha256(manifest), "cases": rows}, indent=2) + "\n", encoding="utf-8")
    print(record)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--clean-reference", type=Path)
    parser.add_argument("--profile", type=Path)
    parser.add_argument("--dataset", type=Path)
    parser.add_argument("--work", type=Path)
    args = parser.parse_args()
    if args.clean_reference and args.profile and not (args.dataset or args.work):
        profile = json.loads(args.profile.read_text(encoding="utf-8"))["lines"]
        result = verify(read_rgb(args.clean_reference), [(line["rect"], line["ink"]) for line in profile])
        print(json.dumps({"reference_sha256": sha256(args.clean_reference), **result}, indent=2))
        return 0 if result["verified"] else 2
    if args.dataset and args.work and not (args.clean_reference or args.profile):
        evaluate(args.dataset, args.work)
        return 0
    parser.error("Choose one mode: --clean-reference with --profile, or --dataset with --work")


if __name__ == "__main__":
    raise SystemExit(main())
