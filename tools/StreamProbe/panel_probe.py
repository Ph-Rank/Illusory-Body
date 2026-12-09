"""Check the real settings window at its initial and a compact client size."""

import argparse
import ctypes as C
import ctypes.wintypes as W
import json
import os
from pathlib import Path
import subprocess
import time

import run_fixture as fixture


class ScrollInfo(C.Structure):
    _fields_ = [("size", W.UINT), ("mask", W.UINT), ("minimum", C.c_int), ("maximum", C.c_int),
                ("page", W.UINT), ("position", C.c_int), ("track", C.c_int)]


get_window_rect = fixture.bind("GetWindowRect", W.BOOL, W.HWND, C.POINTER(W.RECT))
get_client_rect = fixture.bind("GetClientRect", W.BOOL, W.HWND, C.POINTER(W.RECT))
screen_to_client = fixture.bind("ScreenToClient", W.BOOL, W.HWND, C.POINTER(W.POINT))
resize = fixture.bind("SetWindowPos", W.BOOL, W.HWND, W.HWND,
                      C.c_int, C.c_int, C.c_int, C.c_int, W.UINT)
get_scroll_info = fixture.bind("GetScrollInfo", W.BOOL, W.HWND, C.c_int, C.POINTER(ScrollInfo))
get_item = fixture.bind("GetDlgItem", W.HWND, W.HWND, C.c_int)
enabled = fixture.bind("IsWindowEnabled", W.BOOL, W.HWND)
get_dpi = fixture.bind("GetDpiForWindow", W.UINT, W.HWND)
set_context = fixture.bind("SetThreadDpiAwarenessContext", W.HANDLE, W.HANDLE)
send = fixture.bind("SendMessageTimeoutW", C.c_size_t, W.HWND, W.UINT, W.WPARAM,
                    W.LPARAM, W.UINT, W.UINT, C.POINTER(C.c_size_t))


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def info(panel, bar):
    value = ScrollInfo(C.sizeof(ScrollInfo), 7)
    require(get_scroll_info(panel, bar, C.byref(value)), "Could not read settings scrollbar geometry")
    return {"page": value.page, "position": value.position, "limit": max(0, value.maximum - value.page + 1)}


def control_geometry(panel, child):
    rect = W.RECT()
    view = W.RECT()
    require(get_window_rect(child, C.byref(rect)) and get_client_rect(panel, C.byref(view)),
            "Could not read window or control bounds")
    lower = W.POINT(rect.left, rect.top)
    upper = W.POINT(rect.right, rect.bottom)
    require(screen_to_client(panel, C.byref(lower)) and screen_to_client(panel, C.byref(upper)),
            "Could not translate control bounds")
    return ([lower.x, lower.y, upper.x, upper.y], [view.right, view.bottom])


def send_control(window, message, wparam=0, lparam=0):
    result = C.c_size_t()
    require(send(window, message, wparam, lparam, 2, 1500, C.byref(result)), "Scoped settings request timed out")
    return result.value


def check_partial_effects(panel, report):
    effect = get_item(panel, 112)
    partial = get_item(panel, 113)
    require(effect and partial, "Exact partial controls were absent")
    require(enabled(partial) and send_control(partial, 0x00F0) == 0, "Exact partial must default off under CuNNy")
    send_control(partial, 0x00F1, 1)  # BM_SETCHECK / BST_CHECKED
    states = []
    for index in range(send_control(effect, 0x0146)):  # CB_GETCOUNT
        send_control(effect, 0x014E, index)  # CB_SETCURSEL
        send_control(panel, 0x0111, (1 << 16) | 112, effect)  # WM_COMMAND / CBN_SELCHANGE
        states.append(bool(enabled(partial)))
        require(send_control(partial, 0x00F0) == 1, "Changing effects lost the per-title partial preference")
    require(len(states) >= 10 and all(states[:3]) and not any(states[3:]),
            "Unexpected preset support for exact partial GPU rendering")
    report["partial_available_by_effect"] = states


def run(panel, report, expect_partial):
    save = get_item(panel, 103)
    compare = get_item(panel, 109)
    pick = get_item(panel, 105)
    require(save and compare and pick, "Expected settings buttons not found")
    dpi = get_dpi(panel)
    window = W.RECT()
    require(dpi and get_window_rect(panel, C.byref(window)), "Could not query initial settings geometry")
    report.update(dpi=dpi, initial=control_geometry(panel, save))
    if expect_partial:
        check_partial_effects(panel, report)
    width = dpi * 380 // 96
    height = dpi * 300 // 96
    require(resize(panel, None, 0, 0, width, height, 0x16), "Could not resize the settings panel")
    report["compact"] = {"save": control_geometry(panel, save), "compare": control_geometry(panel, compare),
                         "horizontal": info(panel, 0), "vertical": info(panel, 1)}
    compact = report["compact"]
    require(compact["horizontal"]["limit"] > 0 and compact["vertical"]["limit"] > 0,
            "Compact settings failed to expose both scrollbars")
    require(compact["save"][0][1] >= compact["save"][1][1], "Expected lower controls outside the initial compact view")
    send_control(panel, 0x0115, 7)  # WM_VSCROLL / SB_BOTTOM
    send_control(panel, 0x0114, 7)  # WM_HSCROLL / SB_RIGHT
    bounds, view = control_geometry(panel, pick)
    require(0 <= bounds[0] < bounds[2] <= view[0] and 0 <= bounds[1] < bounds[3] <= view[1],
            "Bottom-right control is clipped at the far scroll positions")
    send_control(panel, 0x0114, 0)  # SB_LINELEFT, bring the neighboring save button into view
    report["scrolled"] = {"save": control_geometry(panel, save), "horizontal": info(panel, 0), "vertical": info(panel, 1)}
    bounds, view = report["scrolled"]["save"]
    require(0 <= bounds[0] < bounds[2] <= view[0] and 0 <= bounds[1] < bounds[3] <= view[1],
            "Scrolling cannot bring the save button fully into view")
    send_control(panel, 0x0115, 6)  # SB_TOP
    send_control(panel, 0x0114, 6)  # SB_LEFT
    report["returned"] = {"save": control_geometry(panel, save), "horizontal": info(panel, 0), "vertical": info(panel, 1)}
    require(report["returned"]["save"] == compact["save"], "Returning to the origin shifted child controls")
    send_control(panel, 0x0028, save, 1)
    bounds, view = report["revealed_focus"] = control_geometry(panel, save)
    require(0 <= bounds[0] < bounds[2] <= view[0] and 0 <= bounds[1] < bounds[3] <= view[1],
            "Navigating to a clipped settings control did not reveal it")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler", type=Path, required=True)
    parser.add_argument("--expect-exact-partial", action="store_true")
    args = parser.parse_args()
    candidate = fixture.artifact(args.scaler, "VnUpscaler.exe")
    out = fixture.PROJECT_ROOT / "work" / f"panel-check-{time.strftime('%Y%m%d-%H%M%S')}-{os.getpid()}.json"
    report = {"status": "failed", "scaler": str(candidate)}
    process = panel = None
    try:
        require(not fixture.find_window(fixture.CONTROL_CLASS, None), "VN Upscaler already has a control window")
        require(set_context(W.HANDLE(-4)), "Could not use per-monitor physical coordinates")
        process = subprocess.Popen([str(candidate)], cwd=candidate.parent, creationflags=fixture.CREATE_NO_WINDOW)

        def own_visible_window():
            window = fixture.find_window(fixture.CONTROL_CLASS, None)
            return window if window and fixture.window_pid(window) == process.pid and fixture.is_visible(window) else None

        panel = fixture.wait_for(own_visible_window, "the candidate's visible settings window")
        run(panel, report, args.expect_exact_partial)
        report["status"] = "pass"
    except (RuntimeError, OSError) as error:
        report["error"] = str(error)
    finally:
        fixture.close_ours(panel, process)
    text = json.dumps(report, ensure_ascii=False, indent=2)
    out.write_text(text + "\n", encoding="utf-8")
    print(out)
    print(text)
    return report["status"] != "pass"


if __name__ == "__main__":
    raise SystemExit(main())
