"""Exercise real D3D11 networks on deterministic animation, separately from timing."""

import argparse
import hashlib
import json
import math
from pathlib import Path
import shutil
import statistics
import subprocess

import numpy as np
from PIL import Image


# Use names understood by EffectLab. The ordinary full-graph compilation must
# not include the indirect shader wrapper.
NETWORKS = {"anime4k-denoise": 4, "anime4k-vl": 8, "anime4k-ul": 8, "cunny": 6}
SIZES = {
    "fractional": ((641, 359), (997, 558)),
    "integer": ((369, 237), (738, 474)),
    "enlarge": ((211, 123), (599, 349)),
    "stride2": ((165, 2171), (254, 3342)),
    "portrait": ((155, 287), (206, 381)),
    "native": ((513, 193), (513, 193)),
    "hd": ((1920, 1080), (2880, 1620)),
}


def stimuli(folder, size, grid=False):
    """Damage known pixels near tile boundaries, then alternate distant strokes."""
    width, height = size
    rng = np.random.default_rng(1312)
    pixels = rng.integers(0, 256, (height, width, 4), dtype=np.uint8)
    pixels[:, :, 3] = 255
    kinds = []
    folder.mkdir()

    def emit(kind):
        Image.fromarray(pixels).save(folder / f"{len(kinds):03}.png", compress_level=1)
        kinds.append(kind)

    emit("initial")
    emit("repeat")
    for x, y in ((0, 0), (width - 1, height - 1), (width // 2, height // 2),
                 (15, 15), (16, 15), (16, 16), (7, 7), (width - 8, height - 15)):
        pixels[y, x, 0] ^= 1
        emit("one-bit")
    for _ in range(6):
        x, y = rng.integers([0, 0], [width - 7, height - 7])
        pixels[y:y + 7, x:x + 7, :3] ^= 255
        emit("block")
    for i in range(4):
        for y, x in ((i, i), (i, width - 1 - i), (height - 1 - i, i), (height - 1 - i, width - 1 - i)):
            pixels[y, x, :3] ^= 201
        emit("corners")
    for i in range(6):
        x, y = width // 8 + 11 * i, 7 * height // 8
        pixels[y - 12:y, x:x + 9, :3] ^= 127
        emit("line")
    pixels[:, :, :3] ^= 255
    emit("dense")
    emit("repeat")
    pixels[:, :, :3] = 0
    emit("dense")
    emit("repeat")
    for i in range(12):
        x = width // 2 - 12 + i
        pixels[5:-5, x, :3] = 255
        emit("stroke")
    # Replay each location on a different background. This catches scratch
    # texture aliasing and a stale halo left by the previous partial draw.
    for i in range(8):
        x = 16 if i % 2 == 0 else width - 17
        y = 16 if (i // 2) % 2 == 0 else height - 17
        pixels[y - 1:y + 1, x - 1:x + 1, :3] ^= 255
        emit("revisit")
    emit("repeat")
    if grid:
        # Keep the original 51-frame sequence stable. Add adversarial
        # transitions on the actual 16-pixel tile grid, including odd tails.
        def centers(extent):
            groups = (extent + 15) // 16
            cuts = [(groups * i + 3) // 4 for i in range(5)]
            return [min(extent - 1, 8 + 16 * ((lo + hi - 1) // 2))
                    for lo, hi in zip(cuts, cuts[1:])]

        cells = [(x, y) for y in centers(height) for x in centers(width)]
        for x, y in cells:
            pixels[y, x, 1] ^= 1
            emit("one-bit")
        # Exercise compacted cells, horizontal and vertical bands,
        # quadrants, and the fallback to one enclosing region.
        masks = (0x8421, 0x1248, 0x0033, 0x3333, 0x009F, 0x9111, 0xF00F, 0x9999, 0x5A5A, 0xFFFF)
        for mask in masks:
            for i, (x, y) in enumerate(cells):
                if mask & (1 << i):
                    pixels[y, x, :3] ^= 253
            emit(f"cells-{mask:04x}")
        pixels[::15, ::17, 3] ^= 255
        emit("alpha")
        pixels[height - 1, width - 1, :3] ^= 22
        emit("tail")
        emit("repeat")
    return kinds


def exercise(args, case, model, work, inputs, target, label, variant, count):
    destination = work / case / model / label
    command = [str(args.lab), "--adapter", args.adapter, str(work), model, str(inputs),
               str(destination), *map(str, target), str(count), args.precision, "--sequence-" + variant]
    # Use the original RGBA graph as the oracle. For timings keep both formats identical.
    if args.bgra and (variant == "regions" or count):
        command[-1] += "-bgra"
        if args.rotate and variant == "regions":
            command[-1] += "-rotate-fused" if args.fused else "-rotate"
    result = subprocess.run(command, capture_output=True, timeout=300)
    destination.with_suffix(".log").write_bytes(result.stdout + b"\n" + result.stderr)
    result.check_returncode()
    report = json.loads(result.stdout)
    expected = len(list(inputs.glob("*.png"))) * max(1, count)
    if [entry["i"] for entry in report["frames"]] != list(range(expected)):
        raise RuntimeError(f"Incomplete or unordered {label} result for {model} / {case}")
    if count and any(destination.glob("*.png")):
        raise RuntimeError("Timing exported a PNG")
    return report


def device(run):
    return {key: run[key] for key in ("adapter_vendor", "adapter_device", "no_fp16")}


def pass_count(case, model):
    source, target = SIZES[case]
    double = tuple(n * 2 for n in source)
    # CuNNy always fits. An exact 2x Anime4K output bypasses the fit stage.
    fit = 1
    if model != "cunny" and double == target:
        fit = 0
    elif model in ("anime4k-vl", "anime4k-ul"):
        if (all(a < b < 2 * a for a, b in zip(source, target)) or
                all(a < b for a, b in zip(double, target))):
            fit = 2
    return NETWORKS[model] + fit + 3  # classify, resolve, composite


def compare(args, case, model, work, inputs, target, kinds):
    folder = work / case / model
    folder.mkdir()
    full, partial = (exercise(args, case, model, work, inputs, target, mode, mode, 0)
                     for mode in ("full", "regions"))
    if device(full) != device(partial):
        raise RuntimeError("Compared different GPUs or precisions")
    records = []
    for index, kind in enumerate(kinds):
        name = f"{index:03}.png"
        with Image.open(folder / "full" / name) as ref, Image.open(folder / "regions" / name) as opt:
            if ref.size != target or ref.size != opt.size:
                raise RuntimeError(f"Unexpected size in {model} / {case} / {name}")
            a = np.asarray(ref.convert("RGBA"))
            b = np.asarray(opt.convert("RGBA"))
        changed = int(np.any(a != b, axis=2).sum())
        groups = [math.prod(g) for g in partial["frames"][index]["groups"]]
        if len(groups) != pass_count(case, model):
            raise RuntimeError("Wrong number of regional passes")
        records.append({"kind": kind, "different_pixels": changed, "groups": groups,
                        "sha256_rgba": hashlib.sha256(a).hexdigest()})
    initial = records[0]["groups"]
    checks = {
        "identical": all(r["different_pixels"] == 0 for r in records),
        "first_frame": min(initial) > 0,
        "dense": all(r["groups"] == initial for r in records if r["kind"] == "dense"),
        "repeated": all(not any(r["groups"]) for r in records if r["kind"] == "repeat"),
        "localized": all(0 < sum(r["groups"]) < sum(initial) for r in records if r["kind"] == "one-bit"),
    }
    return {"checks": checks, "device": device(full), "frames": records}


def resident(args, case, model, work, target, kinds, expected_device):
    # The dense transition from the black screen to the first frame is part
    # of the loop. Staying below 24 uncompressed input surfaces also fits HD.
    source = work / case / "frames"
    frames = work / case / model / "resident"
    frames.mkdir()
    indices = list(range(0, 4)) + list(range(10, 13)) + list(range(16, 19)) + list(range(20, 30))
    labels = ["dense" if i == 0 else kinds[i] for i in indices]
    for i, original in enumerate(indices):
        shutil.copyfile(source / f"{original:03}.png", frames / f"{i:03}.png")

    def stats(values):
        values = sorted(values)
        return {"count": len(values), "median_ms": statistics.median(values),
                "p95_ms": values[math.ceil(0.95 * len(values)) - 1], "mean_ms": statistics.mean(values)}

    trials = []
    for i, variant in enumerate(("full", "regions", "regions", "full")):
        run = exercise(args, case, model, work, frames, target, f"timing-{i}", variant, args.laps)
        if device(run) != expected_device:
            raise RuntimeError("Timed a different device or precision")
        grouped = {"all": []}
        for item in run["frames"]:
            elapsed = item["gpu_ms"]
            if elapsed is None:
                continue
            grouped.setdefault(labels[item["i"] % len(labels)], []).append(elapsed)
            grouped["all"].append(elapsed)
        if len(grouped["all"]) < len(run["frames"]) * 0.95 or set(grouped) != set(labels) | {"all"}:
            raise RuntimeError("Missing GPU timing samples")
        trials.append({"mode": variant, "gpu": {k: stats(v) for k, v in grouped.items()}})
    return trials


def check_capture(args):
    # Values divisible by 16 make both quarter-pixel filters exact in UNORM.
    # Keep alpha independent so an accidental premultiplication is visible.
    data = np.random.default_rng(721).integers(0, 16, (144, 256, 3), dtype=np.uint16) * 16
    for axis in (0, 1):
        edge = np.arange(data.shape[axis])
        left = np.take(data, np.maximum(edge - 1, 0), axis=axis)
        right = np.take(data, np.minimum(edge + 1, edge[-1]), axis=axis)
        data = np.stack(((3 * data + left) // 4, (3 * data + right) // 4), axis=axis + 1)
        data = data.reshape((288, -1, 3))
    y, x = np.indices(data.shape[:2])
    pixels = np.dstack((data, (11 * x + 7 * y) % 232 + 20)).astype(np.uint8)
    folder = args.output / "capture"
    folder.mkdir()
    Image.fromarray(pixels).save(folder / "input.png")
    report = {}
    for model in dict.fromkeys(args.model or NETWORKS):
        destination = args.output / model
        cmd = [str(args.lab), "--adapter", args.adapter, str(args.output), model, str(folder),
               str(destination), "823", "463", "0", args.precision, "--check-capture"]
        result = subprocess.run(cmd, capture_output=True, timeout=120)
        destination.with_suffix(".log").write_bytes(result.stdout + b"\n" + result.stderr)
        if result.returncode:
            raise RuntimeError(f"{model} failed: {result.stderr.decode(errors='replace')[-400:]}")
        report[model] = json.loads(result.stdout)
        if report[model] != dict(direct=True, recovered=True, alpha=True, restored=True, rotation=True):
            raise RuntimeError(f"Incomplete source coverage for {model}")
        print(model, "capture PASS", flush=True)
    (args.output / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lab", required=True, type=lambda p: Path(p).resolve(strict=True))
    parser.add_argument("--effects", required=True, type=lambda p: Path(p).resolve(strict=True))
    parser.add_argument("--output", required=True, type=lambda p: Path(p).resolve())
    parser.add_argument("--check-capture", action="store_true", help="Verify BGRA, alpha and confirmed grid transitions instead of animated cases")
    parser.add_argument("--bgra", action="store_true", help="Compare BGRA regional updates against original RGBA frames")
    parser.add_argument("--grid", action="store_true", help="Append isolated cells, sparse patterns and alpha changes")
    parser.add_argument("--fused", action="store_true", help="Share a capture comparison with the regional graph")
    parser.add_argument("--rotate", action="store_true", help="Keep the committed BGRA crop and reuse the spare for new frames")
    parser.add_argument("--model", choices=NETWORKS, action="append")
    parser.add_argument("--case", choices=SIZES, action="append")
    parser.add_argument("--precision", choices=("native", "fp32"), default="native")
    parser.add_argument("--adapter", choices=("auto", "intel", "nvidia", "amd", "warp"), default="auto")
    parser.add_argument("--laps", default=0, type=int, help="Resident GPU laps per timing run (0 disables timings)")
    args = parser.parse_args()
    if not 0 <= args.laps <= 200:
        parser.error("Expected 0..200 laps")
    if args.fused and not args.rotate:
        parser.error("--fused requires --rotate")
    if args.rotate and not args.bgra:
        parser.error("--rotate requires --bgra")
    if args.check_capture and args.grid:
        parser.error("--grid requires animated comparisons")
    if args.check_capture and args.bgra:
        parser.error("--check-capture already tests both formats")
    if args.check_capture and (args.case or args.laps):
        parser.error("Capture verification cannot select animated cases or timing laps")
    if args.output == args.effects or args.effects in args.output.parents:
        parser.error("Keep results outside the shader tree")
    args.output.mkdir(parents=True)
    (args.output / ".vn-effect-lab").touch()
    shutil.copytree(args.effects, args.output / "effects")
    if args.check_capture:
        return check_capture(args)
    report = {}
    for case in dict.fromkeys(args.case or ["fractional"]):
        size, target = SIZES[case]
        folder = args.output / case
        folder.mkdir()
        inputs = folder / "frames"
        kinds = stimuli(inputs, size, args.grid)
        for model in dict.fromkeys(args.model or NETWORKS):
            result = compare(args, case, model, args.output, inputs, target, kinds)
            result["rotate_capture"] = args.rotate
            result["fused_detection"] = args.fused
            result["region_format"] = "BGRA" if args.bgra else "RGBA"
            report[f"{case}/{model}"] = result
            ok = all(result["checks"].values())
            if args.laps and ok:
                result["timings"] = resident(args, case, model, args.output, target, kinds, result["device"])
            (args.output / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
            print(case, model, len(kinds), "PASS" if ok else result["checks"], flush=True)
    return int(not all(all(entry["checks"].values()) for entry in report.values()))


if __name__ == "__main__":
    raise SystemExit(main())
