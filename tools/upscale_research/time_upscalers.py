"""Measure one-effect GPU timestamp intervals from the isolated EffectLab runner."""

import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import statistics
import subprocess

from compare_upscalers import DEFAULT_CANDIDATES, candidate_paths
from effectlab import render, sha256, stage_effect


def measure(args, root: Path) -> dict:
    candidates = candidate_paths(root, args.generated.resolve())
    work = args.work.resolve()
    work.mkdir(parents=True)
    metadata = {}
    selected = args.candidates or DEFAULT_CANDIDATES
    for name in selected:
        shader, companions = candidates[name]
        metadata[name] = stage_effect(work / "compilers" / name, shader, root / "src/Effects", companions)

    device = None
    results = []
    for scene, size in (("adv43_complete", (1600, 1200)), ("pan01", (2560, 1440))):
        source = args.dataset.resolve() / "source" / f"{scene}.png"
        timings = {name: [] for name in selected}
        for round_index in range(args.rounds):
            first = round_index % len(selected)
            order = selected[first:] + selected[:first]
            if round_index % 2:
                order = order[::-1]
            for name in order:
                output = work / f"{scene}-{round_index}-{name}.png"
                execution = render(args.runner.resolve(), work / "compilers" / name, source,
                                   output, size, args.precision, args.samples)
                adapter = (execution["adapter_vendor"], execution["adapter_device"])
                if device is not None and adapter != device:
                    raise RuntimeError("EffectLab changed its DXGI hardware adapter")
                device = adapter
                values = execution["gpu_ms"]
                if len(values) != args.samples or min(values) <= 0:
                    raise ValueError(f"{name} emitted incomplete or disjoint timestamp samples")
                timings[name].append(values)
        for name, rounds in timings.items():
            samples = [ms for group in rounds for ms in group]
            results.append({"scene": scene, "size": size, "name": name,
                "source_sha256": sha256(source), "median_ms": statistics.median(samples),
                "p95_ms": statistics.quantiles(samples, n=20, method="inclusive")[18], "rounds_ms": rounds})
    return {"schema": 1, "time_utc": datetime.now(timezone.utc).isoformat(),
            "scope": "GPU timestamps around one complete graph with preloaded texture and eight warmup draws.",
            "adapter": device, "precision": args.precision, "environment": args.conditions,
            "effectlab_sha256": sha256(args.runner), "candidates": metadata, "results": results}


def main() -> None:
    root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("runner", "generated", "dataset", "work"):
        parser.add_argument(f"--{name}", type=Path, required=True)
    parser.add_argument("--precision", choices=("native", "fp32"), default="native")
    parser.add_argument("--conditions", required=True)
    parser.add_argument("--samples", type=int, choices=range(8, 101), default=16, metavar="8–100")
    parser.add_argument("--rounds", type=int, choices=(1, 2, 3, 4), default=3)
    parser.add_argument("--candidates", nargs="+", choices=tuple(candidate_paths(root, root)))
    args = parser.parse_args()
    try:
        recorded = measure(args, root)
        output = args.work / "upscale-time.json"
        output.write_text(json.dumps(recorded, indent=2, allow_nan=False) + "\n", encoding="utf-8")
        print(output)
    except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
