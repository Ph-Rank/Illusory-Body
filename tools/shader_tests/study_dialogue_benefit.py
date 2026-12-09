"""Measure original glyphs and illustration regions before and after H.264 encoding."""
import argparse
from collections import defaultdict
import hashlib
import json
from pathlib import Path
import shutil
import statistics
import subprocess
import sys
import tempfile

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

from check_auto_dialogue import ROOT, pixels


METHODS = ("point", "ordinary", "adaptive")
SCORES = ("glyph_mae", "stroke_dice", "illustration_mae")


def measure(image, reference, mask, art_bottom):
    observed, expected = pixels(image), pixels(reference)
    region = np.asarray(mask.filter(ImageFilter.MaxFilter(3))) > 8
    core = np.asarray(mask) > 180
    ring = (np.asarray(mask.filter(ImageFilter.MaxFilter(9))) > 8) & ~region
    weights = [0.2126, 0.7152, 0.0722]
    expected_y, observed_y = expected @ weights, observed @ weights
    ink = np.median(expected_y[core])
    background = np.median(expected_y[ring])
    threshold = (ink + background) / 2
    classify = np.greater if ink > background else np.less
    # Score the strokes and their immediate surroundings with the same threshold.
    area = region | ring
    truth = classify(expected_y, threshold) & area
    detected = classify(observed_y, threshold) & area
    dice = 2 * np.count_nonzero(truth & detected) / (truth.sum() + detected.sum())
    differences = np.abs(observed - expected)
    return {
        "glyph_mae": float(differences[region].mean()),
        "stroke_dice": float(dice),
        "illustration_mae": float(differences[:art_bottom].mean()),
    }


def render(lab, workspace, method, source, output, size, samples):
    if method == "point":
        with Image.open(source) as image:
            image.resize(size, Image.Resampling.NEAREST).save(output)
        return None
    command = [str(lab), str(workspace), "cunny", str(source), str(output),
               *map(str, size), str(samples), "native"]
    if method == "adaptive":
        command.append("--auto-dialogue")
    result = subprocess.run(command, capture_output=True, text=True, timeout=80)
    if result.returncode:
        raise RuntimeError(f"{source.name}/{method}: {result.stderr or result.stdout}")
    return json.loads(result.stdout)


def compare_sheet(output, dataset, pictures, scenes):
    columns = [("reference", "原始参考"), ("point", "整幅最近邻"),
               ("ordinary", "普通 CuNNy"), ("adaptive", "本版实际输出")]
    bitmap = next(scene for scene in scenes if scene["font_variant"] == "bitmap")
    aa = next(scene for scene in scenes if scene["font_variant"] == "aa")
    rows = [
        (bitmap, 0, "source", "点阵字 · 本机"),
        (bitmap, 0, "crf34", "点阵字 · H.264 压缩后"),
        (aa, 1, "source", "抗锯齿字 · 本机"),
    ]
    heading = ImageFont.truetype("msyh.ttc", 23)
    label = ImageFont.truetype("msyh.ttc", 17)
    width, height, gutter = 280, 100, 14
    margin, first, step = 20, 81, 149
    sheet = Image.new("RGB", (2 * margin + 4 * width + 3 * gutter, first + len(rows) * step), "#f5f5f5")
    draw = ImageDraw.Draw(sheet)
    draw.text((margin, 10), "两倍放大后的对白笔画", font=heading, fill="#161616")
    for col, (_, title) in enumerate(columns):
        draw.text((margin + col * (width + gutter), 48), title, font=label, fill="#333333")
    for row, (scene, line, transport, title) in enumerate(rows):
        y = first + row * step
        draw.text((margin, y), title, font=label, fill="#333333")
        left, top, _, _ = scene["text"][line]["reference_glyph_bounds"]
        left -= 4
        top -= 7
        for col, (method, _) in enumerate(columns):
            directory = dataset / "reference" if method == "reference" else pictures / method / transport
            with Image.open(directory / (scene["name"] + ".png")) as image:
                crop = image.crop((left, top, left + width // 2, top + height // 2))
                patch = crop.resize((width, height), Image.Resampling.NEAREST)
            sheet.paste(patch, (margin + col * (width + gutter), y + 29))
    sheet.save(output)


def score_scenes(dataset, images, scenes, scale, group, transport, method):
    rows = []
    for scene in scenes:
        name = scene["name"] + ".png"
        with (Image.open(images / name) as observed,
              Image.open(dataset / "reference" / name) as reference,
              Image.open(dataset / "glyph-mask" / name) as mask):
            if scale == 1:
                reference = reference.resize(observed.size, Image.Resampling.BOX)
                mask = mask.resize(observed.size, Image.Resampling.BOX)
            scores = measure(observed, reference, mask.convert("L"), scene["panel_y_reference_px"] * scale // 2 - 6)
        rows.append({"group": group, "transport": transport, "scene": scene["name"],
                     "font": scene["font_variant"], "method": method, **scores})
    return rows


def averages(rows):
    fields = ("group", "transport", "font", "method")
    groups = defaultdict(list)
    for row in rows:
        groups[tuple(row[field] for field in fields)].append(row)
    return [{**dict(zip(fields, key)), **{s: statistics.mean(row[s] for row in group) for s in SCORES}}
            for key, group in groups.items()]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lab", type=Path, required=True)
    parser.add_argument("--effects", type=Path, required=True)
    parser.add_argument("--suite", type=Path, required=True)
    parser.add_argument("--pyav", type=Path, required=True)
    args = parser.parse_args()
    suite, lab = args.suite.resolve(strict=True), args.lab.resolve(strict=True)
    dataset = suite / "dataset"
    manifest = dataset / "manifest.json"
    scenes = json.loads(manifest.read_text("utf-8"))["scenes"]
    work = Path(tempfile.mkdtemp(prefix="dialogue-benefit-", dir=ROOT / "work"))
    print(work, flush=True)
    sys.path.insert(0, str(args.pyav.resolve(strict=True)))
    sys.path.insert(0, str(ROOT / "tools/visual_bench"))
    from av.video.reformatter import VideoReformatter
    from encoded_restoration import encode_group, decode_group

    (work / ".vn-effect-lab").touch()
    shutil.copytree(args.effects, work / "effects")
    evidence = {"runner_sha256": hashlib.sha256(lab.read_bytes()).hexdigest(),
                "dataset_manifest_sha256": hashlib.sha256(manifest.read_bytes()).hexdigest(),
                "rows": [], "clips": [], "gpu": []}
    groups = [("native-size", dataset / "source", 1), ("decoded-input", suite / "crf-34/decoded", 1),
              ("2x", dataset / "source", 2)]
    for group, source, scale in groups:
        folder = work / group
        for method in METHODS:
            images = folder / method / "source"
            images.mkdir(parents=True)
            for scene in scenes:
                filename = scene["name"] + ".png"
                size = (scene["width"] * scale, scene["height"] * scale)
                timing = render(lab, work, method, source / filename, images / filename,
                                size, 32 if scale == 2 else 0)
                if timing and timing["gpu_ms"]:
                    evidence["gpu"].append({"group": group, "scene": scene["name"], "method": method,
                                            "median_ms": statistics.median(timing["gpu_ms"]), **timing})
            evidence["rows"].extend(score_scenes(dataset, images, scenes, scale, group, "clean", method))
            if scale != 2:
                continue
            for crf in (23, 34):
                decoded = images.parent / f"crf{crf}"
                decoded.mkdir()
                sequences = defaultdict(list)
                for scene in scenes:
                    sequences[scene["sequence"]].append({**scene, "width": scene["width"] * scale,
                                                         "height": scene["height"] * scale})
                for sequence, members in sequences.items():
                    clip = decoded / (sequence + ".mp4")
                    reformatter = VideoReformatter()
                    encode_group(images.parent, clip, members, crf, reformatter)
                    frames = decode_group(clip, decoded, members, reformatter)
                    evidence["clips"].append({"method": method, "crf": crf, "sequence": sequence,
                                              "bytes": clip.stat().st_size, "frames": frames})
                evidence["rows"].extend(score_scenes(dataset, decoded, scenes, scale, group, f"h264-crf{crf}", method))
        if scale == 2:
            compare_sheet(work / "comparison.png", dataset, folder, scenes)
    evidence["averages"] = averages(evidence["rows"])
    (work / "metrics.json").write_text(json.dumps(evidence, indent=2) + "\n", "utf-8")


if __name__ == "__main__":
    main()
