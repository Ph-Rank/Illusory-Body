"""Exercise two retained GPU regions with exact Magpie effect bytecode."""

import argparse
import json
import os
from pathlib import Path
import subprocess

import numpy as np
from PIL import Image

from multiregion_planner import Schedule, quadrant_bounds, scenario_masks, schedule
from roi_planner import ceil_div
from time_indirect import read_timings
from verify_dialogue import make_pattern
from verify_indirect import compile_planner, native_case
from verify_partial import check_equal


def transform(root: Path, existing: str) -> str:
    prefix, marker, _ = existing.partition("void WritePlan(")
    first_write = "InterlockedMin(Bounds[0]"
    if not marker or prefix.count(first_write) != 1:
        raise ValueError("Production shader changed. Update the two-region prototype patches.")
    prefix = prefix.replace(first_write, """const uint2 tileCount = (SourceSize + 15u) / 16u;
        const uint bin = (uint(group.x >= tileCount.x / 2u)
            + 2u * uint(group.y >= tileCount.y / 2u)) * 4u;
        InterlockedMin(Bounds[bin + 0]""")
    for index in range(1, 4):
        prefix = prefix.replace(f"Bounds[{index}]", f"Bounds[bin + {index}]")
    planner = root / "tools/shader_tests/multiregion_plan.hlsli"
    return prefix + planner.read_text(encoding="utf-8")


def expected_dimensions(plan: Schedule, size: tuple[int, int], fit: tuple[int, int] | None) -> np.ndarray:
    result = np.zeros((2, 7, 3), dtype=np.uint32)
    count = 7 if fit else 6
    result[:, :count, 2] = 1
    if plan.mode == "full":
        result[0, :6, :2] = [ceil_div(d, 8) for d in size]
        if fit:
            result[0, 6, :2] = [ceil_div(d, 16) for d in fit]
    for slot, region in enumerate(plan.regions):
        geometry = [(rect, 8) for rect in region.native.hidden_dispatch]
        geometry.append((region.native.dispatch_2x, 16))
        if fit:
            geometry.append((region.fit, 16))
        for index, (rect, block) in enumerate(geometry):
            result[slot, index, :2] = (ceil_div(rect.right - rect.left, block),
                                       ceil_div(rect.bottom - rect.top, block))
    return result


def overlapping_passes(plan: Schedule) -> list[int]:
    if len(plan.regions) < 2:
        return []

    def passes(region):
        native = (*region.native.hidden_dispatch, region.native.dispatch_2x)
        return (*native, region.fit) if region.fit else native

    return [i for i, (a, b) in enumerate(zip(*map(passes, plan.regions), strict=True), 1)
            if max(a.left, b.left) < min(a.right, b.right)
            and max(a.top, b.top) < min(a.bottom, b.bottom)]


def pixel_frames(initial: np.ndarray, masks: dict[str, np.ndarray]) -> list:
    frames = [("initial", initial)]
    for label, changed in masks.items():
        current = frames[-1][1].copy()
        current[changed, :3] ^= np.uint8(117)
        frames.append((label, current))
    return frames


def load(dataset: Path, fixture: str) -> np.ndarray:
    with Image.open(dataset / "source" / f"{fixture}.png") as image:
        return np.array(image.convert("RGBA"))


def verify(
    runner: Path, full: Path, indirect: Path, planner: Path, work: Path, warp: bool,
    frames: list, fit: tuple[int, int] | None,
) -> dict:
    work.mkdir(parents=True, exist_ok=True)
    size = frames[0][1].shape[1], frames[0][1].shape[0]
    (work / "frames.txt").write_text(f"{len(frames) - 1}\n", encoding="ascii")
    for index, (_, pixels) in enumerate(frames):
        (work / f"source_{index}.rgba").write_bytes(pixels.tobytes())
    adapter = native_case(runner, indirect, work / "source_0.rgba", work / "indirect_0.rgba",
                          size, fit, work, warp, planner, multi_region=True)
    results = []
    preceding_full = None
    for index, (name, pixels) in enumerate(frames):
        full_path = work / f"full_{index}.rgba"
        full_adapter = native_case(runner, full, work / f"source_{index}.rgba", full_path,
                                   size, fit, None, warp, planner)
        if not adapter or full_adapter != adapter:
            raise RuntimeError("The exact comparison requires one known DXGI adapter")
        different = check_equal(full_path, work / f"indirect_{index}.rgba")
        if different:
            raise RuntimeError(f"{name} ({size}, {fit}) left {different} stale bytes")
        if index:
            changes = np.any(frames[index - 1][1] != pixels, axis=2)
            plan = schedule(size, fit, quadrant_bounds(changes), split=True, extra_region_penalty=256)
            changed_reference = check_equal(preceding_full, full_path)
            if bool(changed_reference) != (plan.mode != "unchanged"):
                raise RuntimeError(f"{name} did not produce the expected full-frame response")
            actual = np.loadtxt(work / f"args_{index}.txt", dtype=np.uint32).reshape((2, 7, 3))
            expected = expected_dimensions(plan, size, fit)
            if not np.array_equal(expected, actual):
                raise RuntimeError(f"{name} ({size}, {fit}) selected the wrong dispatch sizes")
            results.append({"name": name, "mode": plan.mode, "groups": plan.groups,
                            "overlapping_passes": overlapping_passes(plan),
                            "changed_reference_bytes": changed_reference,
                            "mismatched_bytes": different})
        preceding_full = full_path
    return {"adapter": adapter, "source": list(size), "fit": list(fit) if fit else None,
            "frames": results}


def odd_frames() -> list:
    base = np.array(make_pattern((163, 121)).convert("RGBA"))
    dimensions = base.shape[:2]
    far = np.zeros(dimensions, dtype=np.bool_)
    far[:2, :5] = True
    far[-2:, -4:] = True
    center = np.zeros(dimensions, dtype=np.bool_)
    center[35:39, 78:85] = True
    return pixel_frames(base, {"edge pair": far, "static": np.zeros_like(far), "center": center,
                               "dense": np.ones_like(far)})


def time_plans(
    runner: Path, effect: Path, single: Path, multi: Path, work: Path, dataset: Path,
    rounds: int, samples: int, conditions: str,
) -> dict:
    work.mkdir(parents=True, exist_ok=True)
    base = load(dataset, "adv43_complete")
    selected = scenario_masks()
    scenarios = []
    for name in ("static", "distant symbol and dialogue", "close across a split", "dense transition"):
        pixels = base.copy()
        pixels[selected[name], :3] ^= 117
        scenarios.append((name, pixels))
    scenarios.append(("pan", load(dataset, "pan01")))

    report = []
    adapter = None
    for index, (name, peer) in enumerate(scenarios):
        source = load(dataset, "pan00") if name == "pan" else base
        size = source.shape[1], source.shape[0]
        fit = (size[0] * 3, size[1] * 3)
        source_path = work / f"{index}-source.rgba"
        peer_path = work / f"{index}-peer.rgba"
        source_path.write_bytes(source.tobytes())
        peer_path.write_bytes(peer.tobytes())
        timings = [[], []]
        submissions = [[], []]
        for round_index in range(rounds):
            order = (0, 1) if (round_index + index) % 2 == 0 else (1, 0)
            for mode in order:
                observed, values, cpu = read_timings(runner, effect, source_path, peer_path,
                    work / "output.rgba", size, fit, True, samples,
                    multi if mode else single, multi_region=bool(mode))
                if adapter is None:
                    adapter = observed
                elif observed != adapter:
                    raise RuntimeError("Timing adapter changed mid-suite")
                if not cpu:
                    raise RuntimeError("The active timing runner lacks CPU submission samples")
                timings[mode].append(values)
                submissions[mode].append(cpu)
        stats = []
        for mode, raw, cpu in zip(("single", "two"), timings, submissions, strict=True):
            stats.append({"plan": mode, "median_ms": float(np.median(raw)),
                          "p95_ms": float(np.quantile(raw, 0.95)), "rounds_ms": raw,
                          "median_submit_us": float(np.median(cpu)),
                          "p95_submit_us": float(np.quantile(cpu, 0.95)), "submission_rounds_us": cpu})
        report.append({"name": name, "source": list(size), "fit": list(fit), "samples": stats})
    return {"scope": "GPU timestamp and CPU submission span compare, planning, effects and reference copy.",
            "conditions": conditions, "adapter": adapter, "cases": report}


def main() -> None:
    root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("fxc", "runner", "compiled-work", "dataset", "work"):
        parser.add_argument(f"--{name}", type=Path, required=True)
    parser.add_argument("--min-precision", action="store_true")
    parser.add_argument("--warp", action="store_true")
    parser.add_argument("--timing-conditions")
    parser.add_argument("--samples", type=int, default=24)
    parser.add_argument("--rounds", type=int, default=3)
    args = parser.parse_args()
    if args.timing_conditions and args.warp:
        parser.error("The timing study requires hardware")
    if not 8 <= args.samples <= 100 or not 1 <= args.rounds <= 5:
        parser.error("Measure 8–100 dispatches and 1–5 rounds")
    try:
        work = args.work.resolve()
        single = work / "single-plan"
        multi = work / "multi-plan"
        compile_planner(root, args.fxc, multi, lambda code: transform(root, code))
        emitted = args.compiled_work / ("emitted-min16" if args.min_precision else "emitted-fp32")
        full = emitted / "full/cunny"
        indirect = emitted / "indirect/cunny"
        common = (args.runner, full, indirect, multi)
        base = load(args.dataset, "adv43_complete")
        tests = [verify(*common, work / "odd-native", args.warp, odd_frames(), None),
                 verify(*common, work / "odd-fit", args.warp, odd_frames(), (245, 182)),
                 verify(*common, work / "scenarios", args.warp,
                        pixel_frames(base, scenario_masks()), (2400, 1800)),
                 verify(*common, work / "pan", args.warp,
                        [(name, load(args.dataset, name)) for name in ("pan00", "pan01", "pan02")],
                        (3840, 2160))]
        result = {"schema": 1, "precision": "min16float" if args.min_precision else "float32",
                  "input_format": "BGRA8" if os.getenv("VN_SHADER_TEST_BGRA8") == "1" else "RGBA8",
                  "cases": tests}
        if args.timing_conditions:
            compile_planner(root, args.fxc, single)
            result["timing"] = time_plans(args.runner, indirect, single, multi, work / "timings",
                                          args.dataset, args.rounds, args.samples, args.timing_conditions)
        output = work / "multiregion.json"
        output.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
        print(output)
    except (OSError, RuntimeError, ValueError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
