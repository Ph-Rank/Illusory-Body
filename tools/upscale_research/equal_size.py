"""Evaluate the native presets when streaming fixes the desktop output to its input size."""

import argparse
import json
from pathlib import Path

import numpy as np
from PIL import Image

from artwork_metrics import measure, reference_probes
from artwork_suite import save_contact_sheet, summarize
from effectlab import render, sha256, stage_effect


REPO = Path(__file__).resolve().parents[2]
EFFECTS = REPO / "src/Effects"
LUMA = np.array([0.2126, 0.7152, 0.0722], dtype=np.float32)
SHADERS = {
    "lanczos": ("Lanczos.hlsl", ()),
    "bicubic": ("Bicubic.hlsl", ()),
    "cunny": ("CuNNy2/CuNNy-4x16-NVL.hlsl", ()),
    "cunny-fast": ("CuNNy2/CuNNy-fast-NVL.hlsl", ()),
    "artcnn": ("VisualNovel/ArtCNN_C4F16.hlsl", ()),
    "ravu": ("RAVU/RAVU_Lite_AR_R3.hlsl", ("RAVU/prescalers.hlsli", "RAVU/ravu_lite_lut3_f16.dds")),
}
LABELS = {"reference": "Author reference", "source": "Direct stream source", "lanczos": "Lanczos at 1x",
          "cunny": "CuNNy then Bicubic", "cunny-fast": "CuNNy fast then Bicubic",
          "artcnn": "ArtCNN then Bicubic", "ravu": "RAVU then Bicubic"}


def load_pixels(file):
    with Image.open(file) as image:
        return image.convert("RGB")


def luma(image):
    return np.asarray(image, dtype=np.float32) @ LUMA


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--dataset", type=Path, required=True)
    parser.add_argument("--decoded", type=Path, required=True, help="Actual decoded frames corresponding to the dataset")
    args = parser.parse_args()
    args.work = args.work.resolve()
    if args.work.parent.parent != REPO / "work":
        parser.error("use a fresh project work-study directory")
    args.runner = args.runner.resolve(strict=True)
    dataset = args.dataset.resolve(strict=True)
    manifest = dataset / "manifest.json"
    args.work.mkdir(parents=True)
    staged = {}
    for name, (shader, companions) in SHADERS.items():
        staged[name] = stage_effect(args.work / "shaders" / name, EFFECTS / shader, EFFECTS,
                                    tuple(EFFECTS / companion for companion in companions))
    report = {"source_manifest_sha256": sha256(manifest), "runner_sha256": sha256(args.runner), "shaders": staged,
              "known_limit": "Two shader stages are separated by an RGB8 PNG. The live D3D11 intermediate can retain more precision.",
              "rows": [], "summary": []}
    sheets = {}
    for scene in json.loads(manifest.read_text(encoding="utf-8"))["scenes"]:
        name = scene["name"]
        filename = name + ".png"
        native = scene["width"], scene["height"]
        original = load_pixels(dataset / "reference" / filename)
        reference = original.resize(native, Image.Resampling.LANCZOS)
        with Image.open(dataset / "glyph-mask" / filename) as file:
            mask = file.convert("L").resize(native, Image.Resampling.BOX)
        panel_y = round(scene["panel_y_reference_px"] * native[1] / original.height)
        probes = reference_probes(luma(reference), panel_y, mask)
        for category, folder in (("clean", dataset / "source"), ("decoded-h264", args.decoded.resolve(strict=True))):
            source = folder / filename
            original_source = load_pixels(source)
            if original_source.size != native:
                raise ValueError(f"Source geometry changed for {name}")
            paths = args.work / category / name
            paths.mkdir(parents=True)
            sheet = {"reference": reference.crop(probes.text_crop)}
            for method in ("source", "lanczos", "cunny", "cunny-fast", "artcnn", "ravu"):
                print(category, name, method, flush=True)
                output = paths / f"{method}.png"
                timings = []
                if method == "source":
                    output = source
                elif method == "lanczos":
                    timings.append(render(args.runner, args.work / "shaders" / method, source, output, native, "native"))
                else:
                    intermediate = paths / f"{method}-2x.png"
                    timings.append(render(args.runner, args.work / "shaders" / method, source, intermediate, original.size, "native"))
                    timings.append(render(args.runner, args.work / "shaders/bicubic", intermediate, output, native, "native"))
                image = load_pixels(output)
                if image.size != native:
                    raise ValueError(f"Model {method} changed the equal-size viewport")
                output_pixels, source_pixels = np.asarray(image, dtype=np.int16), np.asarray(original_source, dtype=np.int16)
                alteration = np.abs(output_pixels - source_pixels)
                sheet[method] = image.crop(probes.text_crop)
                report["rows"].append({"input": category, "scene": name, "font_variant": scene["font_variant"], "model": method,
                                       "raster": native, "source_sha256": sha256(source), "output_sha256": sha256(output),
                                       "source_pixel_change_fraction": float(np.mean(np.any(alteration, axis=-1))),
                                       "source_channel_mae": float(np.mean(alteration)), "gpu": timings,
                                       "metrics": measure(luma(image), probes)})
            sheets.setdefault(category, []).append((name, sheet))
    report["summary"] = summarize(report["rows"])
    for category, rows in sheets.items():
        save_contact_sheet(args.work / f"{category}.png", "Equal-size desktop processing", rows, LABELS)
    (args.work / "equal-size.json").write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
