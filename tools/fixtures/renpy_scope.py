"""Check the genuine SDL game's 4:3 canvas, inner picture, outer commands and physical hits."""
from ctypes import wintypes as W
import json
from pathlib import Path
import subprocess

import numpy as np
from PIL import Image, ImageFilter

from fixture_input import picture_point, press_game_key, projected_mouse_sequence
from run_fixture import output_geometry, wait_for


def raster(path):
    with Image.open(path) as original:
        return np.asarray(original.convert("RGB").resize((1024, 768), Image.Resampling.BOX)).astype(np.int16)


def coverage(a, b, c, d, rect):
    x1, y1, x2, y2 = rect
    baseline = np.abs(a[y1:y2, x1:x2] - b[y1:y2, x1:x2]).max(axis=2) >= 32
    recorded = np.abs(c[y1:y2, x1:x2] - d[y1:y2, x1:x2]).max(axis=2) >= 32
    def nearby(mask):
        bits = Image.fromarray(mask.astype(np.uint8) * 255)
        return np.asarray(bits.filter(ImageFilter.MaxFilter(5))) > 0

    n, m = int(baseline.sum()), int(recorded.sum())
    if min(n, m) < 45:
        raise AssertionError(f"The layer was missing within bounds {rect}: {n} / {m}")
    recall = np.count_nonzero(baseline & nearby(recorded)) / n
    precision = np.count_nonzero(recorded & nearby(baseline)) / m
    if min(recall, precision) < 0.94:
        raise AssertionError(f"Artwork or interface moved within {rect}: {recall:.3f} / {precision:.3f}")
    return dict(bounds=rect, engine_pixels=n, player_pixels=m, recall=recall, precision=precision)


def check_composition(folder, detail, source, capture_command, scene, report):
    events = Path(detail["events"])
    project = Path(detail["work"]).resolve(strict=True)
    def key_and_event(key, kind, mode):
        offset = len(scene["input_events"](events, "renpy"))
        press_game_key(source, key)
        return wait_for(lambda: next((r for r in scene["input_events"](events, "renpy")[offset:]
                        if r["event"] == kind and r["mode"] == mode), None), kind, 3)

    report["scope"] = geometry = {"logical_size": [1024, 768], "picture_rows": [96, 672]}
    captured = list(scene["property_rect"](int(capture_command[1]), "Src"))
    if captured != report["original_client"] or report["engine_ready"].get("artwork") != [0, 96, 1024, 672]:
        raise AssertionError("The outer rows of the authored scene were lost")
    geometry["captured_client"] = captured
    stages = []
    for index, mode in enumerate((0, 1, 2, 0, 1, 2)):
        if index:
            key_and_event(0x71, "scope-layer", mode)
        event = key_and_event(0x73, "scope-sampled", mode)
        original = (project / event["image"]).resolve(strict=True)
        if original.parent != project or original.name != f"scope-{mode}.png" or not event["saved"]:
            raise ValueError("The original game's screenshot is missing")
        dest = folder / f"scope-{index}-{mode}"
        dest.mkdir()
        saved = json.loads(subprocess.check_output([*capture_command, "--save-fixture"], cwd=dest, timeout=8,
                                                   creationflags=subprocess.CREATE_NO_WINDOW))
        if saved["status"] != "pass":
            raise AssertionError("The independent presentation could not be captured")
        pair = raster(original), raster(dest / "scene.bmp")
        # Preserve both renderings of each transition for inspection, including
        # the return to the artwork after the command strip has disappeared.
        Image.fromarray(pair[0].astype(np.uint8)).save(dest / "game.png")
        for frame in pair:
            for x, y, rgb in ((163, 97, [91, 199, 170]), (795, 670, [237, 170, 102]),
                              (400, 80, [3, 4, 8]), (600, 683, [3, 4, 8])):
                if np.abs(frame[y, x] - np.array(rgb)).max() > 30:
                    raise AssertionError(f"Game-picture edge at {(x, y)} became {frame[y,x].tolist()}")
        stages.append(pair)
    geometry["overlay_text"] = {
        label: coverage(stages[0][0], stages[1][0], stages[0][1], stages[1][1], region)
        for label, region in (("left_vertical", [0, 98, 125, 580]), ("right_vertical", [875, 102, 1024, 602]),
                              ("last_line", [277, 608, 812, 672]))
    }
    geometry["outer_interface"] = {
        label: coverage(stages[1][0], stages[2][0], stages[1][1], stages[2][1], region)
        for label, region in (("top", [32, 2, 244, 82]), ("bottom_center", [404, 682, 620, 766]),
                              ("bottom_right", [787, 682, 1023, 766]))
    }
    for before, after in ((0, 3), (1, 4), (2, 5)):
        for frame in (0, 1):
            delta = np.abs(stages[before][frame][5:-5, 5:-5] - stages[after][frame][5:-5, 5:-5])
            if (delta.max(axis=2) >= 32).any():
                raise AssertionError(f"Returning to layout {before} left a stale command or text")
    geometry["round_trip"] = [0, 1, 2, 0, 1, 2]


def check_orders(source, client, events, scene, report, output=None):
    left, top, right, bottom = client
    report["scope"]["orders"] = hits = []
    for order, x, y in ((1, 136, 36), (5, 512, 729), (9, 905, 729)):
        size = right - left, bottom - top
        native = round(x * size[0] / 1024), round(y * size[1] / 768)
        screen = picture_point(native, size, output_geometry(output)) if output else (left + native[0], top + native[1])
        offset = len(scene["input_events"](events, "renpy"))
        if output:
            projected_mouse_sequence(source, output, screen, ((2, 0), (4, 0)))
        else:
            scene["physical_mouse_sequence"](W.POINT(*screen), source, None, ((2, 0), (4, 0)))
        def read():
            new = scene["input_events"](events, "renpy")[offset:]
            handled = next((row for row in new if row["event"] == "scope-order"), None)
            down = next((row for row in new if row["event"] == "mouse-down" and row["button"] == 1), None)
            return (handled, down) if handled and down else None
        handled, down = wait_for(read, "SDL game accepted an order in an outer band", 2)
        if handled["order"] != order or max(abs(down["x"] - x), abs(down["y"] - y)) > 1.5:
            raise AssertionError(f"The game received the wrong band command: {handled} / {down}")
        hits.append(dict(order=order, requested=[x, y], game=[down["x"], down["y"]], physical=screen))
