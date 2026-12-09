"""Original CJK text and artwork controls for source-encoding experiments."""

from dataclasses import dataclass
import json
from pathlib import Path
import sys

import numpy as np
from PIL import Image, ImageChops, ImageDraw, ImageFont


@dataclass(frozen=True)
class Fixture:
    name: str
    size: tuple[int, int]
    background: str
    font: int
    phase: tuple[float, float]
    bitmap: bool
    panel: tuple[int, int, int, int]
    colors: tuple[tuple[int, int, int], tuple[int, int, int]]


FIXTURES = (
    Fixture("canal_small_aa", (640, 480), "canal", 9, (.25, .75), False,
            (18, 21, 39, 232), ((241, 232, 218), (214, 226, 246))),
    Fixture("archive_dark_aa", (768, 432), "paper", 10, (.75, .25), False,
            (246, 230, 203, 239), ((39, 22, 61), (63, 28, 29))),
    Fixture("signal_color_aa", (736, 414), "signal", 13, (.50, .75), False,
            (18, 27, 33, 135), ((253, 151, 34), (87, 224, 246))),
    Fixture("canal_translucent_aa", (640, 480), "canal", 11, (.50, .25), False,
            (18, 21, 39, 95), ((251, 219, 203), (207, 225, 245))),
    Fixture("poster_small_bitmap", (560, 420), "paper", 10, (0, 0), True,
            (234, 219, 198, 255), ((69, 23, 131), (27, 38, 82))),
    Fixture("signal_color_bitmap", (640, 360), "signal", 13, (0, 0), True,
            (16, 25, 31, 230), ((246, 150, 70), (95, 231, 208))),
)

STRINGS = (
    ("「朝の船はもう来ない？」", "她把船票留在桥边的窗下。"),
    ("「しるしのある頁から読もう。」", "手记留在靠海的书柜里。"),
    ("「青い標識から離れて。」", "第二盏指示灯仍然亮着。"),
    ("「風の向きが変わったね。」", "我们沿着河岸慢慢往回走。"),
    ("日付の下に線を引いた。", "把旧地图翻到最下面。"),
    ("光が消えるまで待とう。", "三号信标先闪了一下。"),
)


def backdrop(fixture: Fixture, scale: int) -> Image.Image:
    width, height = (axis * scale for axis in fixture.size)
    x = np.linspace(0, 1, width, dtype=np.float32)[None, :]
    y = np.linspace(0, 1, height, dtype=np.float32)[:, None]
    if fixture.background == "paper":
        glow = np.exp(-((x - .58) * 2.0) ** 2 - ((y - .53) * 1.9) ** 2)
        stripe = np.cos((x * .91 + y * .35) * 110)
        values = [126 + 87 * glow + 5 * stripe, 87 + 94 * glow + 4 * stripe, 54 + 109 * glow + 3 * stripe]
    elif fixture.background == "signal":
        grid = np.sin(x * 42 + y * 15) * np.cos(y * 31 - x * 7)
        values = [31 + 23 * x + 19 * y + 18 * grid, 29 + 27 * y + 11 * grid, 52 + 56 * x + 23 * grid]
    else:
        shimmer = np.sin(x * 135 - y * 62) ** 8 * np.exp(-((y - .64) * 5) ** 2)
        glow = np.exp(-((x - .23) * 4) ** 2 - ((y - .56) * 4) ** 2)
        values = [14 + 34 * glow + 12 * y + 28 * shimmer,
                  18 + 42 * glow + 18 * y + 11 * shimmer,
                  41 + 66 * glow + 19 * y + 28 * shimmer]
    pixels = np.rint(np.clip(np.stack(values, axis=-1), 0, 255)).astype(np.uint8)
    result = Image.fromarray(pixels)
    draw = ImageDraw.Draw(result)
    rng = np.random.default_rng(427 if fixture.name == "canal_translucent_aa" else 308)
    if fixture.background == "paper":
        for shelf in range(7):
            top = round((.105 + shelf * .104) * height)
            draw.rectangle((round(.05 * width), top, round(.43 * width), top + 11 * scale), fill=(104, 69, 63))
            for spine in range(19):
                x0 = round((.055 + spine * .019) * width)
                red = int(rng.integers(85, 146))
                draw.rectangle((x0, top - 31 * scale, x0 + 7 * scale, top), fill=(red, 67, 78))
        draw.ellipse((round(.64 * width), round(.21 * height), round(.82 * width), round(.40 * height)),
                     fill=(228, 182, 91), outline=(230, 156, 60), width=scale)
    elif fixture.background == "signal":
        for row in range(8):
            top = round((.18 + .091 * row) * height)
            for column in range(17):
                start = round((.05 + .055 * column) * width)
                rgb = [(33, 54, 84), (68, 42, 83), (39, 78, 90), (107, 89, 60)][(row + column) % 4]
                draw.rounded_rectangle((start, top, start + 14 * scale, top + 16 * scale), radius=4 * scale,
                                       fill=rgb, outline=(83, 77, 103), width=scale)
    else:
        for building in range(19):
            x0 = round((.015 + building * .052) * width)
            top = round((.37 + .23 * rng.random()) * height)
            draw.rectangle((x0, top, x0 + 22 * scale, round(.65 * height)), fill=(36, 36, 65))
            for row in range(4):
                offset = (7 + row * 8) * scale
                if top + offset < .63 * height:
                    draw.rectangle((x0 + 6 * scale, top + offset, x0 + 10 * scale, top + offset + 3 * scale),
                                   fill=(220, 166, 79))
        for line in range(41):
            start = int(rng.integers(0, width))
            level = int(rng.integers(round(.66 * height), height))
            draw.line((start, level, start + int(rng.integers(14, 72)) * scale, level + 2 * scale),
                      fill=(113, 103, 153), width=scale)
    return result


def raster_origin(fixture: Fixture, index: int, scale: int) -> tuple[int, int]:
    w, h = fixture.size
    origin = (.085 * w + fixture.phase[0], (.758 + .076 * index) * h + fixture.phase[1])
    return tuple(round(value * scale) for value in origin)


def text_mask(fixture: Fixture, text: str, font, index: int, scale: int) -> Image.Image:
    w, h = fixture.size
    if fixture.bitmap:
        bitmap = Image.new("1", fixture.size)
        draw = ImageDraw.Draw(bitmap)
        draw.fontmode = "1"
        draw.text(raster_origin(fixture, index, 1), text, font=ImageFont.truetype(font, fixture.font),
                  fill=1, anchor="lt")
        return bitmap.convert("L").resize((w * scale, h * scale), Image.Resampling.NEAREST)
    mask = Image.new("L", (w * scale, h * scale))
    ImageDraw.Draw(mask).text(raster_origin(fixture, index, scale), text,
                             font=ImageFont.truetype(font, fixture.font * scale), fill=255, anchor="lt")
    return mask


def prepare(root: Path, output: Path) -> list[dict]:
    sys.path.insert(0, str(root / "tools/visual_bench"))
    from fixtures import font_pair

    fonts = font_pair(None, None)
    for key in ("source", "reference", "glyph-mask", "background"):
        (output / key).mkdir(parents=True)
    scenes = []
    for fixture, strings in zip(FIXTURES, STRINGS, strict=True):
        w, h = fixture.size
        scale = 4
        source_art = backdrop(fixture, scale)
        panel = Image.new("RGBA", source_art.size)
        area = tuple(round(edge * size) for edge, size in zip((.035, .70, .956, .946), (w * scale, h * scale) * 2))
        ImageDraw.Draw(panel).rounded_rectangle(area, radius=5 * scale, fill=fixture.panel)
        bare = Image.alpha_composite(source_art.convert("RGBA"), panel).convert("RGB")
        image = bare.copy()
        mask = Image.new("L", image.size)
        for index, (text, color) in enumerate(zip(strings, fixture.colors, strict=True)):
            glyphs = text_mask(fixture, text, fonts[1 - index], index, scale)
            image.paste(color, (0, 0, image.width, image.height), glyphs)
            mask = ImageChops.lighter(mask, glyphs)
        high = image.resize((w * 2, h * 2), Image.Resampling.BOX)
        native_mask = mask.resize((w, h), Image.Resampling.BOX)
        name = fixture.name
        high.save(output / "reference" / f"{name}.png")
        high.resize((w, h), Image.Resampling.BOX).save(output / "source" / f"{name}.png")
        mask.resize(high.size, Image.Resampling.BOX).save(output / "glyph-mask" / f"{name}.png")
        bare.resize(high.size, Image.Resampling.BOX).save(output / "background" / f"{name}.png")
        bounds = native_mask.getbbox()
        if bounds is None:
            raise ValueError(f"No authored glyphs in {name}")
        raster_scale = 1 if fixture.bitmap else scale
        precise_origins = [tuple(value / raster_scale for value in raster_origin(fixture, row, raster_scale))
                           for row in range(len(strings))]
        scenes.append({"name": name, "size": fixture.size, "font_px": fixture.font, "phase": fixture.phase,
                       "bitmap": fixture.bitmap, "sequence": name, "width": w, "height": h,
                       "glyph_origin_source": precise_origins,
                       "glyph_bounds_source": bounds, "panel_y_reference_px": 2 * round(h * .70),
                       "text": strings})
    (output / "manifest.json").write_text(json.dumps({"schema": 1, "scenes": scenes}, indent=2, ensure_ascii=False) + "\n",
                                          encoding="utf-8")
    return scenes
