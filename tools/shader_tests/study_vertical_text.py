"""Measure vertical Japanese, ruby and scattered HUD labels on original graphical scenes."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

from check_auto_dialogue import ROOT, pixels

sys.path.insert(0, str(ROOT / "tools/visual_bench"))
from fixtures import draw_character, draw_environment, draw_sky, font_pair

WIDTH, HEIGHT = 639, 407
INK = {"body": "#faf2da", "ruby": "#f6db9e", "hud": "#24333b"}


def background(scale, panels, translucent=False):
    size = (WIDTH * scale, HEIGHT * scale)
    picture = draw_sky(*size, 0.08)
    draw_environment(picture, 0.08, scale)
    draw_character(picture, scale)
    draw = ImageDraw.Draw(picture)

    def rect(box, color):
        draw.rectangle(tuple(value * scale for value in box), fill=color)

    if panels and not translucent:
        rect((21, 18, 180, 385), "#343448")
        rect((458, 26, 608, 379), "#343448")
        rect((208, 59, 410, 93), "#e5dfc8")
        rect((247, 279, 354, 336), "#e5dfc8")
    # Non-text high-frequency features deliberately sharing the range of the ink.
    for x in range(195, 442, 13):
        draw.line([(x * scale, 178 * scale), ((x - 31) * scale, 238 * scale)],
                  fill="#d5d4bd", width=2 * scale)
    for y in range(192, 255, 13):
        draw.line([(180 * scale, y * scale), (434 * scale, (y - 8) * scale)],
                  fill="#303a4c", width=scale)
    if panels and translucent:
        # A full-page VN overlay darkens the underlying illustration while its
        # folds, facial features and horizon still cross the reading area.
        opacity = Image.new("L", (1, size[1]))
        opacity.putdata([round(140 + 46 * y / max(1, size[1] - 1)) for y in range(size[1])])
        return Image.composite(Image.new("RGB", size, "#1d2538"), picture, opacity.resize(size))
    return picture


def text_masks(scale, style, japanese):
    size = WIDTH * scale, HEIGHT * scale
    masks = {key: Image.new("L", size) for key in INK}
    if style == "art":
        return masks
    faces = {key: ImageFont.truetype(str(japanese), size=n * scale)
             for key, n in (("body", 20), ("ruby", 10), ("hud", 14))}
    pens = {key: ImageDraw.Draw(mask) for key, mask in masks.items()}
    for x, y, line in ((60, 37, "灯台の明かりが海面に映る"), (144, 85, "坂を下りて港に着いた"),
                       (502, 62, "小舟の横に白い鳥が立つ"), (574, 111, "海風が帆を揺らす")):
        for i, glyph in enumerate(line):
            pens["body"].text((x * scale, (y + 24 * i) * scale), glyph, anchor="mt", font=faces["body"], fill=255)
    for x, y, line in ((76, 37, "とうだい"), (161, 181, "みなと"), (518, 62, "こぶね"), (590, 111, "うみかぜ")):
        for i, glyph in enumerate(line):
            pens["ruby"].text((x * scale, (y + 11 * i) * scale), glyph, anchor="mt", font=faces["ruby"], fill=255)
    for x, y, line in ((218, 68, "北港  水深  18 m"), (257, 289, "風向  北東"), (257, 310, "03 / 12")):
        pens["hud"].text((x * scale, y * scale), line, anchor="lt", font=faces["hud"], fill=255)
    if style == "bitmap":
        return {key: mask.point(lambda v: 255 if v >= 100 else 0) for key, mask in masks.items()}
    return masks


def composite(base, masks, ink=INK):
    result = base.copy()
    for label, mask in masks.items():
        result.paste(ink[label], (0, 0), mask)
    return result


def pixel_coverage(mask, size):
    """Integrate the original unit-square bitmap pixels over destination pixels."""
    values = np.asarray(mask, dtype=np.float64)
    for axis, length in ((1, size[0]), (0, size[1])):
        source = np.moveaxis(values, axis, 0)
        edges = np.linspace(0, source.shape[0], length + 1)
        index = edges.astype(np.intp)
        prefix = np.concatenate((np.zeros_like(source[:1]), np.cumsum(source, axis=0)))
        weights = (edges - index)[:, None]
        integral = prefix[index] + source[np.minimum(index, source.shape[0] - 1)] * weights
        values = np.moveaxis(np.diff(integral, axis=0) / (source.shape[0] / length), 0, axis)
    return Image.fromarray(np.clip(np.rint(values), 0, 255).astype(np.uint8))


def line_art():
    image = Image.new("RGB", (WIDTH, HEIGHT), "#e6e1cf")
    pen = ImageDraw.Draw(image)
    # Stairs, portholes, a chart grid and a cable-stayed footbridge supply
    # high-contrast repetitive features without using letters or game assets.
    dark, light = "#283342", "#f4efdc"
    for cx, cy in ((91, 82), (221, 82), (91, 207), (221, 207)):
        pen.ellipse((cx-40, cy-40, cx+40, cy+40), outline=dark, width=3)
        pen.ellipse((cx-33, cy-33, cx+33, cy+33), fill=dark)
        pen.arc((cx-25, cy-25, cx+25, cy+25), 210, 323, fill=light, width=3)
    for i in range(19):
        left, top = 324+i*10, 216-i*6
        pen.line(((left,top),(left+10,top),(left+10,top-6)), fill=dark, width=2)
    for x in range(300,611,17):
        pen.line(((x,29),(x-23,106)), fill=dark, width=2)
    for y in range(32,105,15):
        pen.line(((285,y),(607,y+5)), fill=dark)
    pen.line(((19,369),(618,351)), fill=dark, width=5)
    for tower in (159,456):
        pen.line(((tower,257),(tower,374)), fill=dark, width=5)
        for offset in (24,46,69,91,113):
            for side in (-1,1):
                pen.line(((tower,258),(tower+side*offset,364)), fill=dark, width=2)
    return image


def scores(basic, adaptive, reference, masks):
    observed = np.any(basic != adaptive, axis=2)
    delta = np.abs(basic - adaptive).max(axis=2)
    changed = {"pixels": int(observed.sum())}
    covered = np.zeros(observed.shape, dtype=bool)
    for key, mask in masks.items():
        glyph = np.asarray(mask.filter(ImageFilter.MaxFilter(3))) > 12
        if not glyph.any():
            continue
        covered |= np.asarray(mask.filter(ImageFilter.MaxFilter(9))) > 0
        changed[key] = {"pixels": int(glyph.sum()), "changed": int(observed[glyph].sum()),
                        "ordinary_mae": float(np.abs(basic - reference)[glyph].mean()),
                        "adaptive_mae": float(np.abs(adaptive - reference)[glyph].mean())}
    outside = ~covered
    changed["art_changed_at_least_8"] = int(np.count_nonzero((delta >= 8) & outside))
    changed["art_pixels"] = int(np.count_nonzero(outside))
    changed["art_delta_mae"] = float(np.abs(adaptive - basic)[outside].mean())
    return changed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lab", type=Path, required=True)
    parser.add_argument("--effects", type=Path, required=True)
    parser.add_argument("--preset", choices=("cunny", "anime4k-small", "anime4k-denoise", "artcnn", "fsrcnnx-lineart"), default="cunny")
    parser.add_argument("--translucent", action="store_true", help="Place vertical text and ruby over a translucent full-page layer")
    args = parser.parse_args()
    root = Path(tempfile.mkdtemp(prefix="vertical-ink-", dir=ROOT / "work"))
    print(root, flush=True)
    (root / ".vn-effect-lab").touch()
    effects = args.effects.resolve(strict=True)
    shutil.copytree(effects, root / "effects")
    lab = args.lab.resolve(strict=True)
    _, japanese = font_pair(None, None)
    ink = {**INK, "hud": "#d7e6ee"} if args.translucent else INK
    report = {"preset": args.preset, "translucent_page": args.translucent,
              "font": japanese.name, "font_sha256": hashlib.sha256(japanese.read_bytes()).hexdigest(),
              "runner_sha256": hashlib.sha256(lab.read_bytes()).hexdigest(), "scores": {}}
    for style in ("bitmap", "antialiased", "art", "line-art"):
        # The bitmap's intended enlarged strokes have the same discrete shape.
        # The antialiased reference is rasterized at double resolution.
        render_scale = 1 if style == "bitmap" else 2
        masks = text_masks(render_scale, "art" if style == "line-art" else style, japanese)
        source_size, target_size = (WIDTH, HEIGHT), (WIDTH * 2, HEIGHT * 2)
        native_masks = {k: v.resize(source_size, Image.Resampling.BOX) for k, v in masks.items()}
        target_masks = {k: v.resize(target_size, Image.Resampling.NEAREST) for k, v in masks.items()}
        art = (line_art().resize(target_size, Image.Resampling.NEAREST) if style == "line-art" else
               background(2, style != "art", translucent=args.translucent))
        source = composite(art.resize(source_size, Image.Resampling.BOX), native_masks, ink)
        source_path = root / f"{style}-source.png"
        source.save(source_path)
        fractional_size = (1013, 645)
        fractional_masks = {k: pixel_coverage(v, fractional_size) if style == "bitmap" else
                            v.resize(fractional_size, Image.Resampling.LANCZOS) for k, v in masks.items()}
        fractional_ref = composite(art.resize(fractional_size, Image.Resampling.LANCZOS), fractional_masks, ink)
        for zoom, reference, labels in (("1x", source, native_masks), ("2x", composite(art, target_masks, ink), target_masks),
                                        ("fractional", fractional_ref, fractional_masks)):
            out_name = f"{style}-{zoom}"
            reference.save(root / f"{out_name}-reference.png")
            frames = []
            for mode in ("ordinary", "adaptive"):
                target = root / f"{out_name}-{mode}.png"
                cmd = [str(lab), str(root), args.preset, str(source_path), str(target),
                       str(reference.width), str(reference.height), "0", "native"]
                if mode == "adaptive":
                    cmd.append("--auto-dialogue")
                result = subprocess.run(cmd, capture_output=True, text=True, timeout=15)
                if result.returncode:
                    raise RuntimeError(f"{out_name} {mode}: {result.stdout[-350:]} {result.stderr[-350:]}")
                with Image.open(target) as image:
                    frames.append(pixels(image))
            report["scores"][out_name] = scores(*frames, pixels(reference), labels)
    scores_by_case = report["scores"]
    required = []
    for zoom in ("2x", "fractional"):
        for category in ("body", "ruby", "hud"):
            sample = scores_by_case["bitmap-" + zoom][category]
            required.append(sample["adaptive_mae"] < sample["ordinary_mae"] * 0.8)
        required.extend(scores_by_case[style + "-" + zoom]["pixels"] == 0 for style in ("art", "antialiased"))
    for zoom in ("1x", "2x", "fractional"):
        drawing = scores_by_case["line-art-" + zoom]
        # The authored image has no glyphs. Its cables and crosses must survive exactly.
        required.append(drawing["pixels"] == 0)
    report["status"] = "pass" if all(required) else "failed"
    (root / "scores.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"status": report["status"], "scores": scores_by_case}))
    return int(not all(required))


if __name__ == "__main__":
    raise SystemExit(main())
