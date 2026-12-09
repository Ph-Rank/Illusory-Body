"""Compare original pixel-art scaling shaders with exact source-pixel area coverage."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import statistics
import subprocess
import tempfile

import numpy as np
from PIL import Image, ImageDraw


ROOT = Path(__file__).resolve().parents[2]
PALETTE = [(20, 25, 36), (45, 66, 85), (65, 108, 101), (95, 144, 96), (164, 182, 103),
           (84, 57, 73), (174, 78, 76), (235, 171, 113), (234, 225, 187), (113, 155, 192)]


def tactical_map():
    width, height = 191, 127
    y, x = np.indices((height, width))
    tile = (x // 12 + y // 12 * 3) % 7
    ink = np.where(tile < 2, 1, np.where(tile < 5, 2, 3))
    ink[((x + 2 * y) % 9 == 0) & (tile >= 2)] += 1
    picture = Image.fromarray(np.asarray(PALETTE, dtype=np.uint8)[ink])
    pen = ImageDraw.Draw(picture)
    for i in range(6):
        xx = 12 + 23 * i
        yy = 12 + (i * 19) % 62
        pen.rectangle((xx - 6, yy + 9, xx + 6, yy + 11), fill=PALETTE[0])
        pen.polygon([(xx - 5, yy + 7), (xx - 4, yy), (xx - 2, yy), (xx - 2, yy - 4),
                     (xx + 3, yy - 4), (xx + 3, yy), (xx + 5, yy + 2), (xx + 5, yy + 7)], fill=PALETTE[5])
        pen.rectangle((xx - 1, yy - 3, xx + 2, yy - 1), fill=PALETTE[7])
        pen.line((xx - 3, yy + 2, xx + 3, yy + 2), fill=PALETTE[6], width=2)
        pen.line((xx + 5, yy + 4, xx + 10, yy - 4), fill=PALETTE[8])
    pen.rectangle((0, 89, 190, 126), fill=PALETTE[0], outline=PALETTE[8])
    for i, length in enumerate((87, 53, 28)):
        yy = 96 + 9 * i
        pen.rectangle((9, yy, 100, yy + 4), outline=PALETTE[1])
        pen.rectangle((10, yy + 1, 10 + length, yy + 3), fill=PALETTE[4 + i])
    for xx in range(112, 179, 11):
        pen.rectangle((xx, 97, xx + 7, 107), outline=PALETTE[8])
        pen.point((xx + 3, 100), fill=PALETTE[9])
        pen.line((xx + 2, 104, xx + 5, 104), fill=PALETTE[9])
    return np.asarray(picture)


def average_axis(rgb, length, axis):
    values = np.moveaxis(rgb, axis, 0)
    size = len(values)
    result = np.empty((length, *values.shape[1:]), dtype=np.float64)
    for i in range(length):
        left, right = i * size, (i + 1) * size
        indices = np.arange(left // length, (right - 1) // length + 1)
        weights = np.minimum(right, (indices + 1) * length) - np.maximum(left, indices * length)
        result[i] = np.tensordot(weights / size, values[indices], axes=(0, 0))
    return np.moveaxis(result, 0, axis)


def reference(source, size):
    return np.rint(average_axis(average_axis(source.astype(float), size[0], 1), size[1], 0)).astype(np.uint8)


def run(lab, output, adapter, shaders, player_effects, samples):
    source = tactical_map()
    file = output / "tactical-map.png"
    Image.fromarray(source).save(file)
    results = {}
    cases = {"native": (191, 127), "integer": (573, 381), "fractional": (307, 204),
             "slight_reduction": (167, 111), "map_overview": (73, 49), "mixed_axes": (289, 79)}
    references = {label: reference(source, size) for label, size in cases.items()}
    product = player_effects / "VisualNovel/PixelCoverage.hlsl"
    for shader in [product, *shaders]:
        # Use the production graph for the player, with separate caches for
        # upstream comparators that EffectLab can load through its generic slot.
        production = shader == product
        folder = output / shader.stem
        effects = folder / "effects"
        staged = effects / ("VisualNovel/PixelCoverage.hlsl" if production else "Bilinear.hlsl")
        staged.parent.mkdir(parents=True)
        (folder / ".vn-effect-lab").touch()
        shutil.copyfile(shader, staged)
        shutil.copyfile(player_effects / "StubDefs.hlsli", effects / "StubDefs.hlsli")
        cases_scored = {}
        for label, (w, h) in cases.items():
            target = folder / (label + ".png")
            preset = "pixel-art" if production else "bilinear"
            result = subprocess.run([str(lab), "--adapter", adapter, str(folder), preset, str(file),
                                     str(target), str(w), str(h), str(samples), "native"], text=True,
                                    capture_output=True, timeout=30)
            if result.returncode:
                log = folder / "logs/effect-lab.log"
                detail = log.read_text(encoding="utf-8", errors="replace")[-1200:] if log.is_file() else ""
                raise RuntimeError(f"{shader.name} {label}: {result.stderr.strip()}\n{detail}")
            driver = json.loads(result.stdout)
            actual = np.asarray(Image.open(target).convert("RGB"))
            delta = np.abs(actual.astype(np.int16) - references[label].astype(np.int16))
            cases_scored[label] = dict(max=int(delta.max()), mae=round(float(delta.mean()), 5),
                                       outside_one=int(np.any(delta > 1, axis=2).sum()),
                                       gpu_median_ms=statistics.median(driver["gpu_ms"]) if driver["gpu_ms"] else None)
        results[shader.stem] = dict(sha256=hashlib.sha256(shader.read_bytes()).hexdigest(), preset=preset,
                                    adapter=[driver["adapter_vendor"], driver["adapter_device"]], cases=cases_scored)
    return results


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lab", type=Path, required=True)
    parser.add_argument("--adapter", default="intel", choices=("intel", "nvidia", "amd", "warp"))
    parser.add_argument("--player-effects", type=Path, default=ROOT / "src/Effects")
    parser.add_argument("--samples", type=int, default=0, choices=range(21))
    parser.add_argument("shaders", type=Path, nargs="*", help="additional upstream shaders for comparison")
    args = parser.parse_args()
    folder = Path(tempfile.mkdtemp(prefix="tactical-pixel-art-", dir=ROOT / "work"))
    print(folder, flush=True)
    result = run(args.lab.resolve(strict=True), folder, args.adapter, [s.resolve(strict=True) for s in args.shaders],
                 args.player_effects.resolve(strict=True), args.samples)
    (folder / "result.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(result))
    cases = result["PixelCoverage"]["cases"]
    if any(d["max"] > (0 if k in ("native", "integer") else 1) for k, d in cases.items()):
        raise SystemExit("Product output diverged from independent source pixel coverage")
