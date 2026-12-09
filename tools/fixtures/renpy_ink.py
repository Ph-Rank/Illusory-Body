"""Compare the engine's own rendered glyphs to the installed player's output over the same art."""
import json
from pathlib import Path
import subprocess

import numpy as np
from PIL import Image, ImageFilter


def raster(path):
    with Image.open(path) as original:
        return np.asarray(original.convert("RGB").resize((800, 600), Image.Resampling.BOX)).astype(np.int16)


def changed(first, second):
    mask = np.abs(first - second).max(axis=2) >= 24
    mask[:10, :] = mask[-10:, :] = False
    mask[:, :10] = mask[:, -10:] = False
    return mask


def compare_ink(base, page, orientation):
    source = changed(base[0], page[0])
    picture = changed(base[1], page[1])
    def dilate(mask):
        return np.asarray(Image.fromarray(mask.astype("uint8") * 255).filter(ImageFilter.MaxFilter(5))) != 0

    src_count, dst_count = int(source.sum()), int(picture.sum())
    if min(src_count, dst_count) < 100:
        raise AssertionError(f"The {orientation} layer produces too little visible ink: {src_count}, {dst_count}")
    coverage = int((source & dilate(picture)).sum()) / src_count
    precision = int((picture & dilate(source)).sum()) / dst_count
    bands = [int(b.sum()) for b in np.array_split(source, 3, 0 if orientation == "horizontal" else 1)]
    if min(bands) < 25 or min(coverage, precision) < 0.90:
        raise AssertionError(f"{orientation} lost or displaced the engine's ink: bands={bands}, recall={coverage}, precision={precision}")
    return {"source_changed_pixels": src_count, "output_changed_pixels": dst_count, "source_covered": coverage,
            "output_near_source": precision, "source_ink_per_third": bands, "tolerance_game_pixels": 2}


def inspect_layers(root, detail, source, command, press_key, wait_for, read_events):
    game_dir = Path(detail["work"])
    events = Path(detail["events"])
    def act(key, kind, **expected):
        before = len(read_events(events, "renpy"))
        press_key(source, key)
        return wait_for(lambda: next((row for row in read_events(events, "renpy")[before:] if row["event"] == kind
                                     and all(row.get(k) == v for k, v in expected.items())), None), kind, 3)

    def capture(mode, ruby=True):
        captured = act(0x73, "ink-sampled", mode=mode, ruby=ruby, saved=True)
        original = (game_dir / captured["image"]).resolve(strict=True)
        if original.parent != game_dir.resolve() or original.suffix != ".png":
            raise RuntimeError("Unexpected game-rendered image path")
        out = root / f"ink-{mode}-{int(ruby)}"
        out.mkdir()
        recorded = json.loads(subprocess.check_output([*command, "--save-fixture"], cwd=out, timeout=8,
                                                       creationflags=subprocess.CREATE_NO_WINDOW))
        if recorded["status"] != "pass":
            raise AssertionError("The installed player did not present the authored artwork")
        return raster(original), raster(out / "scene.bmp")

    act(0x71, "ink-layer", mode=1)
    art = capture(1)
    act(0x71, "ink-layer", mode=2)
    horizontal = capture(2)
    act(0x71, "ink-layer", mode=3)
    vertical = capture(3)
    act(0x72, "ink-ruby", visible=False)
    no_ruby = capture(3, False)
    act(0x72, "ink-ruby", visible=True)
    act(0x71, "ink-layer", mode=0)
    return {"horizontal": compare_ink(art, horizontal, "horizontal"),
            "vertical": compare_ink(art, vertical, "vertical"),
            "furigana": compare_ink(no_ruby, vertical, "furigana")}
