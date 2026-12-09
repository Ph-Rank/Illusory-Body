# SPDX-License-Identifier: GPL-3.0-only
"""Score selected-frame proposals against authored VN scenes and deterministic controls."""

import argparse
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import subprocess
import sys
from time import perf_counter

import numpy as np
from PIL import Image, ImageDraw, ImageChops, ImageFont

from proposal import Box, ink_masks, suggest


@dataclass
class Specimen:
    name: str
    category: str
    source: Path
    truth: dict[str, Image.Image]
    acceptance: str = "suggest"
    panel: Box | None = None
    polarity: str = "light"


def write_fixture(target: Path, name: str, image: Image.Image) -> Path:
    out = target / f"{name}.png"
    image.save(out)
    return out


def file_sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def get_box(mask: Image.Image) -> Box:
    bounds = mask.getbbox()
    if bounds is None:
        raise ValueError("An authored positive label mask is empty")
    return Box(*bounds)


def load_manifest(dataset: Path) -> dict:
    return json.loads((dataset / "manifest.json").read_text(encoding="utf-8"))


def draw_masks(size, entries, fonts, bitmap: bool = False) -> Image.Image:
    scale = 1 if bitmap else 2
    width, height = size
    masks = Image.new("1" if bitmap else "L", (width * scale, height * scale))
    draw = ImageDraw.Draw(masks)
    if bitmap:
        draw.fontmode = "1"
    for text, x, y, font_px, language in entries:
        font = ImageFont.truetype(fonts[language], font_px * scale)
        draw.text((round(x * width * scale), round(y * height * scale)), text, font=font,
                  fill=1 if bitmap else 255, anchor="lt")
    return masks.convert("L").resize(size, Image.Resampling.BOX)


ADV_FIRST = ("「もう少し……遠くの灯が見える？」", .075, .811, 12, 1)
ADV_SECOND = ("“再等一下……能看清东北方向的灯吗？”", .075, .865, 11, 0)
CHOICES = [("去窗边确认", .197, .452, 12, 0), ("等待天色再暗一点", .197, .524, 11, 0)]
NVL_HEAD = ("傍晚的观测站", .12, .132, 18, 0)
NVL_LINES = [("まだ明るい。窓際で、ゆっくり息をついた。", 1),
             ("观测仪放在窗边。云层底部还有一点薄薄的橘色。", 0),
             ("パネルの文字は小さく、濁点だけが妙に目立っていた。", 1),
             ("街对面有一辆车驶过，玻璃上的倒影轻轻一晃。", 0),
             ("「もう帰る？」　「もう少し、ここにいる。」", 1),
             ("如果想起这天，我想我会记得最后一次转身。", 0)]


def procedural_truth(dataset: Path, fonts) -> list[Specimen]:
    manifest = load_manifest(dataset)
    if [entry["sha256"] for entry in manifest["fonts"]] != [file_sha(path) for path in fonts]:
        raise ValueError("The fixture's authored fonts are required for text bounds")
    items = []
    for scene in manifest["scenes"]:
        name = scene["name"]
        size = scene["width"], scene["height"]
        expected = "suggest"
        bitmap = scene["bitmap_text"]
        if scene["nvl"]:
            entries = [NVL_HEAD] + [(line, .12, .223 + .079 * i, 13 if i < 3 else 11, lang)
                                    for i, (line, lang) in enumerate(NVL_LINES)]
            truth = {"nvl": draw_masks(size, entries, fonts, bitmap)}
            category = "nvl"
        else:
            revealed = [ADV_FIRST, ADV_SECOND] if scene["reveal"] == 2 else [ADV_FIRST]
            truth = {"adv": draw_masks(size, revealed, fonts, bitmap)}
            category = "bitmap-adv" if bitmap else "dark-adv"
        if scene["choice"]:
            truth["choices"] = draw_masks(size, CHOICES, fonts)
            category = "mixed-dialogue-choice"
            expected = "ambiguous"
        if scene["reveal"] < 2:
            category = "single-line"
            expected = "abstain"
        if scene["opacity"] <= .3:
            category = "faded-contrast"
            expected = "abstain"
        w, h = size
        panel = Box(*(round(value * axis) for value, axis in zip(scene["dialogue"], (w, h, w, h), strict=True)))
        items.append(Specimen(name, category, dataset / "source" / f"{name}.png", truth, expected, panel))
    return items


def original_truth(dataset: Path) -> list[Specimen]:
    items = []
    for scene in load_manifest(dataset)["scenes"]:
        name = scene["name"]
        size = scene["width"], scene["height"]
        with Image.open(dataset / "glyph-mask" / f"{name}.png") as glyph:
            mask = glyph.convert("L").resize(size, Image.Resampling.BOX)
        width, height = size
        inset = round(width * .035)
        panel = Box(inset, scene["panel_y_reference_px"] // 2, width - inset, round(height * .958))
        items.append(Specimen(name, "original-bitmap" if scene["font_variant"] == "bitmap" else "original-aa",
                              dataset / "source" / f"{name}.png", {"adv": mask}, panel=panel))
    return items


def composite_text(source: Image.Image, mask: Image.Image, text_color: tuple[int, int, int]) -> Image.Image:
    result = source.copy()
    result.paste(text_color, (0, 0, source.width, source.height), mask)
    return result


def panel_image(image: Image.Image, panels: list[Box], alpha: int,
                rgb=(14, 18, 25)) -> Image.Image:
    surface = Image.new("RGBA", image.size)
    for box in panels:
        ImageDraw.Draw(surface).rounded_rectangle(box.pixels(), radius=5, fill=(*rgb, alpha))
    return Image.alpha_composite(image.convert("RGBA"), surface).convert("RGB")


def extra_cases(originals: Path, target: Path, fonts) -> list[Specimen]:
    results = []
    sizes = []
    for path in sorted((originals / "artwork").glob("*.png")):
        with Image.open(path) as source:
            image = source.convert("RGB").resize((source.width // 2, source.height // 2), Image.Resampling.BOX)
        width, height = image.size
        sizes.append(image)
        name = f"{path.stem}_no_text"
        results.append(Specimen(name, "original-no-text", write_fixture(target, name, image), {}, "abstain"))
        panel = Box(round(.04 * width), round(.70 * height), round(.96 * width), round(.98 * height))
        mask = draw_masks(image.size, [("青い風が窓の間を通り抜けた。", .09, .79, 13, 1),
                                       ("我们听见远处的风正在靠近。", .09, .86, 13, 0)], fonts)
        alpha = 95 if len(sizes) == 1 else 112
        name = f"{path.stem}_translucent_adv"
        painted = composite_text(panel_image(image, [panel], alpha), mask, (246, 242, 232))
        results.append(Specimen(name, "translucent-adv", write_fixture(target, name, painted), {"adv": mask}, panel=panel))
        name = f"{path.stem}_unbacked_adv"
        painted = composite_text(image, mask, (246, 242, 232))
        results.append(Specimen(name, "unbacked-adv", write_fixture(target, name, painted), {"adv": mask}, "optional", panel))

    image = sizes[0]
    width, height = image.size
    panel = Box(round(.04 * width), round(.74 * height), round(.96 * width), round(.96 * height))
    background = panel_image(image, [panel], 220)
    results.append(Specimen("empty_dark_panel", "empty-panel", write_fixture(target, "empty_dark_panel", background), {}, "abstain"))
    for length in (1, 3, 7, 11):
        name = f"typewriter_{length:02d}"
        mask = draw_masks(image.size, [("雨が止むまで待つことにした。"[:length], .08, .80, 14, 1)], fonts)
        varied = composite_text(background, mask, (245, 238, 230))
        results.append(Specimen(name, "typewriter", write_fixture(target, name, varied), {"adv": mask}, "abstain", panel))

    labels = ("海沿いの道を歩く", "部屋でもう少し待つ", "港の灯りを見に行く")
    y_values = [.39, .48, .57]
    positions = [(text, .5 - len(text) * 14 / width * .5, y, 14, 1)
                 for text, y in zip(labels, y_values, strict=True)]
    panels = [Box(round(.29 * width), round((y - .025) * height), round(.71 * width), round((y + .058) * height))
              for y in y_values]
    mask = draw_masks(image.size, positions, fonts)
    choices = composite_text(panel_image(image, panels, 230), mask, (251, 228, 208))
    results.append(Specimen("centered_choices", "centered-choices", write_fixture(target, "centered_choices", choices),
                            {"choices": mask}, panel=Box(panels[0].left, panels[0].top, panels[-1].right, panels[-1].bottom)))

    # Negative control with many small bright repeated geometric marks, none authored as text.
    clutter = Image.new("RGB", image.size, (57, 52, 60))
    draw = ImageDraw.Draw(clutter)
    rng = np.random.default_rng(975)
    for row in range(4, height - 12, 13):
        for column in range(4, width - 12, 13):
            x, y = column + int(rng.integers(0, 6)), row + int(rng.integers(0, 4))
            shade = int(rng.integers(100, 254))
            draw.rectangle((x, y, x + 2, y + 3), fill=(shade, shade, shade))
    results.append(Specimen("dense_geometric_clutter", "clutter", write_fixture(target, "dense_geometric_clutter", clutter),
                            {}, "abstain"))
    return results


def stress_cases(target: Path, fonts) -> list[Specimen]:
    out = []
    width = 1024
    height = 576
    gray = np.broadcast_to(np.linspace(29, 85, width), (height, width)).astype(np.uint8)
    backdrop = Image.fromarray(gray).convert("RGB")
    diagram = backdrop.copy()
    brush = ImageDraw.Draw(diagram)
    # Nonlinguistic status pips with the spatial regularity of a dialogue's baselines.
    for row in (425, 475):
        for column in range(135, 471, 12):
            brush.rectangle((column, row, column + 5, row + 7), outline=(221, 218, 206), width=1)
            brush.point((column + 2, row + 3), fill=(221, 218, 206))
    out.append(Specimen("repeated_status_pips", "decorative-negative", write_fixture(target, "repeated_status_pips", diagram),
                        {}, "abstain"))

    mosaic = backdrop.copy()
    brush = ImageDraw.Draw(mosaic)
    rng = np.random.default_rng(2942)
    for top in (428, 474):
        for col in range(130, 432, 11):
            shape = int(rng.integers(0, 5))
            w = int(rng.integers(4, 9))
            fill = (218, 214, 202)
            rect = (col, top, col + w, top + 8)
            if shape == 0:
                brush.ellipse(rect, outline=fill, width=2)
            elif shape == 1:
                brush.rectangle(rect, outline=fill, width=2)
            elif shape == 2:
                brush.line([(col, top), (col + w, top + 4), (col, top + 8)], fill=fill, width=2)
            elif shape == 3:
                brush.polygon([(col, top + 4), (col + 3, top), (col + w, top + 4), (col + 3, top + 8)], fill=fill)
            else:
                brush.line([(col, top + 4), (col + w, top + 4), (col + w, top + 8)], fill=fill, width=2)
    out.append(Specimen("varied_nontext_icons", "decorative-negative", write_fixture(target, "varied_nontext_icons", mosaic),
                        {}, "abstain"))

    # Independent glyph scale, placement and strings.
    for width, height, name, font_px, placement in ((1024, 576, "novel_wide_type", 17, (.17, .71, .80)),
                                                   (640, 480, "novel_small_type", 9, (.21, .75, .84))):
        luma = np.broadcast_to(np.linspace(18, 76, width), (height, width)).astype(np.uint8)
        patterned = Image.fromarray(luma).convert("RGB")
        left, top, second_top = placement
        authored = [("待って。それから扉を開けよう。", left, top, font_px, 1),
                    ("请把尚未读完的那一页留在那里。", left, second_top, font_px, 0)]
        mask = draw_masks((width, height), authored, fonts)
        painted = composite_text(patterned, mask, (248, 248, 249))
        out.append(Specimen(name, "varied-type", write_fixture(target, name, painted), {"adv": mask}, "optional"))
    return out


def dark_cases(originals: Path, target: Path, fonts) -> list[Specimen]:
    out = []
    for index, path in enumerate(sorted((originals / "artwork").glob("*.png"))):
        with Image.open(path) as original:
            image = original.convert("RGB").resize((original.width // 2, original.height // 2), Image.Resampling.BOX)
        width, height = image.size
        panel = Box(round(.035 * width), round(.69 * height), round(.95 * width), round(.96 * height))
        entries = [("雨音の向こうにも、まだ道があった。", .096, .768, 9, 1),
                   ("故事翻过这一页，微光还留在窗边。", .096, .832, 9, 0)]
        fixtures = (
            ("dark_small", (27, 23, 34), (246, 242, 231), 242, False, "suggest"),
            ("violet_bitmap", (94, 24, 139), (239, 241, 246), 224, True, "suggest"),
            ("navy_textured", (16, 52, 142), (249, 236, 212), 148, False, "suggest"),
            ("red_unbacked", (105, 20, 35), (241, 237, 226), 0, False, "optional"),
        )
        for tag, ink, paper, opacity, bitmap, expectation in fixtures:
            text = draw_masks(image.size, entries, fonts, bitmap)
            framed = panel_image(image, [panel], opacity, paper)
            result = composite_text(framed, text, ink)
            name = f"dark_{index+1}_{tag}"
            out.append(Specimen(name, tag, write_fixture(target, name, result), {"adv": text}, expectation,
                                panel, "dark"))
        name = f"dark_{index+1}_no_text"
        out.append(Specimen(name, "dark-original-no-text", write_fixture(target, name, image), {}, "abstain",
                            polarity="dark"))
    return out


def score(item: Specimen, proposal: dict) -> dict:
    rec = {"name": item.name, "category": item.category, "input_sha256": file_sha(item.source),
           "expected": item.acceptance, "result": proposal, "coverage": {}, "polarity": item.polarity}
    selected = proposal.get("proposal")
    for layout, mask in item.truth.items():
        authored_box = get_box(mask)
        candidate = next((x for x in proposal["candidates"] if x["layout"] == layout), None)
        evidence = {"glyph_bounds_source_px": authored_box.pixels()}
        if candidate:
            box = Box(*candidate["box"])
            ink = np.asarray(mask) > 0
            inside = int(np.count_nonzero(ink[box.top:box.bottom, box.left:box.right]))
            total = int(np.count_nonzero(ink))
            evidence.update(pixel_recall=inside / total, fully_contains=inside == total,
                            missed_glyph_pixels=total - inside,
                            proposed_panel_area_share=box.area / item.panel.area if item.panel else None)
        rec["coverage"][layout] = evidence
    if item.acceptance == "suggest":
        rec["pass"] = bool(selected and rec["coverage"].get(selected["layout"], {}).get("fully_contains"))
    elif item.acceptance == "abstain":
        rec["pass"] = not proposal["candidates"]
    elif item.acceptance == "optional":
        rec["pass"] = not proposal["candidates"] or bool(
            selected and rec["coverage"].get(selected["layout"], {}).get("fully_contains"))
    else:
        rec["pass"] = selected is None and all(evidence.get("fully_contains") for evidence in rec["coverage"].values())
    return rec


def cross_check(runner: Path, target: Path, name: str, polarity: str, image: Image.Image,
                proposal: dict | None = None) -> dict:
    width, height = image.size
    data = np.asarray(image.convert("RGB"), dtype=np.uint8)
    pitch = (4 * width + 255) & ~255
    buffer = np.full((height, pitch), 0xA5, dtype=np.uint8)
    png_bgra = buffer[:, :4 * width].reshape(height, width, 4)
    png_bgra[..., :3] = data[..., ::-1]
    # Alpha is deliberately nonuniform to check that native preprocessing ignores it.
    png_bgra[..., 3] = np.arange(width, dtype=np.int64) % 256
    raw = target / "input.bgra"
    native = target / "ink.mask"
    raw.write_bytes(buffer.tobytes())
    native.unlink(missing_ok=True)
    execution = subprocess.run([str(runner), str(width), str(height), str(pitch), polarity, str(raw), str(native)],
                               check=True, timeout=10, capture_output=True, text=True)
    ink, strong = ink_masks(image, polarity)
    reference = (ink.astype(np.uint8) | (strong.astype(np.uint8) << 1)).tobytes()
    if native.read_bytes() != reference:
        raise ValueError(f"C++ and NumPy preprocessing disagree on {name}")
    result = {"preprocess_ms": float(execution.stdout.strip())}
    if proposal is not None:
        command = [str(runner), str(width), str(height), str(pitch), polarity, str(raw), "--detect"]
        run = subprocess.run(command, check=True, timeout=10, capture_output=True, text=True)
        native = json.loads(run.stdout)
        keys = ("layout", "box", "lines")
        candidates = [{key: candidate[key] for key in keys} for candidate in proposal["candidates"]]
        if (native["reason"] != proposal["reason"] or native["candidates"] != candidates
                or native["point_scale"] != proposal.get("exact_duplicated_pixel_scale", 1)):
            raise ValueError(f"Native and NumPy proposals disagree on {name}: {native} vs {candidates}")
        result["detector_ms"] = native["cpu_ms"]
    return result


def cross_check_edges(runner: Path, directory: Path) -> int:
    rng = np.random.default_rng(1722)
    count = 0
    for width, height in ((1, 1), (1, 11), (3, 2), (9, 9), (23, 11), (41, 19)):
        data = rng.integers(0, 256, (height, width, 3), dtype=np.uint8)
        for polarity in ("light", "dark"):
            cross_check(runner, directory, f"edge {width}x{height} {polarity}", polarity, Image.fromarray(data))
            count += 1
    return count


def sheet(path: Path, specimens: list[Specimen], records: list[dict]) -> None:
    columns = 4
    cell_w, cell_h = 246, 200
    rows = (len(records) + columns - 1) // columns
    overview = Image.new("RGB", (columns * cell_w, rows * cell_h), (24, 28, 37))
    paint = ImageDraw.Draw(overview)
    for index, (item, rec) in enumerate(zip(specimens, records, strict=True)):
        with Image.open(item.source) as opened:
            width, height = opened.size
            thumbnail = opened.convert("RGB")
            thumbnail.thumbnail((cell_w - 12, cell_h - 43), Image.Resampling.LANCZOS)
        x, y = index % columns * cell_w + 6, index // columns * cell_h + 4
        overview.paste(thumbnail, (x, y + 20))
        scale_x, scale_y = thumbnail.width / width, thumbnail.height / height

        def overlay(box, color):
            paint.rectangle((x + box[0] * scale_x, y + 20 + box[1] * scale_y,
                             x + box[2] * scale_x, y + 20 + box[3] * scale_y), outline=color, width=1)

        for glyph in rec["coverage"].values():
            overlay(glyph["glyph_bounds_source_px"], "#f7e099")
        for region in rec["result"]["candidates"]:
            overlay(region["box"], "#77edc7")
        color = "#f0f3f9" if rec["pass"] else "#ff8e97"
        paint.text((x, y), item.name[:37], fill=color)
        status = ", ".join(entry["layout"] for entry in rec["result"]["candidates"]) or "abstained"
        paint.text((x, y + 24 + thumbnail.height), status, fill=color)
    overview.save(path)


def main() -> None:
    root = Path(__file__).resolve().parents[2]
    sys.path.insert(0, str(root / "tools/visual_bench"))
    from fixtures import font_pair

    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ("visual-bench", "originals", "work"):
        parser.add_argument(f"--{arg}", type=Path, required=True)
    for arg in ("zh-font", "ja-font"):
        parser.add_argument(f"--{arg}", type=Path)
    parser.add_argument("--stress", action="store_true", help="Include difficult decorative and independent typography controls")
    parser.add_argument("--dark", action="store_true", help="Add manually selected dark-polarity controls")
    parser.add_argument("--native-preprocess", type=Path, help="Verify every mask code against the C++ fixture")
    parser.add_argument("--native-detector", action="store_true", help="Also verify C++ decisions and ordered boxes")
    args = parser.parse_args()
    if args.native_detector and not args.native_preprocess:
        parser.error("--native-detector needs the C++ runner from --native-preprocess")
    fonts = font_pair(args.zh_font, args.ja_font)
    visual, originals = args.visual_bench.resolve(strict=True), args.originals.resolve(strict=True)
    work = args.work.resolve()
    work.mkdir(parents=True)
    target = work / "controls"
    target.mkdir()
    specimens = procedural_truth(visual, fonts) + original_truth(originals) + extra_cases(originals, target, fonts)
    if args.stress:
        specimens.extend(stress_cases(target, fonts))
    if args.dark:
        specimens.extend(dark_cases(originals, target, fonts))
    if args.native_preprocess:
        runner = args.native_preprocess.resolve(strict=True)
        native_temp = work / "native-cross-check"
        native_temp.mkdir()
        edges = cross_check_edges(runner, native_temp)
        if args.native_detector:
            command = [str(runner), "3840", "2160", "15360", "light", str(native_temp / "unused.bgra"), "--detect"]
            large = json.loads(subprocess.run(command, check=True, capture_output=True, text=True, timeout=5).stdout)
            if large["reason"] != "unsupported geometry" or large["candidates"]:
                raise ValueError("The 4K proposal must abstain before reading source pixels")
    records = []
    for item in specimens:
        with Image.open(item.source) as image:
            image.load()
            start = perf_counter()
            proposal = suggest(image, item.polarity)
            elapsed = (perf_counter() - start) * 1000
            native = (cross_check(runner, native_temp, item.name, item.polarity, image,
                                  proposal if args.native_detector else None) if args.native_preprocess else {})
        result = score(item, proposal)
        result["cpu_ms_after_decode"] = elapsed
        result["native_preprocess_ms"] = native.get("preprocess_ms")
        result["native_detector_ms"] = native.get("detector_ms")
        records.append(result)
    report = work / "dialogue-proposals.json"
    report.write_text(json.dumps({"schema": 1, "method": "selected-frame only, no engine callbacks or OCR",
                                  "visual_bench_manifest_sha256": file_sha(visual / "manifest.json"),
                                  "originals_manifest_sha256": file_sha(originals / "manifest.json"),
                                  "native_preprocess_sha256": file_sha(runner) if args.native_preprocess else None,
                                  "native_preprocess_edge_vectors": edges if args.native_preprocess else None,
                                  "native_4k_policy": large if args.native_detector else None,
                                  "cases": records}, indent=2) + "\n", encoding="utf-8")
    sheet(work / "contact.png", specimens, records)
    for case in records:
        print(case["name"], case["pass"], case["result"]["reason"],
              {key: value.get("pixel_recall") for key, value in case["coverage"].items()})
    print(report)


if __name__ == "__main__":
    main()
