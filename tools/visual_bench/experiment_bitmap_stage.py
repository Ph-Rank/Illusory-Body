"""Measure the runtime bitmap stage on original CJK text and mixed-art panels."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys

import numpy as np
from PIL import Image, ImageDraw

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "shader_tests"))
from verify_indirect import native_case

from benchmark import luma, read_image, score_region, write_json
from fixtures import rectangle_pixels


def selected_pixels(size: tuple[int, int], bounds: list[float], scale: int) -> np.ndarray:
    width, height = size
    left, top, right, bottom = np.asarray(bounds, dtype=np.float32)
    x = (np.arange(width) + 0.5) / width
    y = (np.arange(height) + 0.5) / height
    return ((y[:, None] >= top) & (y[:, None] < bottom)
            & (x[None, :] >= left) & (x[None, :] < right)).repeat(scale, axis=0).repeat(scale, axis=1)


def overlay(
    runner: Path, source: Path, backdrop: Path, target: Path, original: tuple[int, int],
    output: tuple[int, int], bounds: list[float], adapter: str,
) -> tuple[np.ndarray, str, str]:
    args = [str(runner), "--overlay", adapter, str(source), str(backdrop), str(target),
            *(str(v) for v in original), *(str(v) for v in output), "bgra",
            *(str(v) for v in bounds)]
    run = subprocess.run(args, capture_output=True, text=True, timeout=50, check=False)
    if run.returncode or "bitmap=" not in run.stdout:
        raise RuntimeError(f"Bitmap stage failed: {run.stdout} {run.stderr}")
    mode = run.stdout.split("bitmap=", 1)[1].strip()
    device = run.stdout.splitlines()[0].partition("=")[2]
    return (np.frombuffer(target.read_bytes(), dtype=np.uint8).reshape(output[1], output[0], 4),
            mode, device)


def save_panel(work: Path, variants: dict[str, np.ndarray], source_size: tuple[int, int]) -> None:
    height, width = next(iter(variants.values())).shape[:2]
    bounds = rectangle_pixels((0.035, 0.74, 0.635, 0.952), (width, height))
    panels = [(key, Image.fromarray(pixels).convert("RGB").crop(bounds))
              for key, pixels in variants.items()]
    width, height = panels[0][1].size
    result = Image.new("RGB", (width, (height + 29) * len(panels)), (26, 28, 34))
    draw = ImageDraw.Draw(result)
    labels = {"bicubic": "CuNNy and Bicubic", "text_only": "Original point samples in text region",
              "whole_panel": "Original point samples across the full dialogue panel"}
    for i, (name, image) in enumerate(panels):
        y = i * (height + 29)
        draw.text((10, y + 7), labels[name], fill=(248, 247, 245))
        result.paste(image, (0, y + 29))
    result.save(work / f"mixed-panel-{source_size[0]}x{source_size[1]}.png")


def compare_scene(args, scene: dict, fit: tuple[int, int], work: Path,
                  prior: dict) -> dict:
    name = scene["name"]
    source_size = scene["width"], scene["height"]
    source = read_image(args.dataset / "source" / f"{name}.png", source_size)
    source_path = work / "source.rgba"
    baseline_path = work / "ordinary.rgba"
    overlay_path = work / "overlay.rgba"
    source_path.write_bytes(source.convert("RGBA").tobytes())
    adapter = native_case(args.fit_runner, args.compiled_work / "emitted-fp32/full/cunny",
                          source_path, baseline_path, source_size, fit, None, args.adapter == "warp",
                          compiled_planner=work)
    if adapter is None:
        raise ValueError("The ordinary fit runner did not identify its DXGI adapter")
    fit_device = tuple(int(adapter[key], 16) for key in ("vendor_id", "device_id"))
    baseline = np.frombuffer(baseline_path.read_bytes(), dtype=np.uint8).reshape(fit[1], fit[0], 4)
    narrow = [0.070, 0.803, 0.075 + 255 / source_size[0], 0.896]
    wide = scene["dialogue"]
    scale = fit[0] // source_size[0]
    actual_scale = fit == (source_size[0] * scale, source_size[1] * scale) and scale in (2, 3)
    results = {"fixture": name, "bitmap_font": scene["bitmap_text"], "source": source_size,
               "fit": fit, "adapter": adapter, "variants": {}}
    images = {"bicubic": baseline}
    nearest = np.asarray(source.resize(fit, Image.Resampling.NEAREST).convert("RGBA")) if actual_scale else None
    narrow_mask = selected_pixels(source_size, narrow, scale) if actual_scale else None
    reference = (luma(read_image(args.dataset / "reference" / f"{name}.png", fit))
                 if actual_scale and scale == 2 else None)
    for variant, bounds in (("text_only", narrow), ("whole_panel", wide)):
        rendered, mode, device = overlay(args.bitmap_runner, source_path, baseline_path, overlay_path,
                                         source_size, fit, bounds, args.adapter)
        images[variant] = rendered
        if tuple(int(part, 16) for part in device.split(":")) != fit_device:
            raise ValueError("The ordinary fit and bitmap stage selected different DXGI adapters")
        if mode != ("enabled" if actual_scale else "fallback"):
            raise ValueError(f"Unexpected stage decision at {name}, {fit}, {variant}")
        record = {"mode": mode, "normalized_region": bounds}
        if actual_scale:
            mask = selected_pixels(source_size, bounds, scale)
            outside = int(np.count_nonzero(rendered[~mask] != baseline[~mask]))
            inside = int(np.count_nonzero(rendered[mask] != nearest[mask]))
            if outside or inside:
                raise ValueError(f"Bitmap stage differs from independent pixel oracle at {name}, {variant}")
            record.update({"inside_nearest_differences": inside, "outside_bicubic_differences": outside,
                           "overlaid_pixels": int(mask.sum()),
                           "changed_rgb_codes_outside_narrow_region": int(
                               np.count_nonzero(rendered[~narrow_mask, :3] != baseline[~narrow_mask, :3]))})
            if reference is not None:
                actual_luma = luma(Image.fromarray(rendered).convert("RGB"))
                record["text_probe"] = score_region(actual_luma, reference, scene["text_probe"])
                record["body_probe"] = score_region(actual_luma, reference, narrow)
            key = scene["sequence"], scale, variant
            current_render = rendered[mask]
            current_source = nearest[mask]
            if key in prior:
                previous_name, previous_render, previous_source = prior[key]
                delta = current_render.astype(np.int16) - previous_render.astype(np.int16)
                original_delta = current_source.astype(np.int16) - previous_source.astype(np.int16)
                mismatch = np.count_nonzero(delta != original_delta)
                if mismatch:
                    raise ValueError("The protected temporal delta departed from current source pixels")
                record["temporal"] = {"previous": previous_name, "changed_codes": int(np.count_nonzero(delta)),
                                      "mismatched_codes": int(mismatch)}
            prior[key] = name, current_render, current_source
        elif not np.array_equal(rendered, baseline):
            raise ValueError("Ineligible final fit modified the Bicubic output")
        results["variants"][variant] = record
    if reference is not None:
        original_luma = luma(Image.fromarray(baseline).convert("RGB"))
        results["ordinary_bicubic"] = {"text_probe": score_region(original_luma, reference, scene["text_probe"]),
                                      "body_probe": score_region(original_luma, reference, narrow)}
    if name == "bitmap_pan01" and scale == 3:
        save_panel(work, images, source_size)
    return results


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("bitmap-runner", "fit-runner", "compiled-work", "dataset", "work"):
        parser.add_argument(f"--{name}", type=Path, required=True)
    parser.add_argument("--adapter", default="0x8086")
    args = parser.parse_args()
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    os.environ["VN_SHADER_TEST_BGRA8"] = "1"
    os.environ.pop("VN_SHADER_TEST_VENDOR", None)
    if args.adapter not in {"default", "warp"}:
        os.environ["VN_SHADER_TEST_VENDOR"] = args.adapter
    wanted = {"bitmap43_partial", "bitmap43_complete", "bitmap_pan00", "bitmap_pan01", "adv43_complete"}
    try:
        manifest = json.loads((args.dataset / "manifest.json").read_text(encoding="utf-8"))
        records = {record["name"]: record for record in manifest["scenes"] if record["name"] in wanted}
        if records.keys() != wanted:
            raise ValueError("The source dataset is missing a required bitmap or antialias fixture")
        temporal = {}
        results = []
        for scene in records.values():
            width, height = scene["width"], scene["height"]
            for scale in (2, 3) if scene["bitmap_text"] else (2,):
                results.append(compare_scene(args, scene, (width * scale, height * scale), work, temporal))
        scene = records["bitmap43_complete"]
        results.append(compare_scene(args, scene, (1200, 900), work, temporal))
        report = work / "bitmap-stage.json"
        write_json(report, {"schema": 1, "scope": ("Actual Magpie EffectCompiler FP32 stock CuNNy+Bicubic "
                    "followed by actual VnBitmapStage on exact fit. Visual-novel fixtures are synthetic."),
                           "results": results})
        print(report)
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
