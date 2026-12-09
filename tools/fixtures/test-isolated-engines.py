"""Exercise authored engine scenes through the installed player's normal foreground workflow."""
import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import time

import psutil
from PIL import Image, ImageColor

ROOT = Path(__file__).resolve().parents[2]
SCRIPTS = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT / "tools/StreamProbe"))
from fixture_input import absolute_game_pointer, picture_point, press_game_key, projected_mouse_sequence
from isolated_player_probe import (click_reading_picture, close_window, presentation, registered_location,
                                   inspect_projected_view, start_foreground_fixture, start_player)
from run_fixture import bind, foreground_window, output_geometry, set_thread_dpi, wait_for
from uu_aligned_probe import bounds, native_cursor, pixel_client

scene = runpy.run_path(str(SCRIPTS / "test-capture.py"))
BACKENDS = {
    "onscripter-x86": ("onscripter", "onscripter-sdk/ogapee-x86-20230825-dccf8fa7/onscripter-20230825/Release/ONScripter.exe"),
    "onscripter-x64": ("onscripter", "onscripter-sdk/ogapee-clean-20230825/onscripter-20230825/x64/Release/ONScripter.exe"),
    "axmol-gl": ("axmol", "axmol-sdk/portable-native-gl/bin/VnAxmolFixture/Release/VnAxmolFixture.exe"),
    "axmol-angle": ("axmol", "axmol-sdk/portable-angle/bin/VnAxmolFixture/Release/VnAxmolFixture.exe"),
}
RPG = {"mv-canvas", "mv-webgl", "easyrpg-x86", "easyrpg-x64"}

is_hung = bind("IsHungAppWindow", W.BOOL, W.HWND)
get_menu = bind("GetMenu", W.HMENU, W.HWND)
menu_items = bind("GetMenuItemCount", C.c_int, W.HMENU)
get_property = bind("GetPropW", W.HANDLE, W.HWND, W.LPCWSTR)
try:
    ghost_for = bind("GhostWindowFromHungWindow", W.HWND, W.HWND)
except AttributeError:
    ghost_for = None


def launch(name):
    if name in RPG:
        engine, mode = name.split("-")
        if engine == "mv":
            fixture = runpy.run_path(str(SCRIPTS / "run-rpgmaker-mv.py"))
            _, detail = fixture["launch"](fixture["prepare"](), mode, foreground=True, native_frame=True)
            kind = "Chrome_WidgetWin_1"
        else:
            fixture = runpy.run_path(str(SCRIPTS / "run-easyrpg.py"))
            _, detail = fixture["launch"](mode)
            kind = "SDL_app"
        game = psutil.Process(detail["pid"])
        image = Path(detail["executable"]).resolve(strict=True)
        if not image.is_relative_to(ROOT / "work") or Path(game.exe()) != image:
            raise RuntimeError("The RPG process differs from the prepared original scene")
        return engine, game, detail, kind, detail["caption"]
    engine, binary = BACKENDS.get(name, ("renpy" if name == "renpy-scope" else name, None))
    launcher, class_name, title = scene["REAL_ENGINES"][engine]
    script = SCRIPTS / launcher
    if binary:
        _, detail = runpy.run_path(str(script))["launch"](ROOT / "work" / binary)
    elif engine in ("suika3", "nscripter"):
        _, detail = runpy.run_path(str(script))["launch"]()
    else:
        cmd = [sys.executable, "-B", str(script), "--duration", "60"]
        if engine in scene["GODOT_DRIVERS"]:
            cmd.extend(["--driver", engine.removeprefix("godot-"), "--motion"])
        if engine == "tyrano":
            cmd.append("--native-frame")
        if name == "renpy-scope":
            cmd.extend(["--layout", "scope"])
        detail = json.loads(subprocess.check_output(cmd, cwd=ROOT, timeout=15, creationflags=subprocess.CREATE_NO_WINDOW,
                                                    env=dict(os.environ, VN_FIXTURE_LOG_MOTION="1")))
    image = Path(detail["executable"]).resolve(strict=True)
    game = psutil.Process(detail["pid"])
    if not image.is_relative_to(ROOT / "work") or Path(game.exe()) != image:
        raise RuntimeError("The launched process does not match this fixture's executable")
    return engine, game, detail, class_name, title


def easy_choices(root, source, cmd, report):
    palette = runpy.run_path(str(SCRIPTS / "run-easyrpg.py"))["PALETTE"]
    report["choices"] = []
    for choice in range(4):
        if choice:
            time.sleep(1.1)  # The original RPG2k event reopens its message window.
            for _ in range(choice - 1):
                press_game_key(source, 0x28)
            press_game_key(source, 0x0D)
        capture = root / f"rpg-choice-{choice}"
        capture.mkdir()
        packed = json.loads(subprocess.check_output([*cmd, "--save-fixture"], cwd=capture, timeout=8,
                                                     creationflags=subprocess.CREATE_NO_WINDOW))
        with Image.open(capture / "scene.bmp") as bmp:
            width, height = bmp.size
            # Top left inside the picture is a solid color chosen by the original LCF branch.
            color = bmp.convert("RGB").getpixel((round(width * 0.1), round(height * 0.1)))
        expected = ImageColor.getrgb(palette[choice])
        report["choices"].append({"choice": choice, "rgb": color, "expected_rgb": expected, "frame": packed})
        if max(abs(a - b) for a, b in zip(color, expected)) > 3:
            raise AssertionError(f"EasyRPG did not display the expected branch {choice}")


def mv_choices(source, game, detail, layout, report, projected=None):
    records = runpy.run_path(str(SCRIPTS / "run-rpgmaker-mv.py"))["events"]
    position = runpy.run_path(str(SCRIPTS / "test-rpgmaker-mv-detached.py"))["scene_position"]
    events = Path(detail["events"])
    viewport = scene["inspect_browser_client"](source, game.pid)
    report["viewport"] = viewport
    report["choices"] = []
    for index in (1, 2, 3, 4):
        choice = wait_for(lambda: next((row for row in records(events) if row["event"] == "choices-open"
                                       and row["sequence"] == index), None), f"MV choice window {index}", 4)
        before = len(records(events))
        x, y = choice["targets"][index - 1] if index < 4 else (60, 350)
        native = tuple(map(round, position(layout, viewport["raw_child_client"], x, y)))
        screen = native
        if projected:
            left, top, right, bottom = report["pointer"]["content"]
            screen = picture_point((native[0] - left, native[1] - top), (right - left, bottom - top), report["picture"])
        clicks = 1 if index in (1, 4) else 2
        commands = ((8, 0), (16, 0)) if index == 4 else ((2, 0), (4, 0))
        for _ in range(clicks):
            if projected:
                projected_mouse_sequence(source, projected, screen, commands)
            else:
                scene["physical_mouse_sequence"](W.POINT(*screen), source, viewport["hwnd"], commands)
            time.sleep(0.15)
        selected = wait_for(lambda: next((row for row in records(events)[before:] if row["event"] == "branch"), None),
                            f"MV interpreter branch {index}", 3)
        down = [row for row in records(events)[before:] if row["event"] == "mousedown" and row["trusted"]
                and row["button"] == (2 if index == 4 else 0)]
        report["choices"].append({"branch": selected, "target": [x, y], "physical": screen, "received": down})
        if selected["branch"] != index or len(down) != clicks or any(abs(row["x"] - x) > 1 or abs(row["y"] - y) > 1 for row in down):
            raise AssertionError("The MV interpreter or its trusted mouse coordinates diverged from the physical input")


def nscripter_menu(worker, source, output, report):
    native_menu = get_menu(source)
    if not native_menu or menu_items(native_menu) < 1:
        raise AssertionError("The official NScripter fixture lost its native menu")
    thread = scene["pid_of"](source, None)

    def flags():
        gui = scene["GuiThreadInfo"]()
        gui.size = C.sizeof(gui)
        if not scene["gui_thread_info"](thread, C.byref(gui)):
            raise C.WinError(C.get_last_error())
        return gui.flags & 0x1c

    press_game_key(source, 0x79)  # F10 selects the original window's native menu.
    try:
        before = wait_for(flags, "NScripter entered its native menu loop", 2)
        wait_for(lambda: not presentation(worker, source, (1,)), "native menu exposed", 2)
    finally:
        if foreground_window() == source and flags():
            press_game_key(source, 0x1b)
    wait_for(lambda: not flags() and presentation(worker, source, (1,)) == output, "original reading window resumed", 3)
    report["native_menu"] = {"top_level_items": menu_items(native_menu), "activation_flags": before,
                             "same_presentation_after_escape": True}


def exercise(name, root, report, projected=False, hover_handoff=False):
    runtime = registered_location()
    ui, home, worker, panel = start_player(runtime)
    game = None
    source = 0
    try:
        engine, game, detail, class_name, title = launch(name)
        image = Path(detail["executable"])
        events = Path(detail["events"]) if "events" in detail else None
        report.update(player=str(runtime), game=detail, fixture_pid=game.pid,
                      player_sha256=hashlib.sha256((runtime / "VnUpscaler.exe").read_bytes()).hexdigest())
        source = scene["await_window"](game.pid, lambda w: w["visible"] and w["class"] == class_name
                                      and w["title"] == title, 15)["hwnd"]
        if engine == "mv":
            records = runpy.run_path(str(SCRIPTS / "run-rpgmaker-mv.py"))["events"]
            ready = wait_for(lambda: next((row for row in records(events) if row["event"] == "ready"), None), "MV graphics", 10)
            if ready["mode"] != name.removeprefix("mv-") or ready["logical"] != [800, 600]:
                raise AssertionError("MV selected a different drawing backend or logical extent")
        elif engine == "easyrpg":
            log = Path(detail["work"]) / "stderr.txt"
            wait_for(lambda: log.is_file() and "Loaded Map Map0001.emu" in log.read_text(encoding="utf-8", errors="replace"), "EasyRPG map", 8)
            ready = {"logical": [320, 240], "architecture": detail["architecture"]}
        else:
            ready = scene["fixture_ready"](events, engine)
        report["engine_ready"] = ready
        if engine in scene["GODOT_DRIVERS"] and ready.get("driver") != scene["GODOT_DRIVERS"][engine]:
            raise AssertionError("Godot did not start the requested graphics backend")
        if engine == "axmol":
            report["backend"] = Path(detail["backend"]).read_text(encoding="utf-8").splitlines()
        initial, outer = list(pixel_client(source)), list(bounds(source))
        report.update(original_client=initial, original_frame=outer, window_class=class_name,
                      has_sdl_window_data=bool(get_property(source,"SDL_WindowData")))
        observed = time.monotonic()
        source_states = report["source_states"] = []

        def picture():
            candidate = presentation(worker, source, (1,))
            flags = {"foreground": foreground_window() == source, "hung_hint": bool(is_hung(source)),
                     "has_ghost": bool(ghost_for(source)) if ghost_for else None, "presented": bool(candidate)}
            if not source_states or source_states[-1]["state"] != flags:
                source_states.append({"seconds": round(time.monotonic() - observed, 3), "state": flags})
            return candidate

        picture()
        start_foreground_fixture(ui, home, panel, game, source)
        output = wait_for(picture, "registered player picture", 9)
        report["picture"] = output_geometry(output)
        sampler = ROOT / "artifacts/stream-probe/OutputCapture.exe"
        cmd = [str(sampler), str(output), str(runtime / "VnUpscaler.exe"), str(image), str(game.pid)]
        def pixels():
            return json.loads(subprocess.check_output(cmd, cwd=root, timeout=8, creationflags=subprocess.CREATE_NO_WINDOW))
        report["first_frame"] = pixels()
        def select_input_view(content=None):
            if projected:
                report["pointer"] = inspect_projected_view(output, source, content)
                return output
            return click_reading_picture(worker, source, output, scene, report, content)

        if name == "renpy-scope":
            from renpy_scope import check_composition, check_orders
            check_composition(root, detail, source, cmd, scene, report)
            select_input_view()
            check_orders(source, initial, events, scene, report, output if projected else None)
            if list(bounds(source)) != outer or list(pixel_client(source)) != initial:
                raise AssertionError("The game's widescreen layout or its original window changed")
            return
        if engine == "nscripter":
            captured = list(scene["property_rect"](output, "Src"))
            if captured != initial:
                raise AssertionError(f"The Windows menu or a game row entered the NScripter crop: {captured} vs {initial}")
            nscripter_menu(worker, source, output, report)
        selected_content = None
        if engine in ("mv", "tyrano"):
            viewport = scene["inspect_browser_client"](source, game.pid)
            report["viewport"] = viewport
            selected_content = viewport["child_client"]
            capture = scene["property_rect"](output, "Src")
            report["captured_content"] = list(capture)
            if tuple(selected_content) != capture:
                raise AssertionError(f"The enhanced frame includes browser chrome or loses content: {capture} vs {selected_content}")
        elif engine == "suika3":
            selected_content = list(pixel_client(scene["suika_renderer"](source, game.pid)))
        if engine == "easyrpg":
            if projected:
                select_input_view()
            easy_choices(root, source, cmd, report)
            if list(bounds(source)) != outer or list(pixel_client(source)) != initial:
                raise AssertionError("EasyRPG's original window changed")
            close_window(game, source)
            report["recorded_buttons"] = runpy.run_path(str(SCRIPTS / "test-easyrpg-detached.py"))["input_bursts"](Path(detail["input"]))
            if report["recorded_buttons"] != ["DECISION", "DOWN", "DECISION", "DOWN", "DOWN", "DECISION"]:
                raise AssertionError("The EasyRPG input recording did not match the physical sequence")
            return
        if engine == "renpy":
            from renpy_ink import inspect_layers
            report["ink_over_art"] = inspect_layers(root, detail, source, cmd, press_game_key, wait_for, scene["input_events"])
            press_game_key(source, 0x70)
            wait_for(lambda: any(row["event"] == "toggle-nvl" for row in scene["input_events"](events, engine)),
                     "Ren'Py switching to full-page text", 2)
            report["full_page"] = pixels()
            if report["full_page"]["sample_hash"] == report["first_frame"]["sample_hash"]:
                raise AssertionError("Full-page text did not change the sampled game picture")
        pointer = select_input_view(selected_content)
        if engine == "mv":
            mv_choices(source, game, detail, ready, report, output if projected else None)
            if list(bounds(source)) != outer or list(pixel_client(source)) != initial:
                raise AssertionError("The MV game window changed during the session")
            return
        canvas = None
        content = initial
        if engine == "tyrano":
            content = report["viewport"]["raw_child_client"]
        elif engine == "suika3":
            canvas = scene["suika_renderer"](source, game.pid)
            content = list(pixel_client(canvas))
        dest = report["picture"] if projected else initial
        crop = list(scene["property_rect"](output, "Src")) if projected else initial
        targets = scene["target_points"](crop, dest, content)
        handoffs = list(targets.values()) if hover_handoff else []
        if handoffs:
            report["interrupted_hover"] = []

        def dispatch(point, actions):
            if handoffs:
                # Begin a hover over the next control. As soon as it is being
                # delivered at the original pixel, press a different control.
                previous = handoffs[(handoffs.index(point) + 1) % len(handoffs)]
                original = picture_point((previous[0]-dest[0], previous[1]-dest[1]),
                                         (dest[2]-dest[0], dest[3]-dest[1]), crop)
                absolute_game_pointer(source, *previous, surface=pointer)
                deadline = time.monotonic() + .5
                while tuple(native_cursor() or ()) != original:
                    if time.monotonic() >= deadline or foreground_window() != source:
                        raise RuntimeError("Did not observe the scoped native hover handoff")
                    time.sleep(.002)
                report["interrupted_hover"].append({"hover": previous, "native": original, "press": point})
            projected_mouse_sequence(source, pointer, point, actions)

        report["mouse"] = scene["replay_clicks"](pointer, source, events, engine, targets, not projected, canvas,
                                                   dispatch=dispatch if projected else None)
        if not all(row["expected_target"] == row["activated_target"] for row in report["mouse"]["probes"]):
            raise AssertionError("Engine actions did not match the three physical click locations")
        if list(bounds(source)) != outer or list(pixel_client(source)) != initial:
            raise AssertionError("Original game geometry changed during the session")
    finally:
        try:
            if game and source and game.is_running():
                try:
                    close_window(game, source)
                except psutil.TimeoutExpired:
                    # Some runtimes prompt on normal quit. This handle refers solely to our spawned scene.
                    game.terminate()
                    game.wait(5)
            elif game and game.is_running():
                game.terminate()
                game.wait(5)
        finally:
            if ui and home and ui.is_running():
                close_window(ui, home)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine", required=True, choices=sorted(set(scene["REAL_ENGINES"]) - {"onscripter", "axmol"} | BACKENDS.keys() | RPG | {"renpy-scope"}))
    parser.add_argument("--projected", action="store_true", help="Click the normal enlarged picture without switching views")
    parser.add_argument("--hover-handoff", action="store_true", help="Start each press during a mapped hover in the Axmol fixture")
    args = parser.parse_args()
    if args.hover_handoff and (not args.projected or args.engine not in ("axmol-gl", "axmol-angle")):
        parser.error("--hover-handoff requires an Axmol fixture using the enlarged picture")
    set_thread_dpi(-4)
    folder = Path(tempfile.mkdtemp(prefix=f"registered-{args.engine}-", dir=ROOT / "work/fixtures"))
    report = {"status": "failed", "engine": args.engine, "projected_requested": args.projected}
    print(folder, flush=True)
    try:
        exercise(args.engine, folder, report, args.projected, args.hover_handoff)
        report["status"] = "pass"
    except Exception as exc:
        report["error"] = f"{type(exc).__name__}: {exc}"
        print(report["error"], file=sys.stderr)
    (folder / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    sys.exit(int(report["status"] != "pass"))
