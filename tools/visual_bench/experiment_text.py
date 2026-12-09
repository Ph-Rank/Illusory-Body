"""Evaluate small CJK halo-limit variants against captured CuNNy output."""

import argparse
import json
from pathlib import Path

import numpy as np
from PIL import Image

from benchmark import LUMA, read_image, score_region, write_json
from fixtures import rectangle_pixels

MARGINS = (0.0, 0.08, 0.16, 0.25)


def source_bounds(
    source: Image.Image, text_box: tuple[int, int, int, int],
) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    left, top, right, bottom = text_box
    source_pixels = np.asarray(source).astype(np.float32)
    x = np.floor((np.arange(left, right) + 0.5) * 0.5 - 0.5).astype(int)
    y = np.floor((np.arange(top, bottom) + 0.5) * 0.5 - 0.5).astype(int)
    columns = [np.clip(x + delta, 0, source.width - 1) for delta in range(2)]
    rows = [np.clip(y + delta, 0, source.height - 1) for delta in range(2)]
    nearby = np.stack([source_pixels[r[:, None], c[None, :]] for r in rows for c in columns])
    luminance = nearby @ LUMA
    return nearby.min(0), nearby.max(0), luminance.min(0), luminance.max(0)


def possible_outputs(
    candidate: np.ndarray, rgb_min: np.ndarray, rgb_max: np.ndarray,
    low: np.ndarray, high: np.ndarray, nearest: np.ndarray, linear: np.ndarray,
) -> dict[str, np.ndarray]:
    outputs = {"gpu-cunny": candidate, "rgb-clip": np.clip(candidate, rgb_min, rgb_max),
               "bilinear": linear, "nearest": nearest}
    signal = candidate @ LUMA
    for fraction in MARGINS:
        margin = (high - low) * fraction
        limited = np.clip(signal, low - margin, high + margin)
        adjusted = candidate + (limited - signal)[..., None]
        outputs[f"luma-margin-{fraction:.2f}"] = np.clip(np.round(adjusted), 0, 255)
    return outputs


def records_for_scene(
    record: dict, dataset: Path, captured: Path, temporal_cache: dict,
) -> list[dict]:
    name = record["name"]
    source_size = record["width"], record["height"]
    target = tuple(2 * dim for dim in source_size)
    source = read_image(dataset / "source" / f"{name}.png", source_size)
    reference = read_image(dataset / "reference" / f"{name}.png", target)
    actual = read_image(captured / f"{name}.png", target)
    text = rectangle_pixels(record["text_probe"], target)

    def sample(image: Image.Image) -> np.ndarray:
        return np.asarray(image.crop(text), dtype=np.float32)

    reference_rgb = sample(reference)
    original = sample(actual)
    ref_y = reference_rgb @ LUMA
    ref_chroma = (reference_rgb[:, :, 0] - reference_rgb[:, :, 1],
                  reference_rgb[:, :, 2] - reference_rgb[:, :, 1])
    min_rgb, max_rgb, min_y, max_y = source_bounds(source, text)
    lower_valid = np.minimum(min_y, ref_y)
    upper_valid = np.maximum(max_y, ref_y)
    sampled = possible_outputs(original, min_rgb, max_rgb, min_y, max_y,
                               sample(source.resize(target, Image.Resampling.NEAREST)),
                               sample(source.resize(target, Image.Resampling.BILINEAR)))
    measurements = []
    for label, rgb in sampled.items():
        signal = rgb @ LUMA
        local_over = np.maximum(signal - max_y, 0.0) + np.maximum(min_y - signal, 0.0)
        overshoot = np.maximum(signal - upper_valid, 0.0) + np.maximum(lower_valid - signal, 0.0)
        code = score_region(signal, ref_y, (0.0, 0.0, 1.0, 1.0))
        relative = (
            np.abs(rgb[:, :, 0] - rgb[:, :, 1] - ref_chroma[0]).mean()
            + np.abs(rgb[:, :, 2] - rgb[:, :, 1] - ref_chroma[1]).mean()
        ) * 0.5
        code.update(
            scene=name, method=label, bitmap=bool(record.get("bitmap_text", False)),
            source_envelope_excess=round(float(np.mean(local_over)), 5),
            reference_excess=round(float(np.mean(overshoot)), 5),
            chroma_mae=round(float(relative), 5),
        )
        error = signal - ref_y
        sequence = (record["sequence"], label)
        if sequence in temporal_cache:
            prior = temporal_cache[sequence]
            if prior.shape != error.shape:
                raise ValueError("A temporal sequence changed text probe dimensions")
            code["temporal_delta_mae"] = round(float(np.abs(error - prior).mean()), 5)
        temporal_cache[sequence] = error
        measurements.append(code)
    return measurements


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dataset", type=Path, required=True)
    parser.add_argument("--captured", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    try:
        manifest = json.loads((args.dataset / "manifest.json").read_text(encoding="utf-8"))
        if manifest.get("schema") != 1 or manifest.get("target_scale") != 2:
            raise ValueError("Expected controlled 2× benchmark input")
        carry = {}
        answers = [measurement for scene in manifest["scenes"]
                   for measurement in records_for_scene(scene, args.dataset, args.captured, carry)]
        args.output.parent.mkdir(parents=True, exist_ok=True)
        write_json(args.output, {
            "schema": 1,
            "scope": ("CPU postprocess hypotheses on actual GPU CuNNy stock frames. Synthetic CJK "
                      "antialias and native bitmap fixtures. No candidate GPU/timing claim."),
            "reference_excess": ("Mean luma overshoot beyond both the four source texels and known "
                                 "high-resolution reference at each sample, in 8-bit luma units."),
            "results": answers,
        })
        print(args.output)
    except (OSError, ValueError, KeyError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
