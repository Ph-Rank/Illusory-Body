"""Original visual-novel fixtures with known high-resolution references."""

from dataclasses import dataclass
from pathlib import Path
import math
import os
import random

import numpy as np
from PIL import Image, ImageDraw, ImageFont

Rect = tuple[float, float, float, float]


@dataclass(frozen=True)
class Scene:
    name: str
    sequence: str
    width: int
    height: int
    dialogue: Rect
    artwork_probe: Rect
    text_probe: Rect
    reveal: int = 2
    movement: int = 0
    opacity: float = 1.0
    nvl: bool = False
    choice: bool = False
    bitmap_text: bool = False


ADV_BOX = (0.04, 0.72, 0.96, 0.96)
ARTWORK_PROBE = (0.54, 0.19, 0.88, 0.69)
ADV_TEXT = (0.075, 0.804, 0.89, 0.915)
SCENES = (
    Scene("adv43_partial", "adv43", 800, 600, ADV_BOX, ARTWORK_PROBE, ADV_TEXT, reveal=1),
    Scene("adv43_complete", "adv43", 800, 600, ADV_BOX, ARTWORK_PROBE, ADV_TEXT),
    Scene("adv43_choice", "adv43", 800, 600, ADV_BOX, ARTWORK_PROBE, ADV_TEXT, choice=True),
    Scene("bitmap43_partial", "bitmap43", 800, 600, ADV_BOX, ARTWORK_PROBE, ADV_TEXT,
          reveal=1, bitmap_text=True),
    Scene("bitmap43_complete", "bitmap43", 800, 600, ADV_BOX, ARTWORK_PROBE, ADV_TEXT,
          bitmap_text=True),
    Scene("pan00", "pan", 1280, 720, ADV_BOX, ARTWORK_PROBE, ADV_TEXT),
    Scene("pan01", "pan", 1280, 720, ADV_BOX, ARTWORK_PROBE, ADV_TEXT, movement=7),
    Scene("pan02", "pan", 1280, 720, ADV_BOX, ARTWORK_PROBE, ADV_TEXT, movement=14),
    Scene("bitmap_pan00", "bitmap_pan", 1280, 720, ADV_BOX, ARTWORK_PROBE, ADV_TEXT,
          bitmap_text=True),
    Scene("bitmap_pan01", "bitmap_pan", 1280, 720, ADV_BOX, ARTWORK_PROBE, ADV_TEXT,
          movement=12, bitmap_text=True),
    Scene("fade75", "fade", 800, 600, ADV_BOX, ARTWORK_PROBE, ADV_TEXT, opacity=0.75),
    Scene("fade30", "fade", 800, 600, ADV_BOX, ARTWORK_PROBE, ADV_TEXT, opacity=0.30),
    Scene(
        "nvl_page", "nvl", 800, 600,
        (0.0, 0.0, 1.0, 1.0), (0.54, 0.18, 0.85, 0.72),
        (0.12, 0.17, 0.90, 0.65), nvl=True,
    ),
)


def font_pair(chinese: Path | None, japanese: Path | None) -> tuple[Path, Path]:
    fonts_directory = Path(os.environ.get("WINDIR", "C:/Windows")) / "Fonts"
    fonts = (
        chinese or fonts_directory / "simsun.ttc",
        japanese or fonts_directory / "msgothic.ttc",
    )
    for path in fonts:
        if not path.is_file():
            raise FileNotFoundError(
                f"Missing CJK font {path}. Provide both --zh-font and --ja-font on other systems."
            )
    return fonts


def draw_sky(width: int, height: int, phase: float) -> Image.Image:
    x = np.linspace(0.0, 1.0, width, dtype=np.float32)[None, :]
    y = np.linspace(0.0, 1.0, height, dtype=np.float32)[:, None]
    glow = np.exp(-(((x - 0.30 + phase) / 0.22) ** 2 + ((y - 0.48) / 0.20) ** 2))
    bloom = np.sin(y * math.pi) * 0.72 + y * 0.28
    channels = (
        21.0 + 144.0 * bloom + 74.0 * glow + 12.0 * x,
        36.0 + 81.0 * bloom + 70.0 * glow + 7.0 * x,
        61.0 + 40.0 * bloom + 56.0 * glow + 10.0 * x,
    )
    image = np.clip(np.stack(channels, axis=-1), 0, 255).astype(np.uint8)
    return Image.fromarray(image)


def draw_environment(image: Image.Image, phase: float, target_scale: int) -> None:
    w, h = image.size
    draw = ImageDraw.Draw(image)

    def p(x: float, y: float) -> tuple[int, int]:
        return round((x - phase) * w), round(y * h)

    draw.ellipse([p(0.275, 0.410), p(0.325, 0.481)], fill="#f8cc99")
    ridge_colors = ("#53495d", "#403c53", "#29364a")
    levels = ((0.55, 0.031, 0.012), (0.60, 0.045, 0.018), (0.66, 0.042, 0.015))
    for color, (base, large, fine) in zip(ridge_colors, levels, strict=True):
        ridge = [
            p(i / 120, base + large * math.sin(i * 0.095) + fine * math.sin(i * 0.31))
            for i in range(-6, 130)
        ]
        draw.polygon(ridge + [p(1.08, 1.0), p(-0.08, 1.0)], fill=color)

    random_source = random.Random(3019)
    for index in range(29):
        center = index / 29.0 + random_source.uniform(-0.012, 0.012)
        base = 0.67 + random_source.uniform(-0.035, 0.035)
        elevation = random_source.uniform(0.015, 0.105)
        span = random_source.uniform(0.010, 0.030)
        draw.rectangle([p(center - span, base - elevation), p(center + span, 0.83)],
                       fill=("#263043", "#302e46", "#36364a")[index % 3])
        for window_index in range(3):
            cell = base - elevation + 0.007 + window_index * 0.013
            draw.line(
                [p(center - span * 0.5, cell), p(center + span * 0.35, cell)],
                fill=("#593f54", "#d29171", "#946d63")[(index + window_index) % 3],
                width=max(1, target_scale),
            )

    # Cables and railings create controlled subpixel edges during the pan.
    for line in range(3):
        draw.line(
            [p(i / 48, 0.68 + line * 0.012 + 0.02 * math.sin(i * math.pi / 48))
             for i in range(-2, 52)],
            fill="#a08173",
            width=max(1, target_scale - line),
        )
    for bar in range(11):
        x = bar * 0.105
        draw.line([p(x, 0.64), p(x + 0.025, 0.8)], fill="#192236", width=2 * target_scale)


def draw_character(image: Image.Image, target_scale: int) -> None:
    w, h = image.size
    draw = ImageDraw.Draw(image)

    def p(pair: tuple[float, float]) -> tuple[int, int]:
        return round(pair[0] * w), round(pair[1] * h)

    def polygon(points: list[tuple[float, float]], fill: str, outline: str = "#242338") -> None:
        draw.polygon([p(point) for point in points], fill=fill, outline=outline, width=target_scale)

    polygon([
        (0.54, 0.82), (0.58, 0.67), (0.64, 0.62), (0.67, 0.55),
        (0.71, 0.53), (0.77, 0.60), (0.84, 0.64), (0.91, 0.84),
    ], "#456577")
    polygon([(0.67, 0.54), (0.66, 0.66), (0.71, 0.70), (0.76, 0.63), (0.74, 0.54)], "#bf8591")
    polygon([
        (0.59, 0.48), (0.60, 0.31), (0.63, 0.24), (0.70, 0.20), (0.78, 0.25),
        (0.83, 0.39), (0.82, 0.53), (0.85, 0.65), (0.74, 0.62), (0.64, 0.58),
    ], "#313248")
    polygon([
        (0.631, 0.364), (0.657, 0.32), (0.729, 0.30), (0.769, 0.349), (0.777, 0.42),
        (0.760, 0.51), (0.733, 0.565), (0.698, 0.573), (0.674, 0.55),
        (0.640, 0.492), (0.632, 0.445),
    ], "#e9a89e")
    polygon([
        (0.609, 0.35), (0.636, 0.268), (0.688, 0.23), (0.744, 0.238),
        (0.805, 0.292), (0.829, 0.391), (0.795, 0.49), (0.774, 0.539),
        (0.780, 0.431), (0.741, 0.366), (0.718, 0.317), (0.689, 0.377),
        (0.652, 0.389), (0.641, 0.487), (0.61, 0.512),
    ], "#40405c")
    for index, color in enumerate(("#ad7487", "#806881", "#68637a", "#69546f",
                                   "#a38288", "#766079", "#564966", "#625873")):
        y = 0.243 + index * 0.009
        points = [(0.680 - index * 0.005, y), (0.724, y + 0.002),
                  (0.768 + index * 0.003, y + 0.040),
                  (0.803 + index * 0.003, y + 0.130),
                  (0.803 - index * 0.004, y + 0.213)]
        draw.line([p(point) for point in points], fill=color, width=max(1, target_scale - index % 2))

    for x in (0.668, 0.727):
        draw.arc([p((x - 0.010, 0.431)), p((x + 0.022, 0.475))], 183, 351,
                 fill="#432c43", width=2 * target_scale)
        draw.ellipse([p((x + 0.003, 0.446)), p((x + 0.015, 0.467))], fill="#495075")
        draw.ellipse([p((x + 0.004, 0.448)), p((x + 0.009, 0.455))], fill="#fbceb7")
    draw.line([p((0.701, 0.528)), p((0.722, 0.526))], fill="#a55971", width=target_scale)
    draw.line([p((0.671, 0.639)), p((0.708, 0.700)), p((0.766, 0.632))],
              fill="#bdb8a1", width=3 * target_scale)
    polygon([(0.700, 0.697), (0.719, 0.683), (0.740, 0.721), (0.720, 0.739)], "#be967d")


def rectangle_pixels(rect: Rect, size: tuple[int, int]) -> tuple[int, int, int, int]:
    w, h = size
    left, top, right, bottom = rect
    return round(left * w), round(top * h), round(right * w), round(bottom * h)


def draw_ui(
    image: Image.Image, scene: Scene, target_scale: int, fonts: tuple[Path, Path]
) -> Image.Image:
    w, h = image.size
    layer = Image.new("RGBA", image.size)
    draw = ImageDraw.Draw(layer)

    def p(x: float, y: float) -> tuple[int, int]:
        return round(x * w), round(y * h)

    def label(text: str, x: float, y: float, px_at_source: int, language: int, fill: str) -> None:
        if scene.bitmap_text:
            # Rasterize monochrome glyphs once at source resolution, as an old
            # engine bitmap font would. The 2× reference preserves that grid.
            mask = Image.new("1", (scene.width, scene.height))
            native = ImageDraw.Draw(mask)
            native.fontmode = "1"
            font = ImageFont.truetype(fonts[language], px_at_source)
            native.text((round(x * scene.width), round(y * scene.height)),
                        text, font=font, fill=1, anchor="lt")
            layer.paste(fill, (0, 0, w, h), mask.resize((w, h), Image.Resampling.NEAREST))
        else:
            font = ImageFont.truetype(fonts[language], px_at_source * target_scale)
            draw.text(p(x, y), text, font=font, fill=fill, anchor="lt")

    if scene.nvl:
        box = (0.060, 0.080, 0.940, 0.913)
        draw.rounded_rectangle(rectangle_pixels(box, image.size), radius=6 * target_scale,
                               fill=(18, 22, 38, 212), outline="#aa7b78", width=target_scale)
        label("傍晚的观测站", 0.12, 0.132, 18, 0, "#ffc4a4")
        for row, (text, language) in enumerate((
            ("まだ明るい。窓際で、ゆっくり息をついた。", 1),
            ("观测仪放在窗边。云层底部还有一点薄薄的橘色。", 0),
            ("パネルの文字は小さく、濁点だけが妙に目立っていた。", 1),
            ("街对面有一辆车驶过，玻璃上的倒影轻轻一晃。", 0),
            ("「もう帰る？」　「もう少し、ここにいる。」", 1),
            ("如果想起这天，我想我会记得最后一次转身。", 0),
        )):
            label(text, 0.12, 0.223 + row * 0.079, 13 if row < 3 else 11, language, "#e8ded9")
        label("23:51  •  观察记录", 0.12, 0.806, 10, 0, "#c89aa2")
    else:
        draw.rounded_rectangle(rectangle_pixels(scene.dialogue, image.size), radius=7 * target_scale,
                               fill=(18, 22, 38, 214), outline="#a77c7c", width=target_scale)
        draw.line([p(0.075, 0.791), p(0.91, 0.791)], fill="#5d5064", width=target_scale)
        label("林", 0.075, 0.752, 14, 0, "#f3b196")
        label("「もう少し……遠くの灯が見える？」", 0.075, 0.811, 12, 1, "#eee5e0")
        if scene.reveal > 1:
            label("“再等一下……能看清东北方向的灯吗？”", 0.075, 0.865, 11, 0, "#f6dcd0")
        label("记录　快进　设定", 0.753, 0.914, 9, 0, "#bfb0bf")
        if scene.choice:
            choice_area = (0.163, 0.422, 0.496, 0.600)
            draw.rounded_rectangle(rectangle_pixels(choice_area, image.size),
                                   radius=4 * target_scale, fill=(20, 27, 42, 234),
                                   outline="#c79586", width=target_scale)
            label("去窗边确认", 0.197, 0.452, 12, 0, "#f7c6ab")
            label("等待天色再暗一点", 0.197, 0.524, 11, 0, "#eadde0")
    result = Image.alpha_composite(image.convert("RGBA"), layer).convert("RGB")
    if scene.opacity < 1.0:
        result = Image.blend(Image.new("RGB", image.size), result, scene.opacity)
    return result


def render(scene: Scene, fonts: tuple[Path, Path], extra_samples: int = 1) -> Image.Image:
    target_scale = 2 * extra_samples
    width, height = scene.width * target_scale, scene.height * target_scale
    phase = scene.movement / scene.width
    image = draw_sky(width, height, phase)
    draw_environment(image, phase, target_scale)
    draw_character(image, target_scale)
    image = draw_ui(image, scene, target_scale, fonts)
    if extra_samples > 1:
        image = image.resize((scene.width * 2, scene.height * 2), Image.Resampling.BOX)
    return image
