"""Validate and measure the fixed-2× SSimSuperRes port in EffectLab."""

import argparse
import json
from pathlib import Path
import statistics
import subprocess
import sys

import numpy as np
from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "visual_bench"))
from benchmark import luma, read_image, write_json

from artwork_metrics import measure, reference_probes
from artwork_suite import save_contact_sheet, summarize
from effectlab import render, sha256, stage_effect


Y709 = np.array([0.2126, 0.7152, 0.0722], dtype=np.float64)
CROSS = ((0, 0), (-1, 0), (1, 0), (0, -1), (0, 1))
LABELS = ("mitchell", "ssim-rgb", "ssim-luma")
QUALITY_LABELS = {"reference": "2× reference", "mitchell": "Mitchell base",
                  "ssim-rgb": "SSimSuperRes RGB", "ssim-luma": "SSimSuperRes fixed chroma"}


def mitchell(distance: np.ndarray) -> np.ndarray:
    b, c = 0.334, 0.333
    x = np.abs(distance)
    center = ((2 - 1.5 * b - c) * x + (-3 + 2 * b + c)) * x ** 2 + 1 - b / 3
    edge = (((-b / 6 - c) * x + (b + 5 * c)) * x + (-2 * b - 8 * c)) * x + 4 * b / 3 + 4 * c
    return np.where(x < 1, center, np.where(x < 2, edge, 0))


def half(pixels: np.ndarray) -> np.ndarray:
    return pixels.astype(np.float16).astype(np.float64)


def up_axis(pixels: np.ndarray, dimension: int) -> np.ndarray:
    src = np.moveaxis(pixels, dimension, 0)
    n = src.shape[0]
    coords = (np.arange(2 * n) + 0.5) / 2 - 0.5
    tab = np.floor(coords).astype(int)
    result = np.zeros((2 * n, *src.shape[1:]))
    for offset in (-1, 0, 1, 2):
        indices = tab + offset
        factors = mitchell(coords - indices).reshape(-1, 1, 1)
        result += src[np.clip(indices, 0, n - 1)] * factors
    return np.moveaxis(result, 0, dimension)


def moments_down(pixels: np.ndarray, dimension: int) -> np.ndarray:
    packed = np.concatenate((pixels[..., :3], ((pixels[..., :3] ** 2) @ Y709)[..., None]), axis=2)
    src = np.moveaxis(packed, dimension, 0)
    n = src.shape[0]
    centers = np.arange(n // 2) * 2
    offsets = np.arange(-3, 5)
    weights = mitchell((offsets - 0.5) * 0.5)
    weights /= weights.sum()
    result = sum(weight * src[np.clip(centers + offset, 0, n - 1)]
                 for offset, weight in zip(offsets, weights, strict=True))
    result = np.moveaxis(result, 0, dimension)
    result[..., 3] = np.maximum(np.abs(result[..., 3] - (result[..., :3] ** 2) @ Y709), 5e-7)
    return result


def gather(pixels: np.ndarray, x: np.ndarray, y: np.ndarray, dx: int, dy: int) -> np.ndarray:
    h, w = pixels.shape[:2]
    return pixels[np.clip(y + dy, 0, h - 1)[:, None], np.clip(x + dx, 0, w - 1)[None, :]]


def local_variance(pixels: np.ndarray) -> np.ndarray:
    h, w = pixels.shape[:2]
    shifted = [gather(pixels, np.arange(w), np.arange(h), dx, dy) for dx, dy in CROSS]
    weights = (0.5,) + (0.125,) * 4
    means = sum(a * b for a, b in zip(shifted, weights, strict=True))
    return sum((a - means) ** 2 @ Y709 * b for a, b in zip(shifted, weights, strict=True))


def simulate(input_bytes: np.ndarray) -> dict[str, np.ndarray]:
    source = input_bytes.astype(np.float64) / 255
    height, width = source.shape[:2]
    base = half(up_axis(up_axis(source, 1), 0))
    vertical = half(moments_down(base, 0))
    low = moments_down(vertical, 1)
    low[..., 3] += (vertical[:, ::2, 3] + vertical[:, 1::2, 3]) * 0.5
    low = half(low)
    variance = half(np.maximum(np.stack((local_variance(source), local_variance(low[..., :3])), -1), 1e-6))

    xx = np.arange(width * 2)
    yy = np.arange(height * 2)
    xc, yc = xx // 2, yy // 2
    phase_x = np.where(xx % 2, 0.25, -0.25)
    phase_y = np.where(yy % 2, 0.25, -0.25)
    offsets = [-1, 0, 1]
    ms = sum(gather(low[..., 3], xc, yc, dx, dy) * (0.5 if dx == 0 else 0.25)
             * (0.5 if dy == 0 else 0.25) for dx in offsets for dy in offsets)
    accumulated = np.zeros_like(base)
    total = np.zeros(base.shape[:2], dtype=np.float64)
    for dx in offsets:
        for dy in offsets:
            average = gather(low, xc, yc, dx, dy)
            reg = gather(variance, xc, yc, dx, dy)
            factor = -1.5 * np.sqrt(reg[..., 0] / np.maximum(reg[..., 1] + ms, 1e-6))
            denominator = np.maximum(((base - average[..., :3]) ** 2) @ Y709 + average[..., 3], 5e-7)
            window = np.cos(np.pi * (dx - phase_x[None, :]) / 3) * np.cos(np.pi * (dy - phase_y[:, None]) / 3)
            weight = window / denominator
            term = gather(source, xc, yc, dx, dy) + average[..., :3] * factor[..., None]
            term -= base * (1 + factor[..., None])
            accumulated += term * weight[..., None]
            total += weight
    correction = accumulated / total[..., None]
    clipped = np.clip(base, 0, 1)
    luma_delta = np.clip(correction @ Y709, -clipped.min(axis=2), 1 - clipped.max(axis=2))

    def codes(data: np.ndarray) -> np.ndarray:
        return np.rint(np.clip(data, 0, 1) * 255).astype(np.uint8)

    return {"mitchell": codes(base), "ssim-rgb": codes(base + correction),
            "ssim-luma": codes(clipped + luma_delta[..., None])}


def stage(work: Path, root: Path, include_zero: bool = False) -> dict[str, dict]:
    generated = work / "generated"
    generated.mkdir()
    original = root / "tools/upscale_research/effects/SSimSuperRes_2x.hlsl"
    text = original.read_text(encoding="utf-8")
    native_marker = "//!LABEL Preserve baseline chroma\n//!DEFAULT 0"
    strength_marker = "//!LABEL Correction strength\n//!DEFAULT 1.0"
    texture_marker = "//!TEXTURE\n//!WIDTH INPUT_WIDTH * 2\n//!HEIGHT INPUT_HEIGHT\n"
    if text.count(native_marker) != 1 or text.count(strength_marker) != 1 or text.count(texture_marker) != 1:
        raise ValueError("SSim source layout changed")
    common_and_first = text.split("//!COMMON\n", 1)[1].split("//!PASS 2\n", 1)[0]
    baseline = text.split(texture_marker, 1)[0] + "//!COMMON\n" + common_and_first + """//!PASS 2
//!DESC Baseline output
//!IN Base
//!OUT OUTPUT
//!BLOCK_SIZE 8, 8
//!NUM_THREADS 8, 8
void Pass2(uint2 blockStart, uint3 tid) {
    const uint2 p = blockStart + tid.xy;
    if (all(p < GetOutputSize())) OUTPUT[p] = float4(saturate(Base.Load(int3(p, 0)).rgb), 1.0);
}
"""
    variants = {"mitchell": baseline, "ssim-rgb": text,
                "ssim-luma": text.replace(native_marker, native_marker.replace("DEFAULT 0", "DEFAULT 1"), 1)}
    if include_zero:
        variants["ssim-zero"] = text.replace(strength_marker,
            strength_marker.replace("DEFAULT 1.0", "DEFAULT 0.0"), 1)
    result = {}
    for name, hlsl in variants.items():
        staged = generated / f"{name}.hlsl"
        staged.write_text(hlsl, encoding="utf-8", newline="\n")
        result[name] = stage_effect(work / "compilers" / name, staged, root / "src/Effects")
    return result


def verify(args, work: Path, root: Path) -> dict:
    effects = stage(work, root, include_zero=True)
    rng = np.random.default_rng(4925)
    colors = rng.integers(0, 256, (17, 21, 3), dtype=np.uint8)
    gray = np.repeat(rng.integers(32, 203, (15, 27, 1), dtype=np.uint8), 3, axis=2)
    flat = np.full((9, 7, 3), (208, 98, 31), dtype=np.uint8)
    hard = np.zeros((15, 19, 3), dtype=np.uint8)
    hard[:, :5] = (255, 20, 0)
    hard[:, 5:12] = (0, 244, 70)
    hard[:, 12:] = (16, 60, 255)
    results = []
    for label, pixels in {"odd-rgb": colors, "odd-gray": gray, "flat-color": flat,
                          "gamut-boundary": hard}.items():
        source = work / f"{label}.png"
        Image.fromarray(pixels).save(source)
        expected = simulate(pixels)
        rendered = {}
        for name in effects:
            target = work / f"{label}-{name}.png"
            size = pixels.shape[1] * 2, pixels.shape[0] * 2
            stats = render(args.runner, work / "compilers" / name, source, target, size, "fp32")
            actual = np.asarray(read_image(target, size))
            rendered[name] = actual
            ideal = expected["mitchell" if name == "ssim-zero" else name]
            difference = np.abs(ideal.astype(np.int16) - actual.astype(np.int16))
            if difference.max() > 2:
                point = np.unravel_index(np.argmax(difference), difference.shape)
                raise ValueError(f"{label}/{name} departed from CPU by {difference[point]} codes at {point}")
            results.append({"case": label, "variant": name, "size": size,
                            "max_code_difference": int(difference.max()),
                            "different_codes": int(np.count_nonzero(difference)), "execution": stats})
        if not np.array_equal(rendered["ssim-zero"], rendered["mitchell"]):
            raise ValueError("Strength zero differed from the standalone paired base")
        luma_diff = rendered["ssim-luma"].astype(np.int16) - rendered["mitchell"].astype(np.int16)
        if np.ptp(luma_diff, axis=2).max() > 1:
            raise ValueError(f"The fixed-chroma shader changed encoded RGB chroma at {label}")
        if label == "odd-rgb" and np.array_equal(rendered["ssim-rgb"], rendered["mitchell"]):
            raise ValueError("The correction did not alter the nonuniform reference")
    return {"scope": "Explicit planar fixed-2× CPU oracle, FP32 arithmetic and half-float working textures.",
            "runner_sha256": sha256(args.runner), "effects": effects, "results": results,
            "zero_strength_byte_parity": True, "maximum_chroma_difference_codes": 1}


def matrix(args, work: Path, root: Path) -> dict:
    effects = stage(work, root)
    dataset = args.dataset.resolve()
    sources = {"clean": dataset / "source"}
    coded = {}
    if args.encoded:
        suite = json.loads((dataset.parent / "artwork-suite.json").read_text(encoding="utf-8"))
        codec = suite["codec"]
        if suite["dataset_manifest_sha256"] != sha256(dataset / "manifest.json") or codec["crf"] != 34:
            raise ValueError("The supplied decoded frames require a verified CRF34 artwork suite")
        coded = {name: evidence["sha256"] for group in codec["videos"].values()
                 for name, evidence in group["frames"].items()}
        sources["crf34"] = args.encoded.resolve()
    manifest = json.loads((dataset / "manifest.json").read_text(encoding="utf-8"))
    results = []
    rows = {kind: [] for kind in sources}
    for scene in manifest["scenes"]:
        name = scene["name"]
        size = scene["width"] * 2, scene["height"] * 2
        ref_file = dataset / "reference" / f"{name}.png"
        reference = read_image(ref_file, size)
        with Image.open(dataset / "glyph-mask" / f"{name}.png") as alpha:
            probes = reference_probes(luma(reference), scene["panel_y_reference_px"], alpha)
        for kind, source_dir in sources.items():
            source = source_dir / f"{name}.png"
            if kind == "crf34" and sha256(source) != coded[name]:
                raise ValueError(f"Decoded CRF34 frame changed for {name}")
            views = {"reference": reference}
            for method in LABELS:
                target = work / "renders" / kind / method / f"{name}.png"
                target.parent.mkdir(parents=True, exist_ok=True)
                stats = render(args.runner, work / "compilers" / method, source, target, size, "native")
                result = read_image(target, size)
                views[method] = result
                results.append({"input": kind, "font_variant": scene["font_variant"], "scene": name,
                    "model": method, "metrics": measure(luma(result), probes),
                    "input_sha256": sha256(source), "reference_sha256": sha256(ref_file),
                    "output_sha256": sha256(target), "execution": stats})
            label = scene["sequence"].split("_", 1)[1].replace("_", " ")
            if scene["font_variant"] == "aa":
                rows[kind].append((f"{label} | detail", {variant: image.crop(probes.artwork_crop)
                                                         for variant, image in views.items()}))
            rows[kind].append((f"{label} | {scene['font_variant']} text", {variant: image.crop(probes.text_crop)
                                                                         for variant, image in views.items()}))
    for kind, output_rows in rows.items():
        save_contact_sheet(work / f"contact-{kind}.png", f"Paired SSimSuperRes comparison | {kind}",
                           output_rows, QUALITY_LABELS)
    return {"scope": "Paired base and SSSR effects on original CG at exactly 2×.",
            "runner_sha256": sha256(args.runner), "effects": effects, "summary": summarize(results),
            "results": results}


def timing(args, work: Path, root: Path) -> dict:
    effects = stage(work, root)
    dataset = args.dataset.resolve()
    art = json.loads((dataset / "manifest.json").read_text(encoding="utf-8"))
    results = []
    for scene in art["scenes"]:
        if scene["font_variant"] != "aa":
            continue
        name = scene["name"]
        size = scene["width"] * 2, scene["height"] * 2
        source = dataset / "source" / f"{name}.png"
        timings = {label: [] for label in LABELS}
        adapter = None
        for index in range(3):
            for method in LABELS[index:] + LABELS[:index]:
                output = work / f"{name}-{method}-{index}.png"
                stats = render(args.runner, work / "compilers" / method, source, output, size, "native", 12)
                device = stats["adapter_vendor"], stats["adapter_device"]
                if adapter is not None and adapter != device:
                    raise RuntimeError("GPU changed during repeated timing")
                adapter = device
                samples = stats["gpu_ms"]
                if len(samples) != 12 or min(samples) <= 0:
                    raise RuntimeError("Incomplete or disjoint GPU timestamps")
                timings[method].append(samples)
        for method, rounds in timings.items():
            flat = [value for sample in rounds for value in sample]
            results.append({"fixture": name, "size": size, "method": method, "adapter": adapter,
                            "median_ms": statistics.median(flat), "p95_ms": float(np.quantile(flat, 0.95)),
                            "rounds_ms": rounds})
    return {"scope": "EffectLab GPU timestamps around complete fixed-2× graphs. No capture or present.",
            "conditions": args.conditions, "runner_sha256": sha256(args.runner),
            "effects": effects, "results": results}


def main() -> None:
    root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", choices=("verify", "matrix", "timing"), required=True)
    for name in ("runner", "work"):
        parser.add_argument(f"--{name}", type=Path, required=True)
    for name in ("dataset", "encoded"):
        parser.add_argument(f"--{name}", type=Path)
    parser.add_argument("--conditions")
    args = parser.parse_args()
    if args.mode != "verify" and not args.dataset:
        parser.error("Matrix and timing require --dataset")
    if args.mode == "timing" and not args.conditions:
        parser.error("Record timing conditions")
    try:
        args.runner = args.runner.resolve(strict=True)
        work = args.work.resolve()
        work.mkdir(parents=True)
        operation = {"verify": verify, "matrix": matrix, "timing": timing}[args.mode]
        result = operation(args, work, root)
        report = work / f"ssim-{args.mode}.json"
        write_json(report, result)
        print(report)
    except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
