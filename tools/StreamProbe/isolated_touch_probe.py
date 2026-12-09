"""Exercise Windows touch through the registered player and its own temporary game."""
import argparse
import ctypes as C
from ctypes import wintypes as W
import json
from pathlib import Path
import runpy
import tempfile
import time
import uuid

import psutil

from fixture_touch import gesture, start_touch
from game_window_fit_probe import MonitorInfo, monitor_from_window, monitor_info
from isolated_player_probe import close_window, from_point, get_dlg, inspect_pointer_view, message, presentation, registered_location, start_foreground_fixture, start_player
from run_fixture import PROJECT_ROOT, bind, find_window, foreground_window, get_property, is_visible, output_geometry, ready_event, set_thread_dpi, wait_for, window_pid
from uu_aligned_probe import bounds, pixel_client, rows


get_dpi = bind("GetDpiForWindow", W.UINT, W.HWND)
position_window = bind("SetWindowPos", W.BOOL, W.HWND, W.HWND, C.c_int, C.c_int, C.c_int, C.c_int, W.UINT)
scene = runpy.run_path(str(PROJECT_ROOT / "tools/fixtures/test-capture.py"))


def run(folder, report, fullscreen):
    runtime = registered_location()
    fixture = (PROJECT_ROOT / "work/fixtures/bin/VnEngineFixture.exe").resolve(strict=True)
    trace = folder / "game.jsonl"
    start_touch()
    ui, home, worker, panel = start_player(runtime)
    source, game = 0, None
    behind, backdrop = 0, None
    original_cursor = scene["cursor_position"]()
    touched = set()

    def contacts(target, steps, *, cancel=False, drag_canvas=None):
        touched.update(tuple(point) for frame in steps for point in frame)
        gesture(source, target, steps, cancel=cancel, drag_canvas=drag_canvas)

    try:
        args = [str(fixture), "--profile-caption", "VN Contact " + uuid.uuid4().hex[:8], "--raw-contacts",
                "--log", str(trace)]
        if fullscreen:
            monitor = MonitorInfo(size=C.sizeof(MonitorInfo))
            if not monitor_info(monitor_from_window(home, 2), C.byref(monitor)):
                raise C.WinError(C.get_last_error())
            rect = monitor.monitor
            args += ["--borderless", "--width", str(rect.right - rect.left), "--height", str(rect.bottom - rect.top),
                     "--x", str(rect.left), "--y", str(rect.top)]
        else:
            args += ["--width", "640", "--height", "480", "--x", "160", "--y", "165"]
            # Own the area behind the larger picture as well. A late touch
            # promotion during a view change must never target the user's desktop.
            backdrop_log = folder / "backdrop.jsonl"
            backdrop = psutil.Popen([str(fixture), "--profile-caption", "VN Contact Backdrop " + uuid.uuid4().hex[:8],
                                    "--raw-contacts", "--no-activate", "--borderless", "--width", "1800", "--height", "1400",
                                    "--x", "0", "--y", "0", "--log", str(backdrop_log)], cwd=folder)
            behind = wait_for(lambda: ready_event(backdrop_log, backdrop.pid), "our touch backdrop", 5)["hwnd"]
        game = psutil.Popen(args, cwd=folder)
        source = wait_for(lambda: ready_event(trace, game.pid), "our touch-aware game", 7)["hwnd"]
        original = list(pixel_client(source))
        start_foreground_fixture(ui, home, panel, game, source)
        view = 2 if fullscreen else 1
        canvas = wait_for(lambda: presentation(worker, source, (view,)), "registered touch presentation", 11)
        left, top, right, bottom = output_geometry(canvas)
        w, h = right - left, bottom - top
        centre = (left + w // 2, top + h // 2)
        report.update(runtime=str(runtime), original_client=original, picture=[left, top, right, bottom], waypoints=[])
        base = len(rows(trace, game.pid))
        if fullscreen:
            if not get_property(canvas, "VN.DirectFullscreenInput") or list(bounds(source)) != [left, top, right, bottom]:
                raise AssertionError("The aligned picture and original native game should coincide")
            start = [(left + w // 4, top + h // 3), (left + 3 * w // 4, top + 2 * h // 3)]
            middle = [(x + dx, y + dy) for (x, y), (dx, dy) in zip(start, [(13, 18), (-19, -11)])]
            end = [(x + dx, y + dy) for (x, y), (dx, dy) in zip(start, [(33, 41), (-45, -34)])]
            contacts(source, [start, middle, end])
            wait_for(lambda: len([r for r in rows(trace, game.pid)[base:] if r["event"] == "contact-up"]) >= 2,
                     "original game received both native releases", 2)
            events = rows(trace, game.pid)[base:]
            down = sorted((r for r in events if r["event"] == "contact-down"), key=lambda r: r["x"])
            if len(down) != 2 or len({r["id"] for r in down}) != 2:
                raise AssertionError("The native game did not receive two separate contacts")
            for i, first in enumerate(down):
                last = next(r for r in events if r["event"] == "contact-up" and r["id"] == first["id"])
                moved = [r for r in events if r["event"] == "contact-move" and r["id"] == first["id"]]
                if not moved or first["kind"] != 2 or last["kind"] != 2:
                    raise AssertionError("The native touch gesture was lost or converted to a mouse")
                for observed, requested in ((first, start[i]), (last, end[i])):
                    if (observed["screen_x"], observed["screen_y"]) != requested or (
                            observed["x"] + left, observed["y"] + top) != requested:
                        raise AssertionError("An original-game touch coordinate changed")
                report["waypoints"].append({"id": first["id"], "down": start[i], "up": end[i], "motion_events": len(moved)})
            if any(r["event"] in ("left-down", "left-up") for r in events) or presentation(worker, source, (2,)) != canvas:
                raise AssertionError("A second mouse click or a change of view accompanied the native gesture")
        else:
            if not position_window(behind, source, left, top, w, h, 0x10 | 0x200):
                raise C.WinError(C.get_last_error())
            def toolbar():
                item = find_window("VN_Upscaler_PlayerToolbar", None)
                return item if item and window_pid(item) == worker.pid and is_visible(item) else None

            x, y = centre
            for label, steps, cancel in (
                    ("swipe-away-and-back", [[centre], [(x + 78, y + 35)], [centre]], False),
                    ("two-finger", [[(x - 85, y + 30), (x + 85, y - 30)], [(x - 55, y), (x + 55, y)]], False),
                    ("canceled-contact", [[centre]], True)):
                contacts(canvas, steps, cancel=cancel)
                time.sleep(0.18)
                if presentation(worker, source, (1,)) != canvas or foreground_window() != source:
                    raise AssertionError(label + " changed reading view or game focus")
                report["waypoints"].append(label)
            edge = (x, top + round(16 * get_dpi(canvas) / 96))
            contacts(canvas, [[edge]])
            bar = wait_for(toolbar, "touch-revealed toolbar", 2)
            time.sleep(0.65)
            if not toolbar() or foreground_window() != source:
                raise AssertionError("The toolbar disappeared before a second touch or took focus")
            report["waypoints"].append("top-edge-tap")
            grip = get_dlg(bar, 5)
            if not grip or window_pid(grip) != worker.pid:
                raise AssertionError("Missing the toolbar's move handle")
            monitor = MonitorInfo(size=C.sizeof(MonitorInfo))
            if not monitor_info(monitor_from_window(canvas, 2), C.byref(monitor)):
                raise C.WinError(C.get_last_error())
            direction = 1 if monitor.work.right - right >= left - monitor.work.left else -1
            if max(monitor.work.right - right, left - monitor.work.left) < 60:
                raise RuntimeError("This display has too little room for the touch drag")
            for step in (direction, -direction):
                l, t, r, b = bounds(grip)
                origin = ((l + r) // 2, (t + b) // 2)
                if from_point(W.POINT(*origin)) != grip:
                    raise RuntimeError("The touch move handle is covered")
                before = tuple(output_geometry(canvas))
                try:
                    # The drag threshold can extend past the grip and toolbar.
                    # After a verified grip DOWN, permit only our own picture underneath.
                    contacts(bar, [[(origin[0] + step * delta, origin[1])] for delta in range(0, 61, 6)], drag_canvas=canvas)
                finally:
                    report.setdefault("grip_moves", []).append(dict(origin=origin, before=before,
                        after=output_geometry(canvas), bar=bounds(bar), grip=bounds(grip), visible=bool(is_visible(bar))))
                expected = (before[0] + step * 60, before[1], before[2] + step * 60, before[3])
                wait_for(lambda: all(abs(x - y) <= 2 for x, y in zip(output_geometry(canvas), expected)),
                         "picture following the grip contact", 1)
                if list(pixel_client(source)) != original or foreground_window() != source:
                    raise AssertionError("Moving the picture changed the original game's placement or focus")
            report["waypoints"].append("single-contact-grip-drag-and-return")
            pin = get_dlg(bar, 1)
            if not pin or window_pid(pin) != worker.pid:
                raise AssertionError("Missing native toolbar pin control")
            l, t, r, b = bounds(pin)
            button_point = ((l + r) // 2, (t + b) // 2)

            def label():
                value = C.create_unicode_buffer(48)
                message(pin, 0x0d, len(value), C.addressof(value))  # WM_GETTEXT on this owned test button.
                return value.value

            original_label = label()
            for pinned in (True, False):
                if not original_label or from_point(W.POINT(*button_point)) != pin:
                    raise RuntimeError("The tap would not reach the pin control")
                contacts(bar, [[button_point]])
                wait_for(lambda: (label() != original_label) == pinned, "pin state after touch", 2)
                if foreground_window() != source:
                    raise AssertionError("Touching the toolbar took keyboard focus from the game")
                report["waypoints"].append("pin" if pinned else "unpin")
            stop = get_dlg(bar, 4)
            if not stop or window_pid(stop) != worker.pid:
                raise AssertionError("Missing the registered toolbar's stop button")
            l, t, r, b = bounds(stop)
            at = ((l + r) // 2, (t + b) // 2)
            across = (r - 4, at[1])
            contacts(bar, [[at], [across], [at]])
            contacts(bar, [[at]], cancel=True)
            if presentation(worker, source, (1,)) != canvas or foreground_window() != source:
                raise AssertionError("A swipe or canceled tap accidentally stopped the session")
            report["waypoints"].append("swipe-and-cancel-over-stop")
            before_tap = len(rows(trace, game.pid))
            contacts(canvas, [[centre]])
            if get_property(canvas, "VN.ProjectedInput"):
                event = wait_for(lambda: next((e for e in rows(trace, game.pid)[before_tap:]
                    if e["event"] == "left-up"), None), "single native click from a touch on the picture", 2)
                native = [(original[2] - original[0]) // 2, (original[3] - original[1]) // 2]
                if (presentation(worker, source, (1,)) != canvas or
                        any(abs(a-b) > 1 for a, b in zip([event["x"], event["y"]], native))):
                    raise AssertionError("A tap on the fixed picture selected the wrong location")
                if any(e["event"] in ("left-up", "contact-down") for e in rows(trace, game.pid)[base:before_tap]):
                    raise AssertionError("A toolbar interaction, swipe or canceled contact reached the game")
                if any(e["event"] in ("left-down", "left-up", "contact-down", "contact-up")
                       for e in rows(backdrop_log, backdrop.pid)):
                    raise AssertionError("A projected contact reached the backdrop")
                if list(pixel_client(source)) != original or foreground_window() != source:
                    raise AssertionError("A projected tap changed the game placement or foreground")
                report["tap_on_fixed_picture"] = {"expected": native, "received": [event["x"], event["y"]]}
                return
            transitions = report["post_tap"] = []
            def next_picture():
                active = foreground_window()
                view_window = presentation(worker, source, (1, 3, 4), visible=False)
                state = [get_property(view_window, "VN.PlayerView") if view_window else 0,
                         bool(view_window and is_visible(view_window)),
                         "game" if active == source else "engine" if active and window_pid(active) == worker.pid else
                         "backdrop" if active == behind else
                         "home" if active and window_pid(active) == ui.pid else "other"]
                if not transitions or transitions[-1] != state:
                    transitions.append(state)
                return view_window if state[0] in (3, 4) and state[1] else None
            pointer = wait_for(next_picture, "single tap entered native interaction", 6)
            report["pointer"] = inspect_pointer_view(pointer, source)
            backdrop_hits = [r["event"] for r in rows(backdrop_log, backdrop.pid)
                             if r["event"] in ("contact-down", "contact-up", "left-down", "left-up", "advance")]
            report["backdrop_input"] = backdrop_hits
            if backdrop_hits:
                raise AssertionError("A touch transition clicked the window behind the larger picture")
            if any(r["event"] in ("contact-down", "contact-up", "left-down", "left-up")
                   for r in rows(trace, game.pid)[base:]):
                raise AssertionError("A reading-view gesture also activated the game under the picture")
        if list(pixel_client(source)) != original or foreground_window() != source:
            raise AssertionError("The source placement or keyboard focus changed")
    finally:
        if scene["cursor_position"]() in touched:
            scene["set_cursor"](*original_cursor)
        try:
            if game and game.is_running():
                if source:
                    close_window(game, source)
                else:
                    game.terminate()
                    game.wait(5)
        finally:
            try:
                if backdrop and backdrop.is_running():
                    if behind:
                        close_window(backdrop, behind)
                    else:
                        backdrop.terminate()
                        backdrop.wait(5)
            finally:
                if ui.is_running():
                    close_window(ui, home)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--view", choices=("fullscreen", "windowed"), required=True)
    args = parser.parse_args()
    set_thread_dpi(-4)
    root = Path(tempfile.mkdtemp(prefix=f"registered-touch-{args.view}-", dir=PROJECT_ROOT / "work/fixtures"))
    report = {"status": "failed", "view": args.view}
    print(root, flush=True)
    try:
        run(root, report, args.view == "fullscreen")
        report["status"] = "pass"
    except Exception as exc:
        report["error"] = f"{type(exc).__name__}: {exc}"
        print(report["error"], flush=True)
    (root / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    raise SystemExit(int(report["status"] != "pass"))
