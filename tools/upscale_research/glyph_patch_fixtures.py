"""Run a clean mixed-page validation of the crop inspector against deliberate ambiguities."""

import argparse
from io import BytesIO
import json
from pathlib import Path
import sys

from PIL import Image, ImageDraw, ImageFont

from codec_text_palette import authored_profiles
from glyph_patch_report import analyze, contact, load_patch, point_grid_differences
from effectlab import sha256


def glyph_strip(page, text, font, xy, size, foreground, style, outline=None):
    if style == "bitmap":
        mask = Image.new("1", page.size)
        draw = ImageDraw.Draw(mask)
        draw.fontmode = "1"
        draw.text(xy, text, font=ImageFont.truetype(font, size), fill=1, anchor="lt")
        page.paste(foreground, (0, 0, *page.size), mask)
    else:
        scale = 4
        patch_size = tuple(d * scale for d in page.size)
        kwargs = {"text": text, "font": ImageFont.truetype(font, size * scale), "fill": 255,
                  "anchor": "lt", "xy": (xy[0] * scale + 1, xy[1] * scale + 2)}
        if outline:
            stroke = Image.new("L", patch_size)
            ImageDraw.Draw(stroke).text(**kwargs, stroke_width=4, stroke_fill=255)
            page.paste(outline, (0, 0, *page.size), stroke.resize(page.size, Image.Resampling.BOX))
        mask = Image.new("L", patch_size)
        ImageDraw.Draw(mask).text(**kwargs)
        page.paste(foreground, (0, 0, *page.size), mask.resize(page.size, Image.Resampling.BOX))


def sprite(page):
    character = Image.new("RGB", (23, 25), (33, 37, 60))
    d = ImageDraw.Draw(character)
    d.polygon([(7, 4), (9, 1), (14, 1), (17, 5), (16, 11), (13, 13), (9, 11)], fill="#cc7668")
    d.rectangle((7, 3, 10, 8), fill="#543951")
    d.rectangle((14, 7, 16, 8), fill="#492943")
    d.polygon([(9, 11), (16, 12), (19, 20), (5, 20), (5, 15)], fill="#6f9ea1")
    d.rectangle((8, 17, 17, 20), fill="#bdba7b")
    d.rectangle((7, 21, 10, 24), fill="#915d66")
    d.rectangle((13, 21, 17, 24), fill="#915d66")
    page.paste(character.resize((69, 75), Image.Resampling.NEAREST), (95, 208))


def page_fixture(work, fonts):
    small = Image.new("RGB", (768, 360), "#2c3448")
    d = ImageDraw.Draw(small)
    d.rectangle((18, 26, 740, 122), fill="#27283a")
    d.rectangle((18, 129, 740, 201), fill="#f0dec0")
    d.rectangle((18, 207, 740, 344), fill="#21253c")
    for x in range(180, 380, 11):
        for y in range(215, 290, 8):
            ink = ((68, 72, 98), (20, 52, 68), (63, 43, 76))[(x * y) % 3]
            d.polygon([(x, y), (x + 14, y - 2), (x + 12, y + 15), (x - 3, y + 11)], fill=ink)
    for idx, x in enumerate(range(412, 681, 20)):
        # Same color, independently spaced signal shapes can imitate the sampled palette of bitmap text.
        d.rectangle((x, 269, x + 7, 281), outline="#e4ddac")
        d.line((x + 2, 271 + idx % 4, x + 5, 271 + idx % 4), fill="#e4ddac")
        d.line((x + 3, 274, x + 3, 279), fill="#e4ddac")
        d.line((x, 303, x + 2 + idx % 8, 294 + idx % 4, x + 8 + idx % 3, 305), fill="#e4ddac")
        d.line((x + 3, 302, x + 4 + idx % 4, 302), fill="#e4ddac")
    sprite(small)
    jp, cn = fonts[1], fonts[0]
    glyph_strip(small, "「灯りの色が変わった。」", jp, (49, 64), 13, (242, 233, 219), "bitmap")
    glyph_strip(small, "「灯りの色が変わった。」", jp, (417, 64), 13, (242, 233, 219), "aa")
    glyph_strip(small, "门边的灯忽然变暗了。", cn, (51, 158), 10, (47, 25, 71), "aa")
    glyph_strip(small, "门边的灯忽然变暗了。", cn, (419, 158), 10, (47, 25, 71), "bitmap")
    glyph_strip(small, "「人影が近づいてくる。」", jp, (189, 243), 12, (244, 220, 185), "aa")
    glyph_strip(small, "倒影的颜色有些不同。", cn, (410, 227), 13, (230, 162, 49), "aa", outline=(69, 130, 133))
    glyph_strip(small, "「見えるか？」", jp, (423, 313), 11, (68, 74, 105), "aa")
    small.save(work / "clean-page.png")
    for factor in (2, 3):
        small.resize((small.width * factor, small.height * factor), Image.Resampling.NEAREST).save(work / f"point-{factor}x.png")
    small.resize((small.width * 3 // 2, small.height * 3 // 2), Image.Resampling.BICUBIC).save(work / "fitted-1.5x.png")
    encoded = BytesIO()
    small.save(encoded, format="JPEG", quality=68, subsampling=2)
    encoded.seek(0)
    with Image.open(encoded) as frame:
        frame.save(work / "jpeg-rgb.png")


def fixtures():
    left = (44, 59, 224, 82)
    right = (412, 59, 602, 82)
    return (
        ("bitmap-light", "clean-page.png", left, "binary-like", []),
        ("smooth-light", "clean-page.png", right, "smoothed-like", []),
        ("smooth-dark", "clean-page.png", (45, 152, 177, 175), "smoothed-like", []),
        ("bitmap-dark", "clean-page.png", (414, 152, 552, 175), "binary-like", []),
        ("mixed-same-panel", "clean-page.png", (44, 59, 603, 82), "abstain", []),
        ("sprite-and-textured-ink", "clean-page.png", (75, 232, 362, 269), "abstain", []),
        ("sprite-only", "clean-page.png", (89, 208, 170, 287), "abstain", [3]),
        ("outline-colored", "clean-page.png", (405, 221, 580, 247), "abstain", []),
        ("weak-ink", "clean-page.png", (410, 308, 535, 331), "abstain", []),
        ("empty-panel", "clean-page.png", (400, 91, 604, 113), "abstain", []),
        ("non-text-ornaments", "clean-page.png", (407, 262, 684, 287), "abstain", []),
        ("diverse-symbol-ornaments", "clean-page.png", (407, 289, 713, 310), "abstain", []),
        ("bitmap-doubled-offset", "point-2x.png", tuple(v * 2 + 1 for v in left), "binary-like", [2]),
        ("bitmap-tripled-offset", "point-3x.png", tuple(v * 3 + 2 for v in left), "binary-like", [3]),
        ("aa-point-sampled", "point-2x.png", tuple(v * 2 for v in right), "smoothed-like", [2]),
        ("bitmap-bicubic-fit", "fitted-1.5x.png", tuple(v * 3 // 2 for v in left), "not-binary", []),
        ("bitmap-jpeg-adversary", "jpeg-rgb.png", left, "abstain", []),
    )


def holdout_cases(dataset):
    manifest = json.loads((dataset / "manifest.json").read_text(encoding="utf-8"))
    profiles = authored_profiles(manifest["scenes"])
    reports = []
    for scene in manifest["scenes"]:
        name = scene["name"]
        image = dataset / "source" / f"{name}.png"
        for index, ((left, top, right, bottom), _) in enumerate(profiles[name]):
            rectangle = (max(0, left - 2), top - 2, min(right + 2, scene["width"]), bottom + 2)
            with Image.open(image) as frame:
                patch = frame.crop(rectangle)
                inspected = analyze(patch)
            expected = "binary-like" if scene["bitmap"] else "smoothed-like"
            reports.append({"scene": name, "line": index, "expected": expected,
                            "source_sha256": sha256(image), "sample_rect": rectangle,
                            "matched": inspected["classification"] == expected, **inspected})
    return reports


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", required=True, type=Path)
    parser.add_argument("--neural", type=Path, help="Optional actual 2x run of clean-page.png for the comparative crops")
    parser.add_argument("--reuse-fixture", action="store_true", help="Reuse the already generated fixture PNGs in this work")
    parser.add_argument("--holdout", type=Path, help="Optional clean dataset generated by codec_text_study.py")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    if not args.reuse_fixture:
        sys.path.insert(0, str(root / "tools/visual_bench"))
        from fixtures import font_pair

        args.work.mkdir(parents=True)
        page_fixture(args.work, font_pair(None, None))
    reports = []
    for name, filename, rect, expected, factors in fixtures():
        source = args.work / filename
        neural = args.neural if filename == "clean-page.png" else None
        patches = load_patch(source, rect, neural)
        analysis = analyze(patches["Raw 1x pixel grid"])
        actual = analysis["classification"]
        factor_result = [grid["factor"] for grid in analysis.get("exact_observed_grids", ())]
        matched = (expected == actual or (expected == "not-binary" and actual != "binary-like")) and factors == factor_result
        evidence = name + ("-native-comparison" if neural else "") + ".png"
        contact(patches, analysis).save(args.work / evidence)
        reports.append({"case": name, "expected": expected, "expected_exact_grids": factors, "matched": matched,
                        "source_sha256": sha256(source), "sample_rect": rect, "comparison": evidence,
                        "distance_from_2x_point_grid": point_grid_differences(patches), **analysis})
    json_name = "glyph-validation-native.json" if args.neural else "glyph-validation.json"
    report = args.work / json_name
    report.write_text(json.dumps({"schema": 1, "supplied_neural_sha256": sha256(args.neural) if args.neural else None,
                                  "cases": reports, "holdout_cases": holdout_cases(args.holdout) if args.holdout else []},
                                 indent=2) + "\n", encoding="utf-8")
    print(report)


if __name__ == "__main__":
    main()
