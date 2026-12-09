"""Generate visual-novel fixtures and compare CPU or externally captured results."""

import argparse
from dataclasses import asdict
import hashlib
import json
import math
from pathlib import Path
from time import perf_counter

import numpy as np
from PIL import Image, ImageDraw

from fixtures import SCENES, Rect, font_pair, rectangle_pixels, render

RESAMPLING = {
    "nearest": Image.Resampling.NEAREST,
    "bilinear": Image.Resampling.BILINEAR,
    "bicubic": Image.Resampling.BICUBIC,
    "lanczos": Image.Resampling.LANCZOS,
}
LUMA = np.asarray([0.2126, 0.7152, 0.0722], dtype=np.float32)
FEATHER_PIXELS = 8.0


def write_json(path: Path, record: object) -> None:
    path.write_text(json.dumps(record, ensure_ascii=False, indent=2, allow_nan=False) + "\n",
                    encoding="utf-8")


def generate(output: Path, chinese: Path | None, japanese: Path | None, samples: int) -> None:
    fonts = font_pair(chinese, japanese)
    (output / "source").mkdir(parents=True, exist_ok=True)
    (output / "reference").mkdir(exist_ok=True)
    records = []
    for scene in SCENES:
        reference = render(scene, fonts, samples)
        source = reference.resize((scene.width, scene.height), Image.Resampling.BOX)
        reference.save(output / "reference" / f"{scene.name}.png")
        source.save(output / "source" / f"{scene.name}.png")
        records.append(asdict(scene))
    write_json(output / "manifest.json", {
        "schema": 1,
        "source_degradation": "Pillow 2x box downsample from the 2x reference",
        "target_scale": 2,
        "reference_supersampling": samples,
        "suggested_dialogue_feather_source_pixels": FEATHER_PIXELS,
        "fonts": [
            {"name": path.name, "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}
            for path in fonts
        ],
        "scenes": records,
    })
    print(f"Generated {len(records)} scenes in {output}")


def dialogue_weight(
    output_size: tuple[int, int], source_size: tuple[int, int], rect: Rect,
    feather_pixels: float, strength: float = 1.0,
) -> np.ndarray:
    """Match the shader's normalized rectangle and outward source-pixel feather."""
    width, height = output_size
    source_width, source_height = source_size
    left, top, right, bottom = rect
    if not all(0.0 <= bound <= 1.0 for bound in rect):
        raise ValueError("Dialogue bounds must be normalized in [0, 1]")
    if feather_pixels < 0.0 or not 0.0 <= strength <= 1.0:
        raise ValueError("Protection requires a nonnegative feather and strength in [0, 1]")
    if strength == 0.0 or left >= right or top >= bottom:
        return np.zeros((height, width), dtype=np.float32)

    x = (np.arange(width, dtype=np.float32) + 0.5) / width
    y = (np.arange(height, dtype=np.float32) + 0.5) / height
    x_distance = np.maximum(left - x, x - right) * source_width
    y_distance = np.maximum(top - y, y - bottom) * source_height
    distance = np.maximum(y_distance[:, None], x_distance[None, :])
    if feather_pixels == 0:
        return (distance <= 0).astype(np.float32) * strength
    t = np.clip(distance / feather_pixels, 0.0, 1.0)
    return (1.0 - t * t * (3.0 - 2.0 * t)) * strength


def composite(
    candidate: Image.Image, baseline: Image.Image, source_size: tuple[int, int],
    rect: Rect, feather_pixels: float,
) -> Image.Image:
    weight = dialogue_weight(candidate.size, source_size, rect, feather_pixels)
    return Image.composite(baseline, candidate, Image.fromarray(np.rint(weight * 255).astype(np.uint8)))


def read_image(path: Path, expected_size: tuple[int, int]) -> Image.Image:
    with Image.open(path) as image:
        if image.size != expected_size:
            raise ValueError(f"{path} is {image.size}, expected {expected_size}")
        return image.convert("RGB")


def luma(image: Image.Image) -> np.ndarray:
    return np.asarray(image, dtype=np.float32) @ LUMA


def score_region(candidate: np.ndarray, reference: np.ndarray, roi: Rect) -> dict:
    size = (reference.shape[1], reference.shape[0])
    left, top, right, bottom = rectangle_pixels(roi, size)
    actual = candidate[top:bottom, left:right]
    expected = reference[top:bottom, left:right]
    difference = actual - expected
    mse = float(np.mean(difference ** 2, dtype=np.float64))
    edges = []
    for axis in (0, 1):
        actual_gradient = np.diff(actual, axis=axis)
        expected_gradient = np.diff(expected, axis=axis)
        edges.append(float(np.mean(np.abs(actual_gradient - expected_gradient), dtype=np.float64)))
    return {
        "luma_mae": round(float(np.mean(np.abs(difference), dtype=np.float64)), 5),
        "luma_psnr_db": round(20 * math.log10(255.0 / math.sqrt(mse)), 5) if mse > 0 else None,
        "gradient_mae": round(sum(edges) / 2.0, 5),
    }


def comparison_sheet(
    outputs: dict[str, Image.Image], reference: Image.Image, text_probe: Rect, destination: Path
) -> None:
    previews = {"reference": reference, **outputs}
    columns = 3
    card_width = 410
    margin = 12
    thumb_width = card_width - margin * 2
    thumb_height = round(reference.height * thumb_width / reference.width)
    card_height = thumb_height + 162
    sheet = Image.new("RGB", (columns * card_width, math.ceil(len(previews) / columns) * card_height),
                      "#1c2030")
    draw = ImageDraw.Draw(sheet)
    text_box = rectangle_pixels(text_probe, reference.size)
    for index, (name, full) in enumerate(previews.items()):
        x = (index % columns) * card_width + margin
        y = (index // columns) * card_height + margin
        draw.text((x, y), name, fill="#f4dbc9")
        sheet.paste(full.resize((thumb_width, thumb_height), Image.Resampling.LANCZOS), (x, y + 22))
        # Native output pixels distinguish adjacent strokes at the same scale.
        excerpt_width = min(text_box[2] - text_box[0], thumb_width)
        excerpt_height = min(text_box[3] - text_box[1], 110)
        excerpt = full.crop((text_box[0], text_box[1], text_box[0] + excerpt_width,
                             text_box[1] + excerpt_height))
        sheet.paste(excerpt, (x, y + 40 + thumb_height))
    sheet.save(destination)


def compare(
    dataset: Path, output: Path, candidate: Path | None, feather: float,
    render_sheets: bool, captures: dict[str, Path],
) -> None:
    manifest = json.loads((dataset / "manifest.json").read_text(encoding="utf-8"))
    if manifest.get("schema") != 1 or manifest.get("target_scale") != 2:
        raise ValueError("Expected schema 1 and a 2x source-to-reference scale")
    output.mkdir(parents=True, exist_ok=True)
    measurements = []
    previous_signals = {}
    visual_scenes = {"adv43_complete", "adv43_choice", "bitmap43_complete", "pan00", "nvl_page"}
    for record in manifest["scenes"]:
        name = record["name"]
        sequence = record["sequence"]
        source_size = (record["width"], record["height"])
        target_size = (source_size[0] * 2, source_size[1] * 2)
        reference = read_image(dataset / "reference" / f"{name}.png", target_size)
        source = read_image(dataset / "source" / f"{name}.png", source_size)
        reference_luma = luma(reference)

        outputs = {}
        times = {}
        for method, filter_mode in RESAMPLING.items():
            begin = perf_counter()
            outputs[method] = source.resize(target_size, filter_mode)
            times[method] = (perf_counter() - begin) * 1000.0
        begin = perf_counter()
        outputs["protected-lanczos"] = composite(
            outputs["lanczos"], outputs["bilinear"], source_size, record["dialogue"], feather,
        )
        times["protected-lanczos"] = (perf_counter() - begin) * 1000.0

        if candidate is not None:
            outputs["external"] = read_image(candidate / f"{name}.png", target_size)
            begin = perf_counter()
            outputs["protected-external"] = composite(
                outputs["external"], outputs["bilinear"], source_size, record["dialogue"], feather,
            )
            times["protected-external"] = (perf_counter() - begin) * 1000.0

        for label, capture_directory in captures.items():
            if label in outputs or label == "reference":
                raise ValueError(f"Capture label conflicts with a built-in method: {label}")
            outputs[label] = read_image(capture_directory / f"{name}.png", target_size)

        regions = {
            "whole": (0.0, 0.0, 1.0, 1.0),
            "artwork_probe": record["artwork_probe"],
            "text_probe": record["text_probe"],
        }
        for method, image in outputs.items():
            signal = luma(image)
            score = {
                "scene": name,
                "method": method,
                "cpu_operation_ms": round(times[method], 4) if method in times else None,
                "regions": {region: score_region(signal, reference_luma, roi)
                            for region, roi in regions.items()},
            }
            residual = signal - reference_luma
            key = (sequence, method)
            if key in previous_signals:
                previous_scene, previous_residual = previous_signals[key]
                score["temporal_delta_from"] = previous_scene
                score["temporal_delta_mae"] = round(
                    float(np.mean(np.abs(residual - previous_residual), dtype=np.float64)), 5
                )
            previous_signals[key] = (name, residual)
            measurements.append(score)
        if render_sheets and name in visual_scenes:
            comparison_sheet(outputs, reference, record["text_probe"], output / f"{name}-comparison.png")

    write_json(output / "results.json", {
        "schema": 1,
        "timings": "Local CPU operation only; excludes capture, GPU, disk I/O and presentation",
        "dataset": str(dataset),
        "feather_source_pixels": feather,
        "candidate": str(candidate) if candidate else None,
        "captures": {name: str(path) for name, path in captures.items()},
        "measurements": measurements,
    })
    print(f"Wrote {len(measurements)} measurements to {output / 'results.json'}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    subcommands = parser.add_subparsers(dest="command", required=True)

    generate_args = subcommands.add_parser("generate", help="Write source/reference frames.")
    generate_args.add_argument("--out", type=Path, required=True)
    generate_args.add_argument("--zh-font", type=Path)
    generate_args.add_argument("--ja-font", type=Path)
    generate_args.add_argument("--reference-samples", type=int, choices=(1, 2), default=2)

    compare_args = subcommands.add_parser("compare", help="Measure baseline and candidate frames.")
    compare_args.add_argument("--dataset", type=Path, required=True)
    compare_args.add_argument("--out", type=Path, required=True)
    compare_args.add_argument("--external", type=Path)
    compare_args.add_argument("--feather", type=float, default=FEATHER_PIXELS)
    compare_args.add_argument("--no-sheets", action="store_true")
    compare_args.add_argument("--capture", nargs=2, action="append", metavar=("NAME", "DIRECTORY"),
                              default=[], help="Score untouched external output. Repeat to compare.")

    args = parser.parse_args()
    try:
        if args.command == "generate":
            generate(args.out, args.zh_font, args.ja_font, args.reference_samples)
        else:
            captures = {label: Path(directory) for label, directory in args.capture}
            if len(captures) != len(args.capture):
                raise ValueError("Capture names must be unique")
            compare(args.dataset, args.out, args.external, args.feather, not args.no_sheets,
                    captures)
    except (OSError, ValueError, KeyError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
