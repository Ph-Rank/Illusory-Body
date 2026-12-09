"""Test the registered player's window, toolbar and native pointer using only our authored fixture."""
import argparse
import ctypes as C
from ctypes import wintypes as W
import json
from pathlib import Path
import runpy
import subprocess
import tempfile
import time
import uuid

import psutil
import numpy as np
from PIL import Image

from fixture_input import absolute_game_pointer, key_state, mouse_transition, press_game_key
from isolated_player_probe import (close_window, focus_fixture, from_point, get_dlg, inspect_pointer_view, presentation,
                                   registered_location, start_foreground_fixture, start_player)
from run_fixture import (PROJECT_ROOT, SCALER_CLASS, TITLE, artifact, bind, find_window, foreground_window, get_property,
                         is_visible, output_geometry, ready_event, set_thread_dpi, wait_for, window_pid)
from uu_aligned_probe import bounds, pixel_client, rows


scene = runpy.run_path(str(PROJECT_ROOT / "tools/fixtures/test-capture.py"))
corner_preference = C.WinDLL("dwmapi").DwmGetWindowAttribute
corner_preference.argtypes = (W.HWND, W.DWORD, C.c_void_p, W.DWORD)
corner_preference.restype = C.c_long
get_dpi = bind("GetDpiForWindow", W.UINT, W.HWND)
layer_attributes = bind("GetLayeredWindowAttributes", W.BOOL, W.HWND, C.POINTER(W.DWORD),
                        C.POINTER(C.c_ubyte), C.POINTER(W.DWORD))
system_parameter = bind("SystemParametersInfoW", W.BOOL, W.UINT, W.UINT, C.c_void_p, W.UINT)
TOOLBAR = "VN_Upscaler_PlayerToolbar"


class CursorInfo(C.Structure):
    _fields_ = [("size", W.DWORD), ("flags", W.DWORD), ("cursor", W.HANDLE), ("point", W.POINT)]


get_cursor_info = bind("GetCursorInfo", W.BOOL, C.POINTER(CursorInfo))


def run(root, fixture, report, hotkey=False, guard_toolbar=False):
    runtime = registered_location()
    game = ui = None
    source = home = 0
    restore_cursor = scene["cursor_position"]()
    last_cursor = None
    events = root / "game.jsonl"
    title = "VN Toolbar " + uuid.uuid4().hex[:10]
    try:
        ui, home, engine, panel = start_player(runtime)
        game = psutil.Popen([str(fixture), "--profile-caption", title, "--width", "640", "--height", "480",
                             "--x", "160", "--y", "165", "--log", str(events), "--duration", "65"], cwd=root)
        source = wait_for(lambda: ready_event(events, game.pid), "authored game")["hwnd"]
        initial = list(pixel_client(source))
        frame = list(bounds(source))
        report.update(initial_client=initial, initial_frame=frame, registered_runtime=str(runtime))
        def output(view):
            window = find_window(SCALER_CLASS, TITLE)
            return (window if window and window_pid(window) == engine.pid and is_visible(window) and
                    get_property(window, "VN.PresentationReady") == source and get_property(window, "VN.PlayerView") == view else None)

        if hotkey:
            bindings = get_property(panel, "VN.RegisteredShortcuts") or 0
            windowed_key, fullscreen_key = bindings & 0xffff, bindings >> 16
            if windowed_key not in (0x79, 0x76) or fullscreen_key not in (0x78, 0x75):
                raise RuntimeError("The owned player's global shortcuts were not both registered")
            focus_fixture(game, source)
            modifiers = (0x12, 0x10)
            press_game_key(source, fullscreen_key, modifiers)
            wait_for(lambda: output(2), "full screen from global shortcut", 8)
            press_game_key(source, fullscreen_key, modifiers)
            wait_for(lambda: not output(2), "stop from global shortcut", 5)
            press_game_key(source, windowed_key, modifiers)
            report["entry"] = dict(windowed=f"Alt+Shift+F{windowed_key-0x6f}", fullscreen=f"Alt+Shift+F{fullscreen_key-0x6f}")
        else:
            start_foreground_fixture(ui, home, panel, game, source)

        def bar(visible=True):
            toolbar = find_window(TOOLBAR, None)
            return (toolbar if toolbar and window_pid(toolbar) == engine.pid and
                    bool(is_visible(toolbar)) == visible else None)

        def move_on_output(x, y, allowed):
            nonlocal last_cursor
            point = W.POINT(x, y)
            if foreground_window() != source or from_point(point) not in allowed:
                raise RuntimeError("Pointer would leave the authored game or its verified presentation")
            if not scene["set_cursor"](x, y):
                raise RuntimeError("Test pointer positioning failed")
            last_cursor = (x, y)

        def button_click(toolbar, action, observe=None):
            def reachable():
                current = bar()
                if not current or window_pid(current) != engine.pid:
                    return None
                handle = get_dlg(current, action)
                if not handle or window_pid(handle) != engine.pid or not is_visible(handle):
                    return None
                x0, y0, x1, y1 = bounds(handle)
                point = W.POINT((x0 + x1) // 2, (y0 + y1) // 2)
                return (point, handle) if from_point(point) == handle else None
            if window_pid(toolbar) != engine.pid:
                raise RuntimeError("The toolbar changed before the action")
            point, handle = wait_for(reachable, f"reachable toolbar button {action}", 2)
            scene["physical_mouse_sequence"](point, source, handle, ((2, 0), (4, 0)), on_dispatched=observe)
            if foreground_window() != source:
                raise AssertionError("Toolbar took keyboard focus away from the game")

        def switch_pointer(previous, views, label):
            target = None
            def observed(start):
                nonlocal target
                while time.perf_counter() - start < 7:
                    target = presentation(engine, source, views)
                    if target:
                        report.setdefault("view_changes", {})[label] = dict(
                            ms=round(1000 * (time.perf_counter() - start), 2), same_window=target == previous)
                        return
                    time.sleep(0.005)
                raise RuntimeError(f"No visible presentation after {label}")
            button_click(wait_for(bar, "pinned toolbar", 2), 3, observed)
            return target

        def drag_picture(start, end, origin):
            nonlocal last_cursor
            moves = []
            report.setdefault("gestures", []).append({"from": start, "to": end, "observations": moves})
            if key_state(1) < 0:
                raise RuntimeError("The desktop mouse button is already pressed")
            move_on_output(*start, {origin})
            mouse_transition(2)
            try:
                for i in range(1, 9):
                    time.sleep(0.075)
                    x = start[0] + round((end[0] - start[0]) * i / 8)
                    y = start[1] + round((end[1] - start[1]) * i / 8)
                    hit = from_point(W.POINT(x, y))
                    if not hit or window_pid(hit) != engine.pid or foreground_window() != source:
                        raise RuntimeError("The drag left the original fixture's presentation")
                    move_on_output(x, y, {hit})
                    moves.append({"point": [x, y], "outer": list(bounds(canvas)), "picture": output_geometry(canvas)})
            finally:
                mouse_transition(4)
            moves.append({"released": list(bounds(canvas)), "picture": output_geometry(canvas)})

        canvas = wait_for(lambda: output(1), "windowed picture", 9)
        rect = output_geometry(canvas)
        if list(pixel_client(canvas)) != list(bounds(canvas)) or rect != list(pixel_client(canvas)):
            raise AssertionError("A non-client caption or frame occupies the game picture")
        preference = C.c_int()
        if corner_preference(canvas, 33, C.byref(preference), C.sizeof(preference)) != 0 or preference.value != 2:
            raise AssertionError("The output did not request Windows rounded corners")
        report.update(windowed=rect, corner_preference=preference.value, dpi=get_dpi(canvas))
        sampler = PROJECT_ROOT / "artifacts/stream-probe/OutputCapture.exe"
        report["window_pixels"] = json.loads(subprocess.check_output(
            [str(sampler), str(canvas), str(runtime / "VnUpscaler.exe"), str(fixture), "--save-fixture"],
            cwd=root, timeout=8, creationflags=subprocess.CREATE_NO_WINDOW))
        with Image.open(root / "scene.bmp") as frame_image:
            # Look inside the border as well: the curved outline must recede
            # toward every corner, and moving downward must expose more picture.
            opacity = frame_image.getchannel("A")
            w, h = frame_image.size
            inset = max(2, round(report["dpi"] / 96))
            curves = []
            for ox, oy, sx, sy in ((0, 0, 1, 1), (w - 1, 0, -1, 1),
                                   (w - 1, h - 1, -1, -1), (0, h - 1, 1, -1)):
                widths = [next((x for x in range(48) if opacity.getpixel((ox + sx * x, oy + sy * y)) >= 245),
                               None) for y in (inset, inset * 3)]
                if None in widths or not 1 <= widths[1] < widths[0] < 48:
                    raise AssertionError(f"Captured corner has no curved coverage: {widths}")
                curves.append(widths)
            report["opaque_pixel_from_corner_at_two_insets"] = curves
            frame_image.save(root / "window.png")
        press_game_key(source, 0x5D)  # The fixture opens an actual Win32 popup with the Menu key.
        try:
            wait_for(lambda: any(row["event"] == "native-menu-open" for row in rows(events, game.pid)), "game menu")
            wait_for(lambda: not is_visible(canvas) and not bar(), "game's native menu fully uncovered", 2)
            popup = find_window("#32768", None)
            if not popup or window_pid(popup) != game.pid or not is_visible(popup):
                raise AssertionError("The game did not own a visible native menu")
            popup_rect = bounds(popup)
            centre = W.POINT((popup_rect[0] + popup_rect[2]) // 2, (popup_rect[1] + popup_rect[3]) // 2)
            if from_point(centre) != popup:
                raise AssertionError("The game menu did not own the physical hit at its centre")
        finally:
            press_game_key(source, 0x1B)
        if wait_for(lambda: output(1), "return from the game menu", 3) != canvas:
            raise AssertionError("Closing a game menu restarted the rendering session")
        report["native_menu_uncovered_and_resumed"] = True
        x = (rect[0] + rect[2]) // 2
        # Read the registered window's actual composited opacity. Honour the
        # user's animation and contrast preferences without changing either.
        class HighContrast(C.Structure):
            _fields_ = [("size", W.DWORD), ("flags", W.DWORD), ("scheme", W.LPWSTR)]
        contrast = HighContrast(size=C.sizeof(HighContrast))
        animation, reduce_overlay = W.BOOL(), W.BOOL()
        system_parameter(0x42, contrast.size, C.byref(contrast), 0)
        system_parameter(0x1040, 0, C.byref(reduce_overlay), 0)
        motion = bool(system_parameter(0x1042, 0, C.byref(animation), 0) and animation.value
                      and not reduce_overlay.value and not contrast.flags & 1)

        def opacity_sequence(showing):
            samples = []
            deadline = time.monotonic() + 2.5
            while time.monotonic() < deadline:
                handle = bar()
                value = C.c_ubyte()
                flags = W.DWORD()
                if handle and (not layer_attributes(handle, None, C.byref(value), C.byref(flags)) or not flags.value & 2):
                    raise AssertionError("The registered toolbar did not expose a window-wide opacity")
                level = value.value if handle else 0
                if not samples or samples[-1] != level:
                    samples.append(level)
                if (showing and level == 255) or (not showing and not handle):
                    break
                time.sleep(0.008)
            if samples[-1] != (255 if showing else 0) or samples != sorted(samples, reverse=not showing):
                raise AssertionError(f"The toolbar transition did not finish in order: {samples}")
            if motion != any(0 < level < 255 for level in samples):
                raise AssertionError(f"Toolbar opacity did not follow Windows motion settings: {motion} {samples}")
            return samples

        move_on_output(x, rect[1] + 2, {canvas})
        report["motion_enabled"] = motion
        report["fade_in"] = opacity_sequence(True)
        toolbar = wait_for(bar, "toolbar revealed at the top centre", 2)
        report["toolbar"] = list(bounds(toolbar))
        move_on_output(x, rect[1] + (rect[3] - rect[1]) // 3, {canvas})
        report["fade_out"] = opacity_sequence(False)
        report["auto_hide"] = True
        move_on_output(x, rect[1] + 2, {canvas})
        toolbar = wait_for(bar, "toolbar after returning to the edge", 2)
        button_click(toolbar, 1)
        move_on_output(x, rect[1] + (rect[3] - rect[1]) // 3, {canvas})
        time.sleep(0.7)
        if not bar():
            raise AssertionError("The pinned toolbar hid while the game stayed foreground")
        if guard_toolbar:
            controls = []
            for command in (1, 2, 4):
                button = get_dlg(toolbar, command)
                if not button or window_pid(button) != engine.pid or not is_visible(button):
                    raise AssertionError("A visible owned toolbar action was unavailable")
                left, top, right, bottom = bounds(button)
                controls.append((button, W.POINT((left + right) // 2, (top + bottom) // 2)))
            target = (x + (rect[2] - rect[0]) // 9, rect[1] + (rect[3] - rect[1]) // 2)
            move_on_output(*target, {canvas})
            deadline = time.perf_counter() + .7
            while time.perf_counter() < deadline:
                guard = find_window("VN_Upscaler_PointerSurface", None)
                if guard and window_pid(guard) == engine.pid and is_visible(guard):
                    actual = [from_point(point) for _, point in controls]
                    if not is_visible(guard):
                        continue
                    expected = [button for button, _ in controls]
                    report["toolbar_during_game_input"] = {"guard": guard, "expected": expected, "actual": actual}
                    if actual != expected:
                        raise AssertionError("The game input surface covered an action on the pinned toolbar")
                    break
                time.sleep(.002)
            if "toolbar_during_game_input" not in report:
                raise AssertionError("No active game input surface coincided with the pinned toolbar")
            wait_for(lambda: scene["cursor_position"]() == target, "pointer returned before moving the picture", 1)
        grip = get_dlg(toolbar, 5)
        if not grip or window_pid(grip) != engine.pid:
            raise AssertionError("Missing window move handle")
        gx, gy, gr, gb = bounds(grip)
        start = ((gx + gr) // 2, (gy + gb) // 2)
        drag_picture(start, (start[0] + 96, start[1] + 64), grip)
        moved = [rect[0] + 96, rect[1] + 64, rect[2] + 96, rect[3] + 64]
        wait_for(lambda: list(bounds(canvas)) == moved and output_geometry(canvas) == moved, "moved picture", 3)
        report["moved"] = moved
        # Stay inside the real rounded outline at the bottom-right grip.
        start = (moved[2] - 9, moved[3] - 9)
        drag_picture(start, (start[0] - 160, start[1] - 120), canvas)
        rect = [moved[0], moved[1], moved[2] - 160, moved[3] - 120]
        wait_for(lambda: list(bounds(canvas)) == rect and output_geometry(canvas) == rect, "aspect-preserving resize", 4)
        report["resized"] = rect
        if list(pixel_client(source)) != initial or list(bounds(source)) != frame or foreground_window() != source:
            raise AssertionError("Manipulating the independent picture altered the original game")
        button_click(toolbar, 2)
        full = wait_for(lambda: output(2), "full screen via toolbar", 7)
        report["fullscreen"] = output_geometry(full)
        button_click(wait_for(bar, "pin retained in full screen", 2), 2)
        canvas = wait_for(lambda: output(1), "return to window", 7)
        if output_geometry(canvas) != rect:
            raise AssertionError("Returning from full screen changed the window's framing")
        native = switch_pointer(canvas, (3, 4), "reading_to_pointer")
        report["pointer"] = inspect_pointer_view(native, source)
        if report["pointer"]["input"] != initial:
            raise AssertionError("Native pointer coordinates differ from the game client")
        if get_property(native, "VN.PlayerView") == 4:
            observed = []
            for fx, fy, name in ((0.20, 0.30, "cursor-left"), (0.72, 0.39, "cursor-right")):
                px = initial[0] + round((initial[2] - initial[0]) * fx)
                py = initial[1] + round((initial[3] - initial[1]) * fy)
                absolute_game_pointer(source, px, py)
                last_cursor = (px, py)
                capture_dir = root / name
                capture_dir.mkdir()
                time.sleep(0.18)  # Allow WGC and the GPU to present this cursor-only change.
                cursor = CursorInfo(size=C.sizeof(CursorInfo))
                if not get_cursor_info(C.byref(cursor)) or (cursor.point.x, cursor.point.y) != (px, py):
                    raise RuntimeError("The native absolute mouse did not reach the intended game point")
                report.setdefault("system_cursor_flags", []).append(cursor.flags)
                subprocess.run([str(sampler), str(native), str(runtime / "VnUpscaler.exe"), str(fixture), "--save-fixture"],
                               cwd=capture_dir, check=True, capture_output=True, timeout=8, creationflags=subprocess.CREATE_NO_WINDOW)
                with Image.open(capture_dir / "scene.bmp") as captured:
                    observed.append(np.asarray(captured.convert("RGB"), dtype=np.int16))
            delta = np.max(np.abs(observed[0] - observed[1]), axis=2) >= 12
            h, w = delta.shape
            outside = delta.copy()
            samples = []
            for fx, fy in ((0.20, 0.30), (0.72, 0.39)):
                cx, cy = round(w * fx), round(h * fy)
                size = max(32, round(64 * get_dpi(source) / 96 * w / (initial[2] - initial[0])))
                region = np.s_[max(0, cy - size // 4):min(h, cy + size), max(0, cx - size // 4):min(w, cx + size)]
                samples.append(int(delta[region].sum()))
                outside[region] = False
            report["companion_cursor_changed_pixels"] = dict(at_points=samples, elsewhere=int(outside.sum()))
            if min(samples) < 30 or outside.sum() > max(100, sum(samples) // 4):
                raise AssertionError("The companion did not show both cursor positions on an otherwise still scene")
        # A normal click below the toolbar must reach the original game.
        px, py = initial[0] + 127, initial[1] + 192
        scene["physical_mouse_sequence"](W.POINT(px, py), source, None, ((2, 0), (4, 0)))
        report["click_recorded"] = bool(wait_for(lambda: next((row for row in rows(events, game.pid)
            if row.get("event") == "left-up"), None), "native game click", 2))
        restored = switch_pointer(native, (1,), "pointer_to_reading")
        if output_geometry(restored) != rect:
            raise AssertionError("Returning from pointer input lost the resized reading position")
        if report.get("companion_cursor_changed_pixels") and (native != canvas or restored != canvas):
            raise AssertionError("Switching between the two framed presentations recreated the output window")
        button_click(wait_for(bar, "toolbar before stop", 2), 4)
        wait_for(lambda: not output(1) and not bar(), "toolbar Stop", 4)
        if list(pixel_client(source)) != initial or list(bounds(source)) != frame:
            raise AssertionError("The game window changed on a toolbar command")
        report["status"] = "pass"
    finally:
        if last_cursor and scene["cursor_position"]() == last_cursor:
            scene["set_cursor"](*restore_cursor)
        if game and game.is_running() and source:
            close_window(game, source)
        if ui and ui.is_running() and home:
            close_window(ui, home)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fixture", type=Path, default=PROJECT_ROOT / "work/fixtures/bin/VnEngineFixture.exe")
    parser.add_argument("--hotkey", action="store_true")
    parser.add_argument("--guard-toolbar", action="store_true")
    args = parser.parse_args()
    set_thread_dpi(-4)
    root = Path(tempfile.mkdtemp(prefix="windowed-toolbar-", dir=PROJECT_ROOT / "work/fixtures"))
    report = {"status": "failed"}
    print(root, flush=True)
    try:
        run(root, artifact(args.fixture, "VnEngineFixture.exe"), report, args.hotkey, args.guard_toolbar)
    except Exception as error:
        report["error"] = f"{type(error).__name__}: {error}"
        print(report["error"], flush=True)
    finally:
        (root / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    raise SystemExit(int(report["status"] != "pass"))
