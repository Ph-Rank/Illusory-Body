# SPDX-License-Identifier: GPL-3.0-only
"""Author independent retention, real moves, and lookalike thought experiments."""

from dataclasses import dataclass
from pathlib import Path
import sys

import numpy as np
from PIL import Image, ImageChops, ImageDraw

from evaluate import composite_text, draw_masks, get_box, original_truth, panel_image, procedural_truth
from proposal import Box
from temporal_tracker import Region

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "visual_bench"))
from fixtures import font_pair


@dataclass
class Frame:
    image: Image.Image
    target: Region
    segment: str
    move_is_expected: bool = False


@dataclass
class Scenario:
    name: str
    start: Region
    frames: list[Frame]
    polarity: str = "light"


def read(path):
    with Image.open(path) as file:
        return file.convert("RGB")


def region(mask, layout):
    return Region(get_box(mask), layout)


def locked(value, size, x=16, y=10):
    return Region(value.box.grow(x, y).clip(*size), value.layout)


def segment(image, target, label, count, moving=False):
    return [Frame(image, target, label, moving) for _ in range(count)]


def screen_gradient(size, seed=190):
    width, height = size
    y, x = np.indices((height, width), dtype=np.uint32)
    value = 16 + (x // 57 + y // 29 + seed) % 39
    return Image.fromarray(np.stack((value + 7, value + 4, value + 12), axis=2).astype(np.uint8))


def caption(backdrop, entries, fonts, layout="adv", dark=False):
    mask = draw_masks(backdrop.size, entries, fonts)
    rgb = (33, 22, 42) if dark else (244, 238, 230)
    return composite_text(backdrop, mask, rgb), region(mask, layout)


def choices_layer(background, fonts, active=0):
    w, h = background.size
    rows = [("遠回りして駅へ向かう", 1), ("在桥边再等一会儿", 0), ("灯りのある部屋に戻る", 1)]
    positions = [.325, .423, .521]
    panels = [Box(round(w * .28), round(h * (y - .02)), round(w * .72), round(h * (y + .052)))
              for y in positions]
    selections = Image.new("RGBA", background.size)
    draw = ImageDraw.Draw(selections)
    for i, area in enumerate(panels):
        palette = (52, 54, 66) if i == active else (14, 18, 25)
        draw.rounded_rectangle(area.pixels(), radius=5, fill=(*palette, 239))
    composed = Image.alpha_composite(background.convert("RGBA"), selections).convert("RGB")
    entries = [(line, .5 - len(line) * 15 / w / 2., y, 15, lang)
               for y, (line, lang) in zip(positions, rows, strict=True)]
    return caption(composed, entries, fonts, "choices")


def cg_base(dataset, item, dark_panel=True):
    stem = item.name.rsplit("_", 1)[0]
    original = read(dataset / "artwork" / f"{stem}.png").resize(item.truth["adv"].size, Image.Resampling.BOX)
    return panel_image(original, [item.panel], 232) if dark_panel else original


def apply_partial(background, original, mask, fraction):
    clipped = mask.copy()
    left, top, right, bottom = mask.getbbox()
    y = round(top + (bottom - top) * fraction)
    clipped.paste(0, (left, y, right, bottom))
    out = background.copy()
    # The original RGB already contains the precise antialias blend.
    out.paste(original, (0, 0), clipped.point(lambda code: 255 if code else 0))
    return out


def original_controls(dataset, fonts):
    originals = original_truth(dataset)
    rain = next(item for item in originals if "rain" in item.name and item.name.endswith("_aa"))
    old = read(rain.source)
    target = region(rain.truth["adv"], "adv")
    substrate = cg_base(dataset, rain)
    both, _ = choices_layer(old, fonts)
    partial = apply_partial(substrate, old, rain.truth["adv"], .49)
    continued = []
    for i in range(8):
        variant, _ = choices_layer(partial, fonts, i % 3)
        continued.append(Frame(variant, target, "highlight animation with earlier row still visible"))
    stay = Scenario("original-adv-retained-with-choice-ui", locked(target, old.size),
                    segment(old, target, "selected ADV", 3) +
                    segment(both, target, "ambiguous full ADV and choices", 3) + continued +
                    segment(old, target, "full ADV resumes", 3))

    harbor = next(item for item in originals if "harbor" in item.name and item.name.endswith("_bitmap"))
    previous = read(harbor.source)
    expected = region(harbor.truth["adv"], "adv")
    background = cg_base(dataset, harbor)
    normal_choice, choice = choices_layer(background, fonts)
    # This is an actual replacement of the previous dialogue, not the overlay above.
    choices = Scenario("original-replaced-by-real-choices", locked(expected, previous.size),
        segment(previous, expected, "selected ADV", 4) +
        segment(background, expected, "previous text removed", 3) +
        segment(normal_choice, choice, "new stable choices", 10, True))
    return stay, choices


def procedural_controls(dataset, fonts):
    items = {item.name: item for item in procedural_truth(dataset, fonts)}
    selected = items["adv43_complete"]
    old = read(selected.source)
    old_target = region(selected.truth["adv"], "adv")
    initial = locked(old_target, old.size)
    next_page = items["nvl_page"]
    nvl = read(next_page.source)
    nvl_target = region(next_page.truth["nvl"], "nvl")
    fade = Scenario("adv-fade-to-independent-nvl-page", initial,
                    segment(old, old_target, "selected ADV", 4) +
                    [Frame(read(items[name].source), old_target, "fading ADV") for name in ("fade75", "fade30")] +
                    segment(Image.new("RGB", old.size), old_target, "black cut", 3) +
                    segment(Image.blend(Image.new("RGB", nvl.size), nvl, .28), old_target, "NVL fading in", 3) +
                    segment(nvl, nvl_target, "settled NVL", 12, True))
    geometry = Scenario("source-geometry-change", initial,
                        segment(old, old_target, "selected ADV", 4) +
                        segment(nvl.resize((1000, 750), Image.Resampling.BICUBIC),
                                old_target, "different viewport needs confirmation", 8) +
                        segment(old, old_target, "original viewport restored", 4))
    return fade, geometry


def moved_controls(fonts):
    dark_backdrop = screen_gradient((800, 600), 987)
    rows = ("波間の灯を数えながら待った。", "海面上的灯一直在轻轻摇晃。")
    def at(x, y, other=rows):
        return caption(dark_backdrop, [(other[0], x, y, 13, 1), (other[1], x, y + .072, 13, 0)], fonts)

    old, old_target = at(.092, .756)
    disjoint, new_target = at(.625, .774)
    overlap_text, _ = at(.192, .756, ("空の色が落ち着いてきた。", "天空的颜色渐渐暗了下来。"))
    initial = locked(old_target, old.size)
    shifted = Scenario("same-layout-independent-horizontal-move", initial,
        segment(old, old_target, "selected ADV", 4) +
        segment(dark_backdrop, old_target, "old ink disappeared", 3) +
        segment(disjoint, new_target, "stable dialogue moved right", 12, True))
    overlap = Scenario("uncertain-overlap-with-adjacent-ui-copy", initial,
        segment(old, old_target, "selected ADV", 4) +
        segment(overlap_text, old_target, "overlapping conflicting geometry", 10) +
        segment(old, old_target, "restored original ADV", 4))

    short, short_target = at(.092, .756, ("波間の灯を数えながら待っ", "海面上的灯一直在轻轻摇"))
    longer, long_target = at(.092, .756, ("波間の灯を数えながら待っていた。", "海面上的灯一直在轻轻摇晃着。"))
    typewriter = Scenario("bounded-growth-for-two-typed-lines", locked(short_target, short.size, 23, 10),
        segment(short, short_target, "two short selected lines", 3) +
        segment(longer, long_target, "new strokes persistently extend both lines", 10, True))

    white_base = ImageChops.invert(screen_gradient((736, 414), 245))
    a, preferred = caption(white_base, [("残された手紙はどこへ？", .12, .768, 12, 1),
                                       ("留在这里的书信在哪里？", .12, .853, 12, 0)], fonts, dark=True)
    b, alternate = caption(white_base, [("扉を開ける前に待とう。", .565, .775, 12, 1),
                                       ("打开门之前先等一下。", .565, .855, 12, 0)], fonts, dark=True)
    light_box = Scenario("dark-ink-on-bright-moving-dialogue", locked(preferred, a.size),
                         segment(a, preferred, "selected dark ink", 4) +
                         segment(white_base, preferred, "line removed", 3) +
                         segment(b, alternate, "another stable dark-ink box", 12, True), "dark")
    return shifted, overlap, typewriter, light_box


def lookalike_controls(controls, fonts):
    nontext = read(controls / "varied_nontext_icons.png")
    base = screen_gradient(nontext.size, 2286)
    page, target = caption(base, [("窓辺の記録を読み直した。", .12, .12, 15, 1),
                                  ("这里记下了几次海潮的方向。", .12, .20, 15, 0),
                                  ("最後の一頁に短い印がある。", .12, .28, 15, 1),
                                  ("最后一行写得很轻。", .12, .36, 15, 0)], fonts, "nvl")
    output = []
    for purpose, duration in (("transient", 2), ("persistent", 11)):
        output.append(Scenario(f"{purpose}-known-nonlinguistic-symbols", locked(target, page.size),
            segment(page, target, "selected authored NVL", 4) +
            segment(nontext, target, "artificial glyph-like HUD with no target dialogue", duration) +
            segment(page, target, "resume original page", 7)))
    return output


def heldout_close_move(fonts):
    backdrop = screen_gradient((768, 432), 1375)
    original_entries = [("風向きが変わるまで休もう。", .12, .730, 14, 1),
                        ("先在这里歇一会再出发。", .12, .815, 14, 0)]
    close_entries = [("鐘の音が聞こえる窓のそば。", .23, .755, 14, 1),
                     ("就坐在能听到钟声的窗边。", .23, .840, 14, 0)]
    initial, old = caption(backdrop, original_entries, fonts)
    relocated, new = caption(backdrop, close_entries, fonts)
    return Scenario("heldout-legitimate-but-overlapping-move", locked(old, initial.size),
                    segment(initial, old, "selected original ADV", 4) +
                    segment(backdrop, old, "clear previous dialogue", 3) +
                    segment(relocated, new, "real replacement with nearby overlapping geometry", 12, True))


def fixtures(originals, visual, controls):
    fonts = font_pair(None, None)
    return [
        *original_controls(originals, fonts),
        *procedural_controls(visual, fonts),
        *moved_controls(fonts),
        *lookalike_controls(controls, fonts),
        heldout_close_move(fonts),
    ]
