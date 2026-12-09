"""Exercise the visible remote calibration window before and after our aligned compositor."""

import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
from pathlib import Path
import re
import tempfile
import uuid

from gui_publication_probe import (
    Process, close_desktop, create_desktop, current_thread, get_child, get_desktop, input_desktop, send, set_desktop,
)
from hybrid_probe import candidate_copy
from run_fixture import (
    CONTROL_CLASS, PROJECT_ROOT, SCALER_CLASS, artifact, bind, find_window, is_visible, post_message,
    set_thread_dpi, wait_for, window_pid,
)
from stream_probe import window_image
from uu_aligned_probe import bounds, get_dpi, get_window, pixel_client, window_from_point


TEST_CLASS = "VN_Upscaler_RemoteInputCheck"
client_to_screen = bind("ClientToScreen", W.BOOL, W.HWND, C.POINTER(W.POINT))


def packed(x, y):
    return (y & 0xffff) << 16 | (x & 0xffff)


def status_line(window):
    status = get_child(window, 101)
    buffer = C.create_unicode_buffer(512)
    if not status or window_pid(status) != window_pid(window):
        raise AssertionError("the owned test window did not expose a status control")
    length = send(status, 0x000d, len(buffer), C.addressof(buffer))
    if length != len(buffer.value):
        raise AssertionError("the test window returned an invalid status length")
    return buffer.value


def centers(window):
    left, top, right, bottom = pixel_client(window)
    dpi = get_dpi(window)

    def dip(value):
        return (value * dpi + 48) // 96

    margin, gap = dip(16), dip(7)
    w = (right - left - 2 * margin - 2 * gap) // 3
    h = (bottom - top - dip(64) - gap - dip(85) - 2 * gap) // 3
    for index in range(9):
        yield (margin + w // 2 + index % 3 * (w + gap), dip(85) + h // 2 + index // 3 * (h + gap))


def verify_displayed_result(window, enhanced):
    def click(start, release, *, move=True):
        send(window, 0x0201, 1, packed(*start))
        if move:
            send(window, 0x0200, 1, packed(*release))
        send(window, 0x0202, 0, packed(*release))

    button = get_child(window, 100)
    if not button or window_pid(button) != window_pid(window):
        raise AssertionError("remote check reset button is missing")
    send(button, 0x00f5)  # BM_CLICK to our reset button.
    points = list(centers(window))
    wrong = points[0][0] + 32 * get_dpi(window) // 96, points[0][1] - 3
    click(points[0], wrong)
    miss = status_line(window)
    if not re.search(r"(?:Targets|目标) 0/9\s+(?:Misses|未通过) 1", miss) or f"+{wrong[0] - points[0][0]}, -3" not in miss:
        raise AssertionError(f"a deliberately displaced release was not reported: {miss!r}")

    direct = []
    for x, y in points:
        display = W.POINT(x, y)
        if not client_to_screen(window, C.byref(display)) or window_from_point(display) != window:
            raise AssertionError("the authored calibration point is not routed to the test window")
        click((x, y), (x, y))
        direct.append([display.x, display.y])

    click(points[0], points[-1], move=False)
    incomplete_drag = status_line(window)
    if not re.search(r"(?:Targets|目标) 9/9\s+(?:Misses|未通过) 2\s+(?:Drag|拖动) (?:—|待测)", incomplete_drag):
        raise AssertionError(f"the test accepted a drag with no intermediate motion event: {incomplete_drag!r}")
    click(points[0], points[-1])
    send(window, 0x0205, 0, packed(*points[4]))
    for delta in (60, 60, -120):
        send(window, 0x020a, (delta & 0xffff) << 16, packed(*direct[4]))
    final = status_line(window)
    checks = (
        r"(?:Targets|目标) 9/9\s+(?:Misses|未通过) 2\s+(?:Drag|拖动) (?:OK|通过)",
        r"(?:Wheel|滚轮) \+1/−1\s+(?:Right|右键) 1",
        r"(?:Release offset|松开偏差) \+0, \+0",
    )
    if not all(re.search(pattern, final) for pattern in checks):
        raise AssertionError(f"the remote check missed the authored sequence: {final!r}")
    return {"aligned_overlay": enhanced, "desktop_points": direct, "intentional_offset": miss,
            "incomplete_drag_rejected": incomplete_drag, "result": final}


def verify_settings_button(candidate, name):
    panel_app = Process(candidate, (), name, candidate.parent)

    def own_panel():
        window = find_window(CONTROL_CLASS, None)
        return window if window and window_pid(window) == panel_app.pid else None

    def launched_check():
        window = find_window(TEST_CLASS, None)
        return (window if window and window_pid(window) != panel_app.pid and is_visible(window)
                and window_image(window).samefile(candidate) else None)

    try:
        panel = wait_for(own_panel, "private settings panel")
        button = wait_for(lambda: get_child(panel, 119), "private remote mouse check button")
        if window_pid(button) != panel_app.pid or not post_message(panel, 0x0111, 119, button):
            raise AssertionError("the private settings panel did not expose its remote mouse check button")
        check = wait_for(launched_check, "independent calibration launched from the settings panel")
        if not status_line(check):
            raise AssertionError("the launched calibration has no report")
        post_message(check, 0x0010, 0, 0)
        wait_for(lambda: not launched_check(), "settings-launched calibration closes")
    finally:
        if child := launched_check():
            post_message(child, 0x0010, 0, 0)
        if panel_app.close(own_panel()) != 0:
            raise AssertionError("the private settings panel did not close cleanly")


def run(candidate, root, report):
    active = input_desktop()
    original = get_desktop(current_thread())
    name = "VN_RemoteInputCheck_" + uuid.uuid4().hex
    alternate = create_desktop(name, None, None, 0, 0x01ff, None)
    if not alternate:
        raise C.WinError(C.get_last_error())
    calibration = scaler = window = None
    try:
        if not set_desktop(alternate) or not set_thread_dpi(W.HANDLE(-4)):
            raise C.WinError(C.get_last_error())
        verify_settings_button(candidate, name)
        report["settings_button_launches_independent_check"] = True
        calibration = Process(candidate, ("--remote-input-check",), name, candidate.parent)

        def visible_fixture():
            hwnd = find_window(TEST_CLASS, None)
            return hwnd if hwnd and is_visible(hwnd) and window_pid(hwnd) == calibration.pid else None

        window = wait_for(visible_fixture, "owned standalone remote check")
        report["dpi"] = get_dpi(window)
        report["plain"] = verify_displayed_result(window, False)
        scaler = Process(candidate, ("--hidden", "--window", window, "--uu-remote", "--gdi", "--lanczos"), name, candidate.parent)

        def visible_overlay():
            hwnd = find_window(SCALER_CLASS, "VN Upscaler")
            return hwnd if (hwnd and window_pid(hwnd) == scaler.pid and is_visible(hwnd) and get_window(hwnd, 4) == window
                            and bounds(hwnd) == pixel_client(window)) else None

        wait_for(visible_overlay, "actual enhancement over the calibration fixture", 18)
        report["enhanced"] = verify_displayed_result(window, True)
        if report["plain"]["result"] != report["enhanced"]["result"]:
            raise AssertionError("the displayed result changed with alignment enabled")
    finally:
        if scaler:
            report["scaler_exit"] = scaler.close(find_window(CONTROL_CLASS, None))
        if calibration:
            report["calibrator_exit"] = calibration.close(window)
        report["interactive_desktop_preserved"] = bool(set_desktop(original)) and input_desktop() == active
        close_desktop(alternate)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler", required=True, type=Path)
    args = parser.parse_args()
    source = artifact(str(args.scaler), "VnUpscaler.exe")
    root = Path(tempfile.mkdtemp(prefix="remote-input-check-", dir=PROJECT_ROOT / "work"))
    report = {"status": "failed", "input": "isolated native Win32 window messages and physical hit-tests"}
    print(root, flush=True)
    try:
        candidate = candidate_copy(source, root / "candidate")
        report["sha256"] = hashlib.sha256(candidate.read_bytes()).hexdigest()
        run(candidate, root, report)
        if report["scaler_exit"] or report["calibrator_exit"] or not report["interactive_desktop_preserved"]:
            raise AssertionError("private calibrator or scaler did not close cleanly")
        report["status"] = "pass"
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        (root / "result.json").write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
