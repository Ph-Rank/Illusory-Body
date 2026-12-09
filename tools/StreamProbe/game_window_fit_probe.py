"""Verify the native fit/restore control against only our original private desktop fixture."""

import argparse
import ctypes as C
from ctypes import wintypes as W
from fractions import Fraction
import hashlib
import json
from pathlib import Path
import tempfile
import uuid

from gui_publication_probe import (
    Process, close_desktop, create_desktop, current_thread, get_child, get_desktop, input_desktop, send, set_desktop,
)
from hybrid_probe import candidate_copy
from run_fixture import (
    CONTROL_CLASS, PROJECT_ROOT, SCALER_CLASS, artifact, bind, find_window, foreground_window, is_visible,
    post_message, ready_event, set_thread_dpi, set_window_pos, wait_for, window_pid,
)
from uu_aligned_probe import bounds, get_dpi, get_style, get_window, pixel_client


class MonitorInfo(C.Structure):
    _fields_ = [("size", W.DWORD), ("monitor", W.RECT), ("work", W.RECT), ("flags", W.DWORD)]


monitor_from_window = bind("MonitorFromWindow", W.HMONITOR, W.HWND, W.DWORD)
monitor_info = bind("GetMonitorInfoW", W.BOOL, W.HMONITOR, C.POINTER(MonitorInfo))
is_enabled = bind("IsWindowEnabled", W.BOOL, W.HWND)
set_style = bind("SetWindowLongW", W.LONG, W.HWND, C.c_int, W.LONG)


def read_control(window, msg=0x000d, wparam=None):
    buffer = C.create_unicode_buffer(1024)
    send(window, msg, len(buffer) if wparam is None else wparam, C.addressof(buffer))
    return buffer.value


def target_placement(window, original, client):
    monitor = MonitorInfo(size=C.sizeof(MonitorInfo))
    if not monitor_info(monitor_from_window(window, 0), C.byref(monitor)):
        raise C.WinError(C.get_last_error())
    work = monitor.work
    width, height = client[2] - client[0], client[3] - client[1]
    decorations = original[2] - original[0] - width, original[3] - original[1] - height
    available = work.right - work.left - decorations[0], work.bottom - work.top - decorations[1]
    scale = min(Fraction(available[0], width), Fraction(available[1], height))
    fitted = [int(width * scale) + decorations[0], int(height * scale) + decorations[1]]
    x = work.left + (work.right - work.left - fitted[0]) // 2
    y = work.top + (work.bottom - work.top - fitted[1]) // 2
    return (x, y, x + fitted[0], y + fitted[1]), [work.left, work.top, work.right, work.bottom]


def selection(panel, control, index):
    combo = get_child(panel, control)
    if send(combo, 0x014e, index) != index:  # CB_SETCURSEL
        raise AssertionError(f"could not select index {index} on the scoped combo {control}")
    send(panel, 0x0111, control | 1 << 16, combo)  # CBN_SELCHANGE from that exact control.


def run(candidate, fixture, root, report):
    active = input_desktop()
    parent = get_desktop(current_thread())
    name = "VN_FitWindow_" + uuid.uuid4().hex
    desktop = create_desktop(name, None, None, 0, 0x01ff, None)
    if not desktop:
        raise C.WinError(C.get_last_error())
    scene = app = source = panel = None
    try:
        if not set_desktop(desktop) or not set_thread_dpi(W.HANDLE(-4)):
            raise C.WinError(C.get_last_error())
        trace = root / "scene.jsonl"
        scene = Process(fixture, ("--x", 126, "--y", 168, "--width", 640, "--height", 480,
                                  "--no-activate", "--log", trace), name, root)
        source = wait_for(lambda: ready_event(trace, scene.pid), "original app fixture")["hwnd"]
        if window_pid(source) != scene.pid:
            raise AssertionError("fixture trace does not identify our source")
        original, client = bounds(source), pixel_client(source)
        target, work = target_placement(source, original, client)
        report.update(original_window=original, original_client=client, work_area=work, expected_fitted_window=target,
                      dpi=get_dpi(source))
        profiles = candidate.parent / "config" / "vn-profiles.json"
        profiles.parent.mkdir()
        profiles.write_text(json.dumps({"version": 1, "games": [{"executable": str(fixture), "capture": 1, "effect": 3}]}),
                            encoding="utf-8")
        app = Process(candidate, ("--classic",), name, candidate.parent)

        def panel_ready():
            window = find_window(CONTROL_CLASS, None)
            return window if window and window_pid(window) == app.pid and get_child(window, 120) else None

        panel = wait_for(panel_ready, "new private panel with native fit control")
        fit = get_child(panel, 120)
        picker = get_child(panel, 104)
        if window_pid(fit) != app.pid or window_pid(picker) != app.pid:
            raise AssertionError("the two controls are not owned by the test app")
        def fixture_choice():
            entries = [read_control(picker, 0x0148, i) for i in range(send(picker, 0x0146))]
            return next((i + 1 for i, title in enumerate(entries) if "VN Engine Fixture [GDI]" in title), None)

        index = wait_for(fixture_choice, "exact fixture in the game's window list") - 1
        selection(panel, 104, index)
        selection(panel, 106, 0)
        if is_enabled(fit):
            raise AssertionError("game-window sizing should be available only in the same-coordinate mode")
        selection(panel, 106, 2)
        initial_label = read_control(fit)
        start = get_child(panel, 101)
        if not start or window_pid(start) != app.pid or not post_message(panel, 0x0111, 101, start):
            raise AssertionError("could not start the original background fixture through the settings panel")

        def overlay_for(rect):
            output = find_window(SCALER_CLASS, "VN Upscaler")
            return output if (output and window_pid(output) == app.pid and get_window(output, 4) == source
                              and is_visible(output) and bounds(output) == rect) else None

        initial_overlay = wait_for(lambda: overlay_for(client), "the initial aligned output", 15)

        def click_fit():
            if not is_enabled(fit) or not post_message(panel, 0x0111, 120, fit):
                raise AssertionError("could not ask the exact owned control to change fixture geometry")

        click_fit()
        wait_for(lambda: bounds(source) == target and read_control(fit) != initial_label, "fit and restore action")
        fitted_client = pixel_client(source)
        fitted_overlay = wait_for(lambda: overlay_for(fitted_client), "the real aligned output at the fitted dimensions", 18)
        if initial_overlay == fitted_overlay:
            raise AssertionError("geometry changed without refreshing the aligned output")
        report.update(fitted_window=bounds(source), fitted_client=fitted_client, overlay_follows_actual_native_client=True)

        click_fit()
        wait_for(lambda: bounds(source) == original and read_control(fit) == initial_label, "exact original size and position")
        wait_for(lambda: overlay_for(client), "the aligned output returns to the original dimensions", 15)
        report["restored_original_window"] = bounds(source)

        click_fit()
        wait_for(lambda: bounds(source) == target and read_control(fit) != initial_label, "second exact fit")
        if not set_window_pos(source, None, target[0] + 7, target[1] + 7, 0, 0, 0x0015):
            raise C.WinError(C.get_last_error())
        moved = wait_for(lambda: bounds(source) if bounds(source) != target else None, "manual root movement")
        wait_for(lambda: read_control(fit) == initial_label, "manual move invalidates restore record")
        if bounds(source) != moved:
            raise AssertionError("a manual move was silently rolled back")
        report["external_move_preserved"] = moved

        style = get_style(source, -16)
        if not style & 0x00040000 or not set_style(source, -16, style & ~0x00040000):
            raise AssertionError("could not make the exact original fixture temporarily fixed-size")
        if not set_window_pos(source, None, 0, 0, 0, 0, 0x0037):
            raise C.WinError(C.get_last_error())
        fixed = bounds(source)
        send(panel, 0x0111, 120, fit)
        if bounds(source) != fixed or read_control(fit) != initial_label:
            raise AssertionError("fit applied an unexpected action to a fixed-size game")
        report["fixed_size_window_unchanged"] = True
        if foreground_window() or input_desktop() != active:
            raise AssertionError("a fit action changed the user's desktop foreground")
    finally:
        if app:
            report["app_exit_code"] = app.close(panel or find_window(CONTROL_CLASS, None))
        if scene:
            report["fixture_exit_code"] = scene.close(source)
        report["input_desktop_preserved"] = bool(set_desktop(parent)) and input_desktop() == active
        close_desktop(desktop)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler", required=True)
    parser.add_argument("--fixture", required=True)
    args = parser.parse_args()
    app = artifact(args.scaler, "VnUpscaler.exe")
    fixture = artifact(args.fixture, "VnEngineFixture.exe")
    root = Path(tempfile.mkdtemp(prefix="native-game-window-fit-", dir=PROJECT_ROOT / "work"))
    report = {"status": "failed", "scaler_sha256": hashlib.sha256(app.read_bytes()).hexdigest()}
    print(root, flush=True)
    try:
        run(candidate_copy(app, root / "candidate"), fixture, root, report)
        if report["app_exit_code"] or report["fixture_exit_code"] or not report["input_desktop_preserved"]:
            raise AssertionError("owned windows did not close normally")
        report["status"] = "pass"
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        (root / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
