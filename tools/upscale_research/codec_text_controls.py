"""Compare ordinary interpolation with actual 2x shader renders on the same glyph fixtures."""

import argparse
import json
from pathlib import Path

import numpy as np
from PIL import Image

from artwork_metrics import gradient
from artwork_suite import save_contact_sheet
from codec_text_study import LUMA, read_rgb, score, target
from effectlab import sha256


CONTROLS = {"nearest": Image.Resampling.NEAREST, "bilinear": Image.Resampling.BILINEAR,
            "bicubic": Image.Resampling.BICUBIC}
LOCAL_EFFECTS = {"stock-cunny": "stock-cunny.png", "stock-mean": "stock-mean-cunny.png",
                 "stock-median": "stock-median-cunny.png", "guided-luma": "guided-luma-cunny.png",
                 "guided-color": "guided-color-cunny.png"}


def direction_statistics(actual, reference, mask):
    rx, ry = gradient(reference @ LUMA)
    ax, ay = gradient(actual @ LUMA)
    energy = rx * rx + ry * ry
    selected = (np.asarray(mask) > 0) & (energy >= 36)
    projection = (ax[selected] * rx[selected] + ay[selected] * ry[selected]) / energy[selected]
    return {
        "strong_reference_edge_count": int(len(projection)),
        "gradient_median": float(np.median(projection)),
        "gradient_p90": float(np.percentile(projection, 90)),
        "gradient_over_110_fraction": float(np.mean(projection >= 1.10)),
        "gradient_wrong_direction_fraction": float(np.mean(projection < 0)),
    }


def evaluate(dataset, codec, gpu_renders, work, scenes, conditions):
    gallery = {condition: [] for condition in conditions}
    results = []
    for scene in scenes:
        name = scene["name"]
        reference, bare, mask, reference_image = target(dataset, scene, 2)
        left, top, right, bottom = mask.getbbox()
        area = (max(left - 6, 0), max(top - 6, 0), min(right + 6, reference.shape[1]),
                min(bottom + 6, reference.shape[0]))
        for condition in conditions:
            inputs = dataset / "source" if condition == "clean" else codec / condition
            src = inputs / f"{name}.png"
            images = {"reference": reference_image}
            with Image.open(src) as source:
                rgb = source.convert("RGB")
            for method, resampling in CONTROLS.items():
                images[method] = rgb.resize(reference_image.size, resampling)
            for method, filename in LOCAL_EFFECTS.items():
                rendered = gpu_renders / "renders" / condition / name / filename
                images[method] = Image.fromarray(read_rgb(rendered).astype(np.uint8))
            for method, image in images.items():
                if method == "reference":
                    continue
                data = np.asarray(image, dtype=np.float32)
                results.append({"method": method, "scene": name, "condition": condition, "bitmap": scene["bitmap"],
                                "metrics": score(data, reference, bare, mask),
                                "edge_direction": direction_statistics(data, reference, mask)})
            gallery[condition].append((name, {method: images[method].crop(area)
                                              for method in ("reference", *CONTROLS, "stock-cunny", "guided-color")
                                              if method in images}))
    labels = {"reference": "2x reference", "nearest": "Nearest", "bilinear": "Bilinear",
              "bicubic": "Pillow bicubic", "stock-cunny": "CuNNy", "guided-color": "Guided ROI + CuNNy"}
    for condition, rows in gallery.items():
        save_contact_sheet(work / f"codec-text-controls-{condition}.png", f"CJK resampling controls | {condition}", rows, labels)
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dataset", required=True, type=Path)
    parser.add_argument("--codec", required=True, type=Path)
    parser.add_argument("--gpu", required=True, type=Path)
    parser.add_argument("--work", required=True, type=Path)
    parser.add_argument("--conditions", default=("clean", "crf34_420"), nargs="+")
    args = parser.parse_args()
    manifest = args.dataset / "manifest.json"
    matrix = args.gpu / "codec-text.json"
    args.work.mkdir(parents=True)
    scenes = json.loads(manifest.read_text(encoding="utf-8"))["scenes"]
    report = {"schema": 1, "dataset_sha256": sha256(manifest), "native_sha256": sha256(matrix),
              "cases": evaluate(args.dataset, args.codec, args.gpu, args.work, scenes, args.conditions)}
    out = args.work / "codec-text-controls.json"
    out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(out)


if __name__ == "__main__":
    main()
