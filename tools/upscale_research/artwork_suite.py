"""Compare VN upscalers on full-bleed original artwork and controlled CJK glyphs."""

import argparse
from collections import defaultdict
import hashlib
import io
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import sys

import numpy as np
from PIL import Image, ImageChops, ImageCms, ImageDraw, ImageFont, ImageOps

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "visual_bench"))
from benchmark import luma, read_image, write_json
from fixtures import draw_character, draw_environment, draw_sky, font_pair

from artwork_metrics import measure, reference_probes
from compare_upscalers import candidate_paths
from effectlab import render, sha256, stage_effect


CANDIDATES = ("cunny-4x16", "artcnn-c4f16", "ravu-lite-ar-r3", "anime4k-small")
LABELS = {"reference": "2× reference", "cunny-4x16": "CuNNy 4x16 NVL",
          "artcnn-c4f16": "ArtCNN C4F16", "ravu-lite-ar-r3": "RAVU Lite-AR R3",
          "anime4k-small": "Anime4K Small"}
TEXT = (
    ("雨が上がったら、裏通りを抜けよう。", "雨停以后，我们从后街绕过去。"),
    ("まだ窓の向こうに灯りが残っている。", "窗外还有一盏灯没有熄灭。"),
)


def dry_assets(work: Path) -> list[Path]:
    target = work / "originals"
    target.mkdir()
    result = []
    for index, (width, height) in enumerate(((1280, 960), (1440, 810))):
        phase = index * 0.018
        scene = draw_sky(width, height, phase)
        draw_environment(scene, phase, target_scale=2)
        draw_character(scene, target_scale=2)
        path = target / f"procedural-{index + 1}.png"
        scene.save(path)
        result.append(path)
    return result


def prepare_art(path: Path) -> tuple[Image.Image, dict]:
    encoded = path.read_bytes()
    with Image.open(io.BytesIO(encoded)) as raw:
        orientation = ImageOps.exif_transpose(raw)
        profile = orientation.info.get("icc_profile")
        rgb = orientation.convert("RGB")
        if profile:
            rgb = ImageCms.profileToProfile(rgb, ImageCms.getOpenProfile(io.BytesIO(profile)),
                                            ImageCms.createProfile("sRGB"), outputMode="RGB")
    width, height = rgb.size
    cropped_width, cropped_height = width // 4 * 4, height // 4 * 4
    if cropped_width < 384 or cropped_height < 320:
        raise ValueError(f"Original artwork is too small for CJK and texture probes: {path}")
    left, top = (width - cropped_width) // 2, (height - cropped_height) // 2
    box = (left, top, left + cropped_width, top + cropped_height)
    cropped = rgb.crop(box)
    return cropped, {"path": str(path), "sha256": hashlib.sha256(encoded).hexdigest(), "size": [width, height],
                     "reference_crop_pixels": box, "icc_to_srgb": bool(profile)}


def glyph_mask(size: tuple[int, int], position: tuple[int, int], text: str,
               font_path: Path, font_size: int, bitmap: bool) -> Image.Image:
    width, height = size
    if bitmap:
        native = Image.new("1", (width // 2, height // 2))
        brush = ImageDraw.Draw(native)
        brush.fontmode = "1"
        brush.text(position, text, font=ImageFont.truetype(font_path, font_size), fill=1, anchor="lt")
        return native.convert("L").resize(size, Image.Resampling.NEAREST)
    alpha = Image.new("L", size)
    brush = ImageDraw.Draw(alpha)
    brush.text(tuple(x * 2 for x in position), text, font=ImageFont.truetype(font_path, font_size * 2),
               fill=255, anchor="lt")
    return alpha


def compose_dialogue(art: Image.Image, fonts: tuple[Path, Path], lines: tuple[str, str],
                     bitmap: bool) -> tuple[Image.Image, Image.Image, int, list[dict]]:
    width, height = art.size[0] // 2, art.size[1] // 2
    panel_left = round(width * 0.035)
    panel_top = round(height * 0.746)
    panel = (panel_left * 2, panel_top * 2, (width - panel_left) * 2, round(height * 0.958) * 2)
    layer = Image.new("RGBA", art.size)
    ImageDraw.Draw(layer).rounded_rectangle(panel, radius=12, fill=(17, 23, 36, 210),
                                             outline=(185, 155, 146, 208), width=2)
    composed = Image.alpha_composite(art.convert("RGBA"), layer).convert("RGB")
    report = []
    glyph = Image.new("L", art.size)
    text_left = panel_left + max(10, round(width * 0.027))
    font_size = max(11, min(20, round(width * 0.020)))
    speaker = glyph_mask(art.size, (text_left, panel_top + 8), "林", fonts[0], font_size - 2, bitmap)
    composed.paste((233, 191, 159), (0, 0), speaker)
    for index, (text, font, rgb) in enumerate(zip(lines, reversed(fonts),
                                                   [(238, 235, 228), (211, 221, 234)], strict=True)):
        top = panel_top + 16 + font_size + int(index * font_size * 1.6)
        alpha = glyph_mask(art.size, (text_left, top), text, font, font_size, bitmap)
        bounds = alpha.getbbox()
        if bounds is None or bounds[2] >= panel[2] - 4 or bounds[3] >= panel[3] - 4:
            raise ValueError("The rendered CJK line does not fit its reference panel")
        composed.paste(rgb, (0, 0), alpha)
        glyph = ImageChops.lighter(glyph, alpha)
        report.append({"text": text, "native_font_px": font_size, "font": font.name,
                       "origin_source_px": [text_left, top], "reference_glyph_bounds": bounds})
    return composed, glyph, panel_top * 2, report


def prepare(args, work: Path) -> tuple[Path, list[dict], list[dict]]:
    dataset = work / "dataset"
    for key in ("reference", "source", "glyph-mask", "artwork"):
        (dataset / key).mkdir(parents=True)
    originals = dry_assets(work) if args.dry_run else [p.resolve(strict=True) for p in args.asset]
    fonts = font_pair(args.zh_font, args.ja_font)
    scenes, assets = [], []
    for index, (path, lines) in enumerate(zip(originals, TEXT, strict=True)):
        tag = re.sub(r"[^a-z0-9]+", "_", path.stem.lower()).strip("_")
        name = f"cg{index + 1}_{tag}"
        art, origin = prepare_art(path)
        art.save(dataset / "artwork" / f"{name}.png")
        assets.append({"name": name, **origin})
        for variant in ("aa", "bitmap"):
            reference, mask, panel_y, text = compose_dialogue(art, fonts, lines, variant == "bitmap")
            scene = f"{name}_{variant}"
            source_size = (reference.width // 2, reference.height // 2)
            reference.save(dataset / "reference" / f"{scene}.png")
            mask.save(dataset / "glyph-mask" / f"{scene}.png")
            reference.resize(source_size, Image.Resampling.BOX).save(dataset / "source" / f"{scene}.png")
            scenes.append({"name": scene, "sequence": name, "width": source_size[0], "height": source_size[1],
                           "font_variant": variant, "panel_y_reference_px": panel_y, "text": text})
    write_json(dataset / "manifest.json", {"schema": 1, "assets": assets, "scenes": scenes,
        "origin": "Procedural dry run" if args.dry_run else "Original generated VN artwork",
        "source_degradation": "2× BOX from the original-resolution composition",
        "fonts": [{"name": path.name, "sha256": sha256(path)} for path in fonts]})
    return dataset, scenes, assets


def codec_roundtrip(args, dataset: Path, scenes: list[dict], work: Path) -> tuple[dict, Path]:
    if args.codec_python:
        sys.path.insert(0, str(args.codec_python.resolve(strict=True)))
    import av
    from av.video.reformatter import VideoReformatter
    from encoded_restoration import DWELL_FRAMES, FRAME_RATE, decode_group, encode_group

    out = work / f"crf-{args.crf}"
    decoded = out / "decoded"
    decoded.mkdir(parents=True)
    groups = defaultdict(list)
    for scene in scenes:
        groups[scene["sequence"]].append(scene)
    videos = {}
    reformat = VideoReformatter()
    for label, group in groups.items():
        clip = out / f"{label}.mp4"
        encode_group(dataset, clip, group, args.crf, reformat)
        videos[label] = {"file": str(clip), "sha256": sha256(clip),
                         "frames": decode_group(clip, decoded, group, reformat)}
    return {"video_color": "H.264 8-bit yuv420p BT.709 limited", "encoder": "libx264", "crf": args.crf,
            "frames_per_second": FRAME_RATE, "dwell_frames": DWELL_FRAMES, "pyav": av.__version__,
            "videos": videos}, decoded


def save_contact_sheet(path: Path, title: str, rows: list[tuple[str, dict[str, Image.Image]]],
                       names: dict[str, str] | None = None) -> None:
    names = LABELS if names is None else names
    labels = tuple(names)
    cw, ch = 218, 104
    gutter, margin = 8, 12
    y_height = ch + 27
    sheet = Image.new("RGB", (cw * len(labels) + gutter * (len(labels) - 1) + 2 * margin,
                              (y_height * len(rows)) + 68), (26, 29, 37))
    brush = ImageDraw.Draw(sheet)
    brush.text((margin, 8), title, fill=(245, 245, 250))
    for j, label in enumerate(labels):
        brush.text((margin + j * (cw + gutter), 30), names[label], fill=(204, 212, 225))
    for i, (name, samples) in enumerate(rows):
        top = 48 + i * y_height
        brush.text((margin, top), name, fill=(204, 212, 225))
        for j, label in enumerate(labels):
            sheet.paste(samples[label], (margin + j * (cw + gutter), top + 18))
    sheet.save(path)


def summarize(results: list[dict]) -> list[dict]:
    means = []
    keys = sorted({(r["input"], r["font_variant"], r["model"]) for r in results})
    for kind, variant, model in keys:
        selected = [r["metrics"] for r in results if (r["input"], r["font_variant"], r["model"])
                    == (kind, variant, model)]

        def average(section: str, metric: str) -> float | None:
            values = [entry[section][metric] for entry in selected if entry[section][metric] is not None]
            return statistics.mean(values) if values else None

        directions = [axis for entry in selected for axis in entry["artwork"]["directions"].values()
                      if axis["normal_gradient_mae"] is not None]
        total = sum(axis["count"] for axis in directions)
        means.append({"input": kind, "font_variant": variant, "model": model, "scenes": len(selected),
                      "artwork_luma_mae": average("artwork", "luma_mae"),
                      "art_edge_envelope_excess": average("artwork", "edge_envelope_excess"),
                      "reference_weighted_gradient_mae": (
                          sum(axis["count"] * axis["normal_gradient_mae"] for axis in directions) / total
                          if total else None),
                      "texture_bandpass_mae": average("texture", "bandpass_mae"),
                      "texture_energy_ratio": average("texture", "energy_ratio"),
                      "glyph_luma_mae": average("glyph", "luma_mae"),
                      "halo_bright_error": average("glyph", "halo_bright_error"),
                      "halo_dark_error": average("glyph", "halo_dark_error")})
    return means


def run(args, root: Path) -> None:
    work = args.work.resolve()
    work.mkdir(parents=True)
    dataset, scenes, assets = prepare(args, work)
    if args.prepare_only:
        print(dataset / "manifest.json")
        return
    runner = Path(shutil.copy2(args.runner.resolve(strict=True), work / "EffectLab.exe"))
    enc = None
    inputs = {"clean": dataset / "source"}
    if args.crf is not None:
        enc, inputs[f"crf{args.crf}"] = codec_roundtrip(args, dataset, scenes, work)
    candidates = candidate_paths(root, root)
    if args.artcnn:
        candidates["artcnn-c4f16"] = (args.artcnn.resolve(strict=True), ())
    compiled = {name: stage_effect(work / "compilers" / name, candidates[name][0],
                                   root / "src/Effects", candidates[name][1]) for name in CANDIDATES}
    results, locations = [], []
    adapter = None
    contact = {kind: [] for kind in inputs}
    for scene in scenes:
        name = scene["name"]
        fit = scene["width"] * 2, scene["height"] * 2
        reference_file = dataset / "reference" / f"{name}.png"
        reference = read_image(reference_file, fit)
        mask_file = dataset / "glyph-mask" / f"{name}.png"
        with Image.open(mask_file) as glyph:
            probes = reference_probes(luma(reference), scene["panel_y_reference_px"], glyph)
        locations.append({"scene": name, "artwork_crop": probes.artwork_crop,
                          "text_crop": probes.text_crop, "glyph_mask_sha256": sha256(mask_file)})
        for kind, folder in inputs.items():
            source = folder / f"{name}.png"
            variants = {"reference": reference}
            for candidate in CANDIDATES:
                output = work / "renders" / kind / candidate / f"{name}.png"
                output.parent.mkdir(parents=True, exist_ok=True)
                execution = render(runner, work / "compilers" / candidate, source, output, fit, args.precision)
                device = execution["adapter_vendor"], execution["adapter_device"]
                if adapter is not None and adapter != device:
                    raise RuntimeError("The GPU changed across the artwork matrix")
                adapter = device
                candidate_image = read_image(output, fit)
                variants[candidate] = candidate_image
                results.append({"input": kind, "scene": name, "font_variant": scene["font_variant"],
                                "model": candidate, "size": fit, "input_sha256": sha256(source),
                                "reference_sha256": sha256(reference_file), "output_sha256": sha256(output),
                                "metrics": measure(luma(candidate_image), probes), "execution": execution})
            short = scene["sequence"].replace("_", " ")
            if scene["font_variant"] == "aa":
                contact[kind].append((f"{short} | artwork texture", {label: data.crop(probes.artwork_crop)
                                      for label, data in variants.items()}))
            contact[kind].append((f"{short} | {scene['font_variant']} text", {label: data.crop(probes.text_crop)
                                  for label, data in variants.items()}))
    for kind, rows in contact.items():
        save_contact_sheet(work / f"contact-{kind}.png", f"VN artwork and CJK probes | {kind}", rows)
    write_json(work / "artwork-suite.json", {"schema": 1, "source": "dry-run" if args.dry_run else "original-cg",
        "scope": "Actual D3D11 single-effect outputs at native 2×. Artwork and text masks from original reference.",
        "dataset_manifest_sha256": sha256(dataset / "manifest.json"), "assets": assets, "crops": locations,
        "precision": args.precision, "runner_sha256": sha256(runner), "effects": compiled,
        "codec": enc, "adapter": adapter, "summary": summarize(results), "results": results})
    print(work / "artwork-suite.json")


def main() -> None:
    root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--asset", nargs=2, type=Path)
    source.add_argument("--dry-run", action="store_true")
    for name in ("runner", "artcnn", "codec-python", "ja-font", "zh-font"):
        parser.add_argument(f"--{name}", type=Path)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--prepare-only", action="store_true")
    parser.add_argument("--crf", type=int, choices=range(52), metavar="0–51")
    parser.add_argument("--precision", choices=("native", "fp32"), default="native")
    args = parser.parse_args()
    if not args.prepare_only and not args.runner:
        parser.error("Provide --runner or use --prepare-only")
    try:
        run(args, root)
    except (ImportError, OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
