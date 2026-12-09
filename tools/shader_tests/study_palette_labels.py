"""Measure colored bitmap commands and non-text patterns with comparable luminance."""
import argparse
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

from study_vertical_text import ROOT, font_pair, pixel_coverage


PAIRS = [
    ((25, 116, 125), (237, 60, 28)),
    ((138, 85, 32), (58, 98, 249)),
    ((124, 152, 58), (222, 102, 193)),
    ((197, 96, 180), (34, 151, 78)),
]
SIZE = (591, 393)
OPPONENTS = ["前衛 移動 待機", "照準 距離 索敵", "退却 行動 防御", "支援 射撃 終了"]


def scene(font, style):
    canvas = Image.new("RGB", SIZE)
    labels = []
    for i, (paper, ink) in enumerate(PAIRS):
        x, y = (i % 2) * 300, (i // 2) * 200
        draw = ImageDraw.Draw(canvas)
        draw.rectangle((x, y, x + 299, y + 199), fill=paper)
        scale = 4 if style == "antialiased" else 1
        mask = Image.new("L", (SIZE[0] * scale, SIZE[1] * scale))
        if style != "graphics":
            brush = ImageDraw.Draw(mask)
            brush.text(((x + 18) * scale, (y + 24) * scale), OPPONENTS[i], font=font[22 * scale], anchor="lt", fill=255)
            brush.text(((x + 23) * scale, (y + 64) * scale), "目標 03 / 装備 12", font=font[15 * scale], anchor="lt", fill=255)
            for j, glyph in enumerate("艦隊指令"):
                brush.text(((x + 249) * scale, (y + 31 + 25 * j) * scale), glyph, font=font[20 * scale], anchor="mt", fill=255)
            if style == "bitmap":
                mask = mask.point(lambda value: 255 if value >= 128 else 0)
            else:
                # Some Japanese fonts use monochrome bitmap strikes at small
                # sizes. Rasterize outlines and check the fractional coverage.
                mask = mask.resize(SIZE, Image.Resampling.BOX)
                if sum(mask.histogram()[1:255]) < 100:
                    raise RuntimeError("The antialiased control has too few intermediate coverage samples")
            canvas.paste(ink, (0, 0), mask)
        else:
            # These interface elements contain junctions like the strokes of
            # a letter. Reproduce repeating controls at two grid alignments.
            for j in range(5):
                cx, cy = x + 21 + j * 34, y + 26 + (j % 2) * 3
                draw.rectangle((cx - 10, cy - 10, cx + 10, cy + 10), outline=ink)
                draw.line((cx - 6, cy, cx + 6, cy), fill=ink)
                draw.line((cx, cy - 8, cx, cy + 8), fill=ink)
                bx, by = cx + 3, cy + 47
                draw.line((bx - 4, by + 7, bx + 7, by - 7), fill=ink, width=2)
                draw.line((bx - 6, by - 1, bx, by + 5), fill=ink, width=2)
                draw.rectangle((bx - 7, by + 6, bx - 5, by + 8), fill=ink)
            for j in range(4):
                cx, cy = x + 197 + (j % 2) * 36, y + 29 + (j // 2) * 35
                draw.arc((cx - 11,cy - 11,cx + 11,cy + 11), 20, 335, fill=ink, width=2)
                draw.line((cx, cy - 14, cx, cy - 7), fill=ink, width=2)
                draw.line((cx + 5, cy + 3, cx + 12, cy + 7), fill=ink)
        # Keep two-color artwork next to the lettering. Line grids, strands,
        # markers, checkerboards and a continuous ramp all share its palette.
        for n in range(10):
            draw.line((x + 19 + 12*n, y + 109, x + 8 + 12*n, y + 179), fill=ink, width=2)
        for n in range(5):
            draw.line((x + 9, y + 118 + n*13, x + 141, y + 112 + n*13), fill=ink)
        for r in (6, 13, 21):
            draw.ellipse((x + 183 - r, y + 136 - r, x + 183 + r, y + 136 + r), outline=ink, width=2)
        for n in range(50):
            shade = tuple(round(a + n / 49 * (b - a)) for a, b in zip(paper, ink))
            draw.line((x + 218 + n, y + 157, x + 218 + n, y + 175), fill=shade)
        for row in range(3):
            for col in range(13):
                if (row + col) % 2 == 0:
                    draw.rectangle((x + 154 + 4*col, y + 164 + 4*row, x + 157 + 4*col, y + 167 + 4*row), fill=ink)
        labels.append(mask)
    return canvas, labels


def render(lab, work, source, target, size, adaptive, adapter):
    args = [str(lab), "--adapter", adapter, str(work), "cunny", str(source), str(target),
            str(size[0]), str(size[1]), "0", "native"]
    if adaptive:
        args.append("--auto-dialogue")
    result = subprocess.run(args, capture_output=True, text=True, timeout=15, check=True)
    return json.loads(result.stdout)


def evaluate(work, lab, fonts, adapter):
    report = {}
    for style in ("bitmap", "antialiased", "graphics"):
        source, labels = scene(fonts, style)
        path = work / (style + ".png")
        source.save(path)
        for name, size in (("native", SIZE), ("fractional", (928, 617))):
            reference = np.stack([np.asarray(pixel_coverage(channel, size), dtype=np.int16)
                                  for channel in source.split()], axis=-1)
            frames = []
            for adaptive in (False, True):
                out = work / f"{style}-{name}-{'protected' if adaptive else 'ordinary'}.png"
                identity = render(lab, work, path, out, size, adaptive, adapter)
                with Image.open(out) as im:
                    frames.append(np.asarray(im.convert("RGB"), dtype=np.int16))
            ordinary, enhanced = frames
            changes = np.max(np.abs(ordinary - enhanced), axis=-1)
            outside = np.ones((size[1], size[0]), dtype=bool)
            measurements = []
            for label in labels:
                mask = pixel_coverage(label, size)
                inside = np.asarray(mask.filter(ImageFilter.MaxFilter(3))) > 16
                outside &= np.asarray(mask.filter(ImageFilter.MaxFilter(9))) == 0
                if inside.any():
                    measurements.append(dict(pixels=int(inside.sum()), changed=int((changes[inside] > 0).sum()),
                                        ordinary_mae=float(np.abs(ordinary[inside] - reference[inside]).mean()),
                                        protected_mae=float(np.abs(enhanced[inside] - reference[inside]).mean())))
            report[f"{style}-{name}"] = dict(ink=measurements, outside_pixels=int(outside.sum()),
                outside_any_change=int((changes[outside] > 0).sum()), outside_changed=int((changes[outside] >= 8).sum()),
                outside_mae=float(np.abs(ordinary[outside] - enhanced[outside]).mean()),
                adapter=[identity["adapter_vendor"], identity["adapter_device"]])
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lab", type=lambda path: Path(path).resolve(strict=True), required=True)
    parser.add_argument("--effects", type=lambda path: Path(path).resolve(strict=True), required=True)
    parser.add_argument("--adapter", choices=("auto", "intel", "nvidia", "amd", "warp"), default="auto")
    args = parser.parse_args()
    root = Path(tempfile.mkdtemp(prefix="colored-commands-", dir=ROOT / "work"))
    print(root, flush=True)
    (root / ".vn-effect-lab").touch()
    shutil.copytree(args.effects, root / "effects")
    _, japanese = font_pair(None, None)
    fonts = {size: ImageFont.truetype(str(japanese), size=size) for size in (15, 20, 22, 60, 80, 88)}
    report = evaluate(root, args.lab, fonts, args.adapter)
    (root / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
