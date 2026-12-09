"""Move one authored game while reading and pointing through the registered player."""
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

from game_window_fit_probe import MonitorInfo, monitor_from_window, monitor_info
from isolated_player_probe import (click_reading_picture, close_window, inspect_pointer_view, presentation,
                                   registered_location, start_foreground_fixture, start_player)
from run_fixture import (PROJECT_ROOT, bind, foreground_window, get_property, output_geometry, ready_event,
                         set_thread_dpi, wait_for, window_pid)
from uu_aligned_probe import bounds, pixel_client, rows


position = bind("SetWindowPos", W.BOOL, W.HWND, W.HWND, C.c_int, C.c_int, C.c_int, C.c_int, W.UINT)
scene = runpy.run_path(str(PROJECT_ROOT / "tools/fixtures/test-capture.py"))


def captured_rect(window):
    return [C.c_ssize_t(get_property(window, f"Magpie.Src{side}") or 0).value
            for side in ("Left", "Top", "Right", "Bottom")]


def exercise(folder, report):
    fixture = (PROJECT_ROOT / "work/fixtures/bin/VnEngineFixture.exe").resolve(strict=True)
    sampler = PROJECT_ROOT / "artifacts/stream-probe/OutputCapture.exe"
    runtime = registered_location()
    ui, home, engine, panel = start_player(runtime)
    game = None
    source = 0
    try:
        trace = folder / "game.jsonl"
        game = psutil.Popen([str(fixture), "--profile-caption", "VN Moving " + uuid.uuid4().hex[:8],
                             "--width", "640", "--height", "480", "--x", "160", "--y", "165",
                             "--log", str(trace)], cwd=folder)
        source = wait_for(lambda: ready_event(trace, game.pid), "authored movable game", 6)["hwnd"]
        start_foreground_fixture(ui, home, panel, game, source)
        output = wait_for(lambda: presentation(engine, source, (1,)), "registered reading view", 9)
        original = bounds(source)
        reading = output_geometry(output)
        monitor = MonitorInfo(size=C.sizeof(MonitorInfo))
        if not monitor_info(monitor_from_window(source, 2), C.byref(monitor)):
            raise C.WinError(C.get_last_error())
        work = monitor.work
        report.update(runtime=runtime.name, original_frame=original, reading=reading, moves=[])

        def place(label, x, y, view, width=0, height=0):
            before = presentation(engine, source, (view,))
            if not before or window_pid(source) != game.pid or foreground_window() != source:
                raise RuntimeError("The test lost its original game or registered picture")
            start = time.perf_counter()
            if not position(source, None, x, y, width, height, 0x214 | (0 if width else 1)):
                raise C.WinError(C.get_last_error())
            expected = list(pixel_client(source))
            def updated():
                current = presentation(engine, source, (view,))
                return current if current and captured_rect(current) == expected else None
            after = wait_for(updated, "capture coordinates after " + label, 8)
            report["moves"].append(dict(label=label, same_window=before == after,
                observed_ms=round(1000 * (time.perf_counter() - start), 2), client=expected, picture=output_geometry(after)))
            return after

        output = place("move while reading", original[0] + 88, original[1] + 52, 1)
        report["reading_stayed_put"] = reading == output_geometry(output)
        info = {}
        pointer = click_reading_picture(engine, source, output, scene, info)
        if get_property(pointer, "VN.PlayerView") != 4:
            raise RuntimeError("This desktop has insufficient space for a separate companion")
        initial_companion = output_geometry(pointer)
        # Return towards the original corner, increasing the unobstructed area beside it.
        pointer = place("move away from companion", original[0], original[1], 4)
        report["companion_stayed_put"] = initial_companion == output_geometry(pointer)

        left, top, right, bottom = output_geometry(pointer)
        width, height = original[2] - original[0], original[3] - original[1]
        x = max(work.left + 12, min((left + right - width) // 2, work.right - width - 12))
        y = max(work.top + 12, min((top + bottom - height) // 2, work.bottom - height - 12))
        pointer = place("move into former companion", x, y, 4)
        report["rearranged"] = inspect_pointer_view(pointer, source)
        if initial_companion == output_geometry(pointer):
            raise AssertionError("The companion failed to make room for the original game")
        result = json.loads(subprocess.check_output([str(sampler), str(pointer), str(runtime / "VnUpscaler.exe"),
            str(fixture)], cwd=folder, timeout=8, creationflags=subprocess.CREATE_NO_WINDOW))
        report["colored_samples"] = result["colored"]
        l, t, r, b = pixel_client(source)
        point = W.POINT(l + (r - l) // 3, t + (b - t) // 2)
        start_row = len(rows(trace, game.pid))
        scene["physical_mouse_sequence"](point, source, source, ((2, 0), (4, 0)))
        click = wait_for(lambda: next((e for e in rows(trace, game.pid)[start_row:] if e["event"] == "left-up"), None),
                         "native click after translation", 2)
        report["native_click"] = [click["x"], click["y"]]
        if abs(click["x"] - (point.x - l)) > 1 or abs(click["y"] - (point.y - t)) > 1:
            raise AssertionError("The original game received shifted native coordinates")
        # Resizing really changes the WGC crop. The resulting picture must match the new client.
        resized = place("resize original", x, y, 4, width + 32, height + 24)
        report["after_resize"] = inspect_pointer_view(resized, source)
        if foreground_window() != source or report["colored_samples"] < 20 or not all(
                m["same_window"] for m in report["moves"][:3]) or not report["reading_stayed_put"] or not report["companion_stayed_put"]:
            raise AssertionError("A translation disrupted presentation or focus")
    finally:
        try:
            if game and game.is_running():
                if source:
                    close_window(game, source)
                else:
                    game.terminate()
                    game.wait(4)
        finally:
            if ui.is_running():
                close_window(ui, home)


if __name__ == "__main__":
    set_thread_dpi(-4)
    root = Path(tempfile.mkdtemp(prefix="registered-source-move-", dir=PROJECT_ROOT / "work/fixtures"))
    result = {"status": "failed"}
    print(root, flush=True)
    try:
        exercise(root, result)
        result["status"] = "pass"
    except Exception as exc:
        result["error"] = f"{type(exc).__name__}: {exc}"
        print(result["error"], flush=True)
    (root / "result.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    raise SystemExit(int(result["status"] != "pass"))
