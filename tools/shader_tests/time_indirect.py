"""Time complete GPU-only plans and stock full CuNNy on identical image pairs."""

import argparse
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import subprocess

import numpy as np
from PIL import Image


def read_timings(
    executable: Path, shaders: Path, source: Path, peer: Path, output: Path,
    size: tuple[int, int], fit: tuple[int, int], indirect: bool, sample_count: int,
    compiled_planner: Path | None = None, multi_region: bool = False,
) -> tuple[tuple[int, int, int], list[float], list[float]]:
    environment = os.environ.copy()
    for key in ("VN_SHADER_TEST_PARTIAL_DIR", "VN_SHADER_TEST_INDIRECT_DIR",
                "VN_SHADER_TEST_TIMING_GPU_PLAN", "VN_SHADER_TEST_COMPILED_PLANNER",
                "VN_SHADER_TEST_MULTI_PLAN"):
        environment.pop(key, None)
    environment.update(
        VN_SHADER_TEST_GPU_ITERATIONS=str(sample_count),
        VN_SHADER_TEST_TIMING_PEER=str(peer),
    )
    if indirect:
        environment["VN_SHADER_TEST_TIMING_GPU_PLAN"] = "1"
    if compiled_planner is not None:
        environment["VN_SHADER_TEST_COMPILED_PLANNER"] = str(compiled_planner)
    if multi_region:
        environment["VN_SHADER_TEST_MULTI_PLAN"] = "1"
    command = [
        str(executable), str(shaders), str(source), str(output), *(str(v) for v in size),
        "0", "0.72", "1", "0.96", "8", "1", "2", "0", *(str(v) for v in fit),
    ]
    run = subprocess.run(command, env=environment, text=True, capture_output=True,
                         timeout=45, check=False)
    if run.returncode:
        raise RuntimeError(f"Timing runner failed: {run.stderr}")
    values = {row.split()[0]: row.split()[1:] for row in run.stdout.splitlines()
              if row.startswith(("GPU_", "CPU_US "))}
    adapter = tuple(map(int, values["GPU_ADAPTER"]))
    samples = list(map(float, values["GPU_MS"]))
    if (len(adapter) != 3 or len(samples) != sample_count
        or not all(np.isfinite(value) and value > 0 for value in samples)):
        raise ValueError("The GPU did not report a complete non-disjoint timestamp interval")
    cpu = list(map(float, values.get("CPU_US", ())))
    if cpu and (len(cpu) != sample_count or not all(np.isfinite(value) and value >= 0 for value in cpu)):
        raise ValueError("The runner did not report complete CPU submission intervals")
    return adapter, samples, cpu


def bench(
    executable: Path, stock: Path, indirect: Path, dataset: Path, target: Path,
    rounds: int, count: int, conditions: str,
) -> dict:
    target.mkdir(parents=True, exist_ok=False)
    base_path = target / "reference.rgba"
    with Image.open(dataset / "source/adv43_complete.png") as image:
        size = image.size
        base = np.array(image.convert("RGBA"))
    fit = (size[0] * 3, size[1] * 3)
    base_path.write_bytes(base.tobytes())
    sparse = base.copy()
    sparse[488:510, 60:262, :3] ^= np.uint8(96)
    dense = base.copy()
    dense[..., :3] ^= np.uint8(173)
    adapter = None
    results = []
    for label, peer_data in (("same", base), ("sparse", sparse), ("dense", dense)):
        peer_path = target / f"{label}.rgba"
        peer_path.write_bytes(peer_data.tobytes())
        values = {False: [], True: []}
        for round_index in range(rounds):
            order = (False, True) if round_index % 2 == 0 else (True, False)
            for embedded in order:
                variant = indirect if embedded else stock
                observed, samples, _ = read_timings(
                    executable, variant, base_path, peer_path, target / "last.rgba",
                    size, fit, embedded, count,
                )
                if adapter is None:
                    adapter = observed
                elif adapter != observed:
                    raise RuntimeError("D3D11 hardware adapter changed mid-test")
                values[embedded].append(samples)

        for embedded, recorded in values.items():
            flat = np.asarray(recorded, dtype=np.float64).reshape(-1)
            results.append({
                "input_changes": label,
                "plan": "gpu-owned" if embedded else "full",
                "samples": len(flat),
                "median_ms": round(float(np.median(flat)), 5),
                "p95_ms": round(float(np.quantile(flat, 0.95)), 5),
                "min_ms": round(float(np.min(flat)), 5),
                "max_ms": round(float(np.max(flat)), 5),
                "rounds_ms": recorded,
            })

    assert adapter is not None
    return {
        "schema": 1,
        "conditions": conditions,
        "collected_utc": datetime.now(timezone.utc).isoformat(),
        "source_size": list(size),
        "fitted_size": list(fit),
        "timer_scope": ("D3D11 timestamp brackets compare, GPU plan, CuNNy, Bicubic and reference "
                         "copy for GPU-owned route; stock full is CuNNy+Bicubic. Current frame "
                         "subresource copy was bracketed out for both modes."),
        "app_boundary": "Synthetic compute replay with no capture, present, input/latency or codec.",
        "adapter": {"vendor": adapter[0], "device": adapter[1], "min_precision_flags": adapter[2]},
        "results": results,
    }


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--stock", type=Path, required=True)
    parser.add_argument("--indirect", type=Path, required=True)
    parser.add_argument("--dataset", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--conditions", required=True)
    parser.add_argument("--samples", type=int, default=30)
    parser.add_argument("--rounds", type=int, choices=(1, 2, 3), default=3)
    args = parser.parse_args()
    if not 8 <= args.samples <= 100:
        parser.error("Measure 8–100 dispatches per round")
    try:
        report = bench(args.runner.resolve(), args.stock.resolve(), args.indirect.resolve(),
                       args.dataset.resolve(), args.work.resolve(), args.rounds,
                       args.samples, args.conditions)
        output = args.work / "gpu-indirect-timings.json"
        output.write_text(json.dumps(report, ensure_ascii=False, indent=2, allow_nan=False) + "\n",
                          encoding="utf-8")
        print(output)
        for row in report["results"]:
            print(row["input_changes"], row["plan"], row["median_ms"], row["p95_ms"])
    except (OSError, ValueError, RuntimeError, KeyError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
