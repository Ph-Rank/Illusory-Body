"""Measure the replayed CuNNy D3D11 compute passes using GPU timestamps."""

import argparse
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import subprocess

import numpy as np
from PIL import Image

VARIANTS = (
    ("upstream", "upstream", 0),
    ("dialogue-bilinear", "dialogue", 0),
    ("dialogue-range-clamp", "dialogue", 2),
)


def run_samples(
    executable: Path, shader_directory: Path, source_path: Path, output_path: Path,
    scene: dict, render_type: int, samples: int, fitted_size: tuple[int, int] | None,
) -> tuple[tuple[int, ...], list[float]]:
    environment = dict(os.environ, VN_SHADER_TEST_GPU_ITERATIONS=str(samples))
    command = [
        str(executable), str(shader_directory), str(source_path), str(output_path),
        str(scene["width"]), str(scene["height"]), *(str(v) for v in scene["dialogue"]),
        "8", "1", str(render_type), "0", *(str(v) for v in fitted_size or ()),
    ]
    invocation = subprocess.run(
        command, text=True, capture_output=True, env=environment, check=False, timeout=45,
    )
    if invocation.returncode != 0:
        raise RuntimeError(f"GPU timing failed: {invocation.stderr.strip()}")
    sections = {
        line.split()[0]: line.split()[1:]
        for line in invocation.stdout.splitlines()
        if line.startswith("GPU_")
    }
    adapter = tuple(int(value) for value in sections["GPU_ADAPTER"])
    elapsed = [float(value) for value in sections["GPU_MS"]]
    if len(adapter) != 3 or len(elapsed) != samples:
        raise ValueError("GPU timing diagnostic returned incomplete samples")
    if not all(np.isfinite(value) and value > 0 for value in elapsed):
        raise ValueError("GPU timer did not report finite positive samples")
    return adapter, elapsed


def collect(
    executable: Path, shader_root: Path, dataset: Path, work: Path, samples: int,
    rounds: int, condition: str, precision: str, fit: bool,
) -> None:
    manifest = json.loads((dataset / "manifest.json").read_text(encoding="utf-8"))
    scenes = {scene["name"]: scene for scene in manifest["scenes"]}
    representative = (scenes["adv43_complete"], scenes["pan00"])
    work.mkdir(parents=True, exist_ok=True)
    source_path = work / "source.rgba"
    readback_path = work / "sink.rgba"

    measurements = []
    adapter = None
    for scene in representative:
        with Image.open(dataset / "source" / f'{scene["name"]}.png') as image:
            source_path.write_bytes(image.convert("RGBA").tobytes())
        timings = {variant: [] for variant, _, _ in VARIANTS}
        fitted_size = None
        if fit:
            fitted_size = (scene["width"] * 3 // 2, scene["height"] * 3 // 2)
        for round_index in range(rounds):
            # Rotate first/last position to reduce warm-clock order effects.
            start = round_index % len(VARIANTS)
            order = VARIANTS[start:] + VARIANTS[:start]
            for variant, program, render_type in order:
                observed_adapter, elapsed = run_samples(
                    executable, shader_root / program, source_path, readback_path,
                    scene, render_type, samples, fitted_size,
                )
                if adapter is None:
                    adapter = observed_adapter
                elif observed_adapter != adapter:
                    raise RuntimeError("The hardware adapter changed during the comparison")
                timings[variant].append(elapsed)
        for variant, observed in timings.items():
            flat = np.array(observed, dtype=np.float64).ravel()
            measurements.append({
                "scene": scene["name"],
                "variant": variant,
                "input_size": [scene["width"], scene["height"]],
                "output_size": list(fitted_size or (scene["width"] * 2, scene["height"] * 2)),
                "rounds_ms": observed,
                "count": len(flat),
                "median_ms": round(float(np.median(flat)), 5),
                "p95_ms": round(float(np.quantile(flat, 0.95)), 5),
                "min_ms": round(float(flat.min()), 5),
                "max_ms": round(float(flat.max()), 5),
            })
    assert adapter is not None
    report = {
        "schema": 1,
        "measured_utc": datetime.now(timezone.utc).isoformat(),
        "condition": condition,
        "effective_shader_declarations": precision,
        "adapter": {"vendor_id": adapter[0], "device_id": adapter[1],
                    "all_other_shader_stages_min_precision_flags": adapter[2]},
        "capture": "D3D11 timestamp interval after eight warmup dispatches",
        "scope": "Single adapter compute-only replay. No screen capture, presentation, app FPS or end-to-end latency.",
        "bicubic_fit": fit,
        "measurements": measurements,
    }
    output = work / "gpu-time.json"
    output.write_text(json.dumps(report, ensure_ascii=False, indent=2, allow_nan=False) + "\n",
                      encoding="utf-8")
    print(output)
    for record in measurements:
        print(record["scene"], record["variant"], record["median_ms"], record["p95_ms"])


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--shader-root", type=Path, required=True)
    parser.add_argument("--dataset", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--conditions", required=True)
    parser.add_argument("--precision", choices=("float32", "min16float"), required=True)
    parser.add_argument("--samples", type=int, default=35)
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--fit", action="store_true")
    args = parser.parse_args()
    if not 8 <= args.samples <= 300 or not 1 <= args.rounds <= 12:
        parser.error("Samples must be 8–300 per round, with 1–12 rounds")
    try:
        collect(args.runner.resolve(), args.shader_root.resolve(), args.dataset.resolve(),
                args.work.resolve(), args.samples, args.rounds, args.conditions, args.precision,
                args.fit)
    except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired, KeyError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
