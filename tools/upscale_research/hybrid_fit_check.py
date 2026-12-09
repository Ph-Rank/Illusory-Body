# SPDX-License-Identifier: GPL-3.0-only
"""Separate exact 2x working-pixel proof from the native Bicubic output-fit footprint."""

import argparse
import json
from pathlib import Path
import statistics

import numpy as np

from effectlab import render, sha256, stage_effect
from hybrid_study import rgba


def footprint(length: int, fitted: int) -> tuple[np.ndarray, np.ndarray]:
    # Native Bicubic uses source center floor(pos - 0.5) + 0.5, with offsets -1 .. +2.
    # Use integer arithmetic for the floor and preserve the stock duplicated edge taps.
    center = ((2 * np.arange(fitted, dtype=np.int64) + 1) * length - fitted) // (2 * fitted)
    return np.clip(center - 1, 0, length - 1), np.clip(center + 2, 0, length - 1)


def exactness(base, full, hybrid, native, core: list[int], support: list[int]) -> dict:
    height, width = base.shape[:2]
    native_height, native_width = native.shape[:2]
    x0, x1 = footprint(native_width, width)
    y0, y1 = footprint(native_height, height)
    left, top, right, bottom = (2 * value for value in core)
    exact_core = ((x0 >= left) & (x1 < right))[None, :] & ((y0 >= top) & (y1 < bottom))[:, None]
    left, top, right, bottom = (2 * value for value in support)
    exact_outside = ((x1 < left) | (x0 >= right))[None, :] | ((y1 < top) | (y0 >= bottom))[:, None]
    core_differences = np.any(hybrid != full, axis=-1) & exact_core
    outside_differences = np.any(hybrid != base, axis=-1) & exact_outside
    if core_differences.any() or outside_differences.any():
        raise ValueError("Fitted pixels changed outside the expected Bicubic footprint")
    identity = None
    if (height, width) == (native_height, native_width):
        identity = int(np.count_nonzero(np.any(hybrid != native, axis=-1)))
    return {"fully_inside_footprint_pixels": int(exact_core.sum()),
            "fully_outside_footprint_pixels": int(exact_outside.sum()), "core_mismatches_vs_fitted_cunny": 0,
            "outside_mismatches_vs_fitted_ravu": 0, "pixels_changed_from_2x_working": identity}


def main() -> None:
    root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ("runner", "matrix", "work"):
        parser.add_argument(f"--{arg}", type=Path, required=True)
    parser.add_argument("--samples", type=int, choices=range(101), default=0, metavar="0–100")
    args = parser.parse_args()
    parent = args.matrix.resolve(strict=True)
    prior = json.loads(parent.read_text(encoding="utf-8"))
    runner = args.runner.resolve(strict=True)
    work = args.work.resolve()
    work.mkdir(parents=True)

    effects = root / "src/Effects"
    source = effects / "Bicubic.hlsl"
    branches = {"mitchell": stage_effect(work / "mitchell", source, effects)}
    catmull = work / "Catmull-Rom.hlsl"
    source_code = source.read_text(encoding="utf-8")
    for name, value in (("B", "0.0"), ("C", "0.5")):
        old = f"//!LABEL {name}\n//!DEFAULT 0.33"
        if source_code.count(old) != 1:
            raise ValueError("Stock Bicubic parameter declaration changed")
        source_code = source_code.replace(old, old.replace("0.33", value))
    catmull.write_text(source_code, encoding="utf-8")
    branches["catmull-rom"] = stage_effect(work / "catmull-rom", catmull, effects)

    report = []
    for case in prior["cases"]:
        if case["input"] != "clean" or case["base"] != "ravu":
            continue
        scene = case["scene"]
        inputs = parent.parent / "renders" / "clean" / scene / "ravu"
        native = rgba(inputs / "hybrid.png")
        height, width = native.shape[:2]
        sizes = {"2x-mitchell": (width, height, "mitchell"),
                 "2x-catmull-rom": (width, height, "catmull-rom"),
                 "fit-small": (round(width * 0.75) + 1, round(height * 0.75), "mitchell"),
                 "fit-large": (round(width * 1.5), round(height * 1.5) - 1, "mitchell")}
        for label, (w, h, effect) in sizes.items():
            out = work / "renders" / scene / label
            out.mkdir(parents=True)
            values = {}
            for path in ("base", "cunny", "hybrid"):
                filename = f"{path}.png"
                # The native 2x outputs are exact RGBA8 PNGs and are reloaded into RGBA8 textures.
                # Only the isolated fit contributes to these optional timings.
                run = render(runner, work / effect, inputs / filename, out / filename, (w, h), "native",
                             args.samples if path == "hybrid" else 0)
                values[path] = {"output_sha256": sha256(out / filename), "execution": run}
            planes = (rgba(out / f"{path}.png") for path in ("base", "cunny", "hybrid"))
            proof = exactness(*planes, native, case["execution"]["core"], case["execution"]["support"])
            timings = values["hybrid"]["execution"]["gpu_ms"]
            if len(timings) != args.samples:
                raise ValueError("The fit path lost timestamp samples")
            report.append({"scene": scene, "geometry": label, "output_pixels": (w, h), "cases": values,
                           "pixel_proof": proof, "isolated_fit_median_ms": statistics.median(timings) if timings else None})
    if not report:
        raise ValueError("No clean RAVU cases in the source matrix")
    result = work / "hybrid-fit-check.json"
    result.write_text(json.dumps({"schema": 1, "runner_sha256": sha256(runner), "source_report_sha256": sha256(parent),
                                 "effects": branches, "results": report}, indent=2) + "\n", encoding="utf-8")
    print(result)


if __name__ == "__main__":
    main()
