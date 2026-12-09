"""Verify first-click and absolute-input alignment over an already fullscreen original fixture."""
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

from fixture_input import absolute_game_pointer, key_state, mouse_transition
from game_window_fit_probe import MonitorInfo, monitor_from_window, monitor_info
from isolated_player_probe import close_window, from_point, presentation, registered_location, start_foreground_fixture, start_player
from run_fixture import PROJECT_ROOT, find_window, foreground_window, get_property, is_visible, output_geometry, ready_event, set_thread_dpi, wait_for, window_pid
from uu_aligned_probe import bounds, get_style, pixel_client, rows

scene = runpy.run_path(str(PROJECT_ROOT / "tools/fixtures/test-capture.py"))


def run(root, report):
    runtime = registered_location()
    ui, home, worker, panel = start_player(runtime)
    game = None
    source = 0
    original_cursor = scene["cursor_position"]()
    last = None
    try:
        monitor = MonitorInfo(size=C.sizeof(MonitorInfo))
        if not monitor_info(monitor_from_window(home, 2), C.byref(monitor)):
            raise C.WinError(C.get_last_error())
        rect = monitor.monitor
        native = [rect.left, rect.top, rect.right, rect.bottom]
        width, height = rect.right - rect.left, rect.bottom - rect.top
        fixture = (PROJECT_ROOT / "work/fixtures/bin/VnEngineFixture.exe").resolve(strict=True)
        trace = root / "game.jsonl"
        # Launched like a regular game so the borderless window receives initial focus.
        game = psutil.Popen([str(fixture), "--profile-caption", "VN Fullscreen " + uuid.uuid4().hex[:8],
                             "--borderless", "--capture-drag", "--log-move", "--width", str(width), "--height", str(height),
                             "--x", str(rect.left), "--y", str(rect.top), "--log", str(trace)], cwd=root)
        source = wait_for(lambda: ready_event(trace, game.pid), "our borderless game", 8)["hwnd"]
        if list(pixel_client(source)) != native or list(bounds(source)) != native:
            raise AssertionError("The original game failed to cover the chosen display")
        report.update(client=native, display=[width, height], runtime=str(runtime))
        start_foreground_fixture(ui, home, panel, game, source)
        output = wait_for(lambda: presentation(worker, source, (2,)), "automatic fullscreen picture", 13)
        report.update(picture=output_geometry(output), direct=get_property(output, "VN.DirectFullscreenInput"),
                      transparent=bool(get_style(output, -20) & 0x20))
        if report["picture"] != native or not report["direct"] or not report["transparent"]:
            raise AssertionError("Fullscreen did not preserve native input on an identical physical viewport")
        sampler = PROJECT_ROOT / "artifacts/stream-probe/OutputCapture.exe"
        report["pixels"] = json.loads(subprocess.check_output([str(sampler), str(output), str(runtime / "VnUpscaler.exe"),
                                     str(fixture)], cwd=root, timeout=9, creationflags=subprocess.CREATE_NO_WINDOW))
        report["absolute_clicks"] = []
        for fx, fy in ((0.13, 0.17), (0.50, 0.50), (0.86, 0.79)):
            x, y = rect.left + round((width - 1) * fx), rect.top + round((height - 1) * fy)
            if key_state(1) < 0 or foreground_window() != source:
                raise RuntimeError("A button is already down or the original game lost focus")
            before = len(rows(trace, game.pid))
            normalized = absolute_game_pointer(source, x, y)
            wait_for(lambda: scene["cursor_position"]() == (x, y), "absolute desktop pointer", 1)
            last = (x, y)
            if from_point(W.POINT(x, y)) != source or foreground_window() != source:
                raise RuntimeError("Physical hit would leave the original game")
            mouse_transition(2)
            try:
                time.sleep(0.04)
            finally:
                mouse_transition(4)
            click = wait_for(lambda: next((row for row in rows(trace, game.pid)[before:] if row["event"] == "left-up"), None),
                             "native game button release", 2)
            report["absolute_clicks"].append({"screen": [x, y], "normalized": normalized, "game": [click["x"], click["y"]]})
            if (click["x"], click["y"]) != (x - rect.left, y - rect.top):
                raise AssertionError("Absolute physical and game coordinates differ")
        if presentation(worker, source, (2,)) != output or list(pixel_client(source)) != native:
            raise AssertionError("The first click changed view, session or original placement")

        short_cuts = []
        wheel_point = (rect.left + width * 2 // 3, rect.top + height // 2)
        absolute_game_pointer(source, *wheel_point)
        last = wheel_point
        wait_for(lambda: scene["cursor_position"]() == wheel_point, "wheel over the game", 1)
        before = len(rows(trace, game.pid))
        for amount in (-120, 120):
            if foreground_window() != source or from_point(W.POINT(*wheel_point)) != source:
                raise RuntimeError("Horizontal scrolling lost its original target")
            mouse_transition(0x1000, amount)
        for button, vk in ((1, 5), (2, 6)):
            if key_state(vk) < 0 or foreground_window() != source or from_point(W.POINT(*wheel_point)) != source:
                raise RuntimeError("A side button is in use or the original target changed")
            mouse_transition(0x80, button)
            try:
                time.sleep(0.025)
            finally:
                mouse_transition(0x100, button)
        def shortcut_events():
            observed = [e for e in rows(trace, game.pid)[before:] if e["event"] in ("wheel-horizontal", "extra-down", "extra-up")]
            return observed if len(observed) >= 6 else None

        events = wait_for(shortcut_events, "the game's wheel and side-button messages", 2)
        for e in events:
            if (e["x"] + rect.left, e["y"] + rect.top) != wheel_point:
                raise AssertionError("A wheel or side button missed the game's physical point")
            short_cuts.append([e["event"], e.get("button", e["wheel"])])
        expected = [["wheel-horizontal", -120], ["wheel-horizontal", 120],
                    ["extra-down", 1], ["extra-up", 1], ["extra-down", 2], ["extra-up", 2]]
        if short_cuts != expected:
            raise AssertionError(f"Unexpected original-game mouse shortcuts {short_cuts}")
        report["native_shortcuts"] = {"screen": wheel_point, "events": short_cuts}

        def toolbar_visible():
            bar = find_window("VN_Upscaler_PlayerToolbar", None)
            return bool(bar and window_pid(bar) == worker.pid and is_visible(bar))

        middle = (rect.left + width // 2, rect.top + height // 2)
        edge = (middle[0], rect.top + 2)
        absolute_game_pointer(source, *middle)
        last = middle
        if key_state(1) < 0 or toolbar_visible():
            raise RuntimeError("Cannot begin a map drag from the original game")
        before = len(rows(trace, game.pid))
        mouse_transition(2)
        try:
            wait_for(lambda: any(r.get("captured") for r in rows(trace, game.pid)[before:] if r["event"] == "game-drag-start"),
                     "map captured its pointer", 2)
            absolute_game_pointer(source, *edge)
            last = edge
            until = time.monotonic() + 0.48
            while time.monotonic() < until:
                if toolbar_visible() or foreground_window() != source:
                    raise AssertionError("The toolbar covered the map during a native drag")
                time.sleep(0.025)
        finally:
            mouse_transition(4)
        release = wait_for(lambda: next((r for r in rows(trace, game.pid)[before:] if r["event"] == "left-up"), None),
                           "original game completed the drag", 2)
        if [release["x"], release["y"]] != [edge[0] - rect.left, edge[1] - rect.top]:
            raise AssertionError("The map drag ended at a different coordinate")
        wait_for(toolbar_visible, "top toolbar became available after the drag", 2)
        report["native_drag_at_toolbar"] = {"start": list(middle), "end": list(edge), "game_release": [release["x"], release["y"]],
                                           "toolbar_hidden_while_captured": True, "toolbar_returned": True}
    finally:
        if last and scene["cursor_position"]() == last:
            scene["set_cursor"](*original_cursor)
        try:
            if game and game.is_running():
                if source:
                    close_window(game, source)
                else:
                    game.terminate()
        finally:
            if ui.is_running():
                close_window(ui, home)


if __name__ == "__main__":
    set_thread_dpi(-4)
    folder = Path(tempfile.mkdtemp(prefix="registered-fullscreen-", dir=PROJECT_ROOT / "work/fixtures"))
    result = {"status": "failed"}
    print(folder, flush=True)
    try:
        run(folder, result)
        result["status"] = "pass"
    except Exception as exc:
        result["error"] = f"{type(exc).__name__}: {exc}"
        print(result["error"], flush=True)
    (folder / "result.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    raise SystemExit(int(result["status"] != "pass"))
