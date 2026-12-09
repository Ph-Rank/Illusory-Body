# SPDX-License-Identifier: GPL-3.0-only
"""Probe DComp pixels and cross-process hit testing without touching focus or input."""

import argparse
from contextlib import contextmanager
import ctypes as c
from ctypes import wintypes as w
import hashlib
import json
from pathlib import Path
import subprocess
import time
import uuid


def bind(lib, name, result, *parameters):
    function = getattr(lib, name)
    function.restype = result
    function.argtypes = parameters
    return function


u, g, d = c.WinDLL("user32"), c.WinDLL("gdi32"), c.WinDLL("dwmapi")
L = c.POINTER
HWND, POINT, RECT = w.HWND, w.POINT, w.RECT
window_callback = c.WINFUNCTYPE(w.BOOL, HWND, w.LPARAM)
monitor_callback = c.WINFUNCTYPE(w.BOOL, w.HMONITOR, w.HDC, L(RECT), w.LPARAM)


class MonitorInfo(c.Structure):
    _fields_ = [("size", w.DWORD), ("bounds", RECT), ("work", RECT), ("flags", w.DWORD)]


class GuiInfo(c.Structure):
    _fields_ = [("size", w.DWORD), ("flags", w.DWORD), ("active", HWND), ("focus", HWND),
                ("capture", HWND), ("menu_owner", HWND), ("move_size", HWND), ("caret", HWND), ("caret_rect", RECT)]


thread_dpi = bind(u, "SetThreadDpiAwarenessContext", c.c_void_p, c.c_void_p)
foreground = bind(u, "GetForegroundWindow", HWND)
enum_windows = bind(u, "EnumWindows", w.BOOL, window_callback, w.LPARAM)
enum_monitors = bind(u, "EnumDisplayMonitors", w.BOOL, w.HDC, L(RECT), monitor_callback, w.LPARAM)
monitor_info = bind(u, "GetMonitorInfoW", w.BOOL, w.HMONITOR, L(MonitorInfo))
gui_info = bind(u, "GetGUIThreadInfo", w.BOOL, w.DWORD, L(GuiInfo))
get_cursor = bind(u, "GetCursorPos", w.BOOL, L(POINT))
get_clip = bind(u, "GetClipCursor", w.BOOL, L(RECT))
find_window = bind(u, "FindWindowW", HWND, w.LPCWSTR, w.LPCWSTR)
window_rect = bind(u, "GetWindowRect", w.BOOL, HWND, L(RECT))
window_pid = bind(u, "GetWindowThreadProcessId", w.DWORD, HWND, L(w.DWORD))
window_class = bind(u, "GetClassNameW", c.c_int, HWND, w.LPWSTR, c.c_int)
window_visible = bind(u, "IsWindowVisible", w.BOOL, HWND)
window_style = bind(u, "GetWindowLongPtrW", c.c_ssize_t, HWND, c.c_int)
ancestor = bind(u, "GetAncestor", HWND, HWND, w.UINT)
from_point = bind(u, "WindowFromPoint", HWND, POINT)
set_window = bind(u, "SetWindowPos", w.BOOL, HWND, HWND, c.c_int, c.c_int, c.c_int, c.c_int, w.UINT)
post = bind(u, "PostMessageW", w.BOOL, HWND, w.UINT, w.WPARAM, w.LPARAM)
get_dc = bind(u, "GetDC", w.HDC, HWND)
release_dc = bind(u, "ReleaseDC", c.c_int, HWND, w.HDC)
pixel = bind(g, "GetPixel", w.COLORREF, w.HDC, c.c_int, c.c_int)
dwm_attribute = bind(d, "DwmGetWindowAttribute", c.c_long, HWND, w.DWORD, c.c_void_p, w.DWORD)

SHELL = {"Progman", "WorkerW", "SHELLDLL_DefView", "SysListView32"}
SOURCE = "VnDCompProbe.Source"
OVERLAY = "VnDCompProbe.Overlay"
NOACTIVATE = 0x0010
SHOW = 0x0040
HIDE = 0x0080
NOZORDER = 0x0004
NOMOVE = 0x0002
NOSIZE = 0x0001
RGB_SOURCE = (220, 48, 28)
RGB_CHILD = (186, 96, 40)
RGB_VISUAL = (20, 178, 224)


class UnsafeDesktop(RuntimeError):
    pass


def rect_values(rect):
    return rect.left, rect.top, rect.right, rect.bottom


def bounds(hwnd):
    rect = RECT()
    if not window_rect(hwnd, c.byref(rect)):
        raise RuntimeError("Cannot query exact fixture rectangle")
    return rect_values(rect)


def classname(hwnd):
    data = c.create_unicode_buffer(128)
    if hwnd:
        window_class(hwnd, data, len(data))
    return data.value


def pid(hwnd):
    out = w.DWORD()
    window_pid(hwnd, c.byref(out))
    return out.value


def state():
    active = GuiInfo(size=c.sizeof(GuiInfo))
    here, clip = POINT(), RECT()
    started = foreground()
    if not gui_info(0, c.byref(active)) or not get_cursor(c.byref(here)) or not get_clip(c.byref(clip)):
        raise UnsafeDesktop("Cannot inspect foreground focus, cursor and clipping without modifying them")
    if not started or not active.focus or active.capture or active.menu_owner or active.move_size:
        raise UnsafeDesktop("Foreground is unsettled or a mouse capture, menu or resize is active")
    if started != foreground():
        raise UnsafeDesktop("Foreground changed during validation")
    return {"foreground": started, "focus": active.focus, "cursor": (here.x, here.y), "clip": rect_values(clip)}


def checked_state(expected):
    actual = state()
    if actual != expected:
        raise UnsafeDesktop("Existing foreground, focus, pointer or clip changed during passive probe")
    return actual


def intersects(a, b):
    return a[0] < b[2] and a[2] > b[0] and a[1] < b[3] and a[3] > b[1]


def occupied():
    results = []

    @window_callback
    def add(hwnd, unused):
        del unused
        if not window_visible(hwnd) or classname(hwnd) in SHELL:
            return True
        cloak = w.DWORD()
        if dwm_attribute(hwnd, 14, c.byref(cloak), c.sizeof(cloak)) == 0 and cloak.value:
            return True
        rect = RECT()
        if dwm_attribute(hwnd, 9, c.byref(rect), c.sizeof(rect)) == 0 or window_rect(hwnd, c.byref(rect)):
            results.append(rect_values(rect))
        return True

    if not enum_windows(add, 0):
        raise UnsafeDesktop("Cannot enumerate visible top-level rectangles")
    return results


def safe_rectangle(initial):
    work_areas = []

    @monitor_callback
    def add(monitor, dc, rect, unused):
        del dc, rect, unused
        info = MonitorInfo(size=c.sizeof(MonitorInfo))
        if monitor_info(monitor, c.byref(info)):
            work_areas.append(rect_values(info.work))
        return True

    if not enum_monitors(None, None, add, 0):
        raise UnsafeDesktop("Cannot enumerate physical monitor work areas")
    covers = occupied()
    px, py = initial["cursor"]
    covers.append((px - 28, py - 28, px + 29, py + 29))
    width, height = 224, 160
    for left, top, right, bottom in work_areas:
        for x in range(right - width - 12, left + 11, -48):
            for y in range(bottom - height - 12, top + 11, -48):
                region = x, y, x + width, y + height
                if any(intersects(region, cover) for cover in covers):
                    continue
                grid = ((gx, gy) for gx in range(x, x + width, 24) for gy in range(y, y + height, 24))
                if all(classname(ancestor(from_point(POINT(gx, gy)), 2)) in SHELL for gx, gy in grid):
                    checked_state(initial)
                    return region
    raise UnsafeDesktop("No unused shell-owned rectangle found; foreground and existing windows left unchanged")


def wait_for(predicate, timeout=4):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        result = predicate()
        if result:
            return result
        time.sleep(.04)
    return None


@contextmanager
def fixture(runner, work, mode, geometry, window_kind):
    title = f"Vn Layered Probe {uuid.uuid4().hex}"
    stdout, stderr = (work / f"{mode}.{stream}.txt" for stream in ("stdout", "stderr"))
    with stdout.open("wb") as output, stderr.open("wb") as error:
        process = subprocess.Popen([str(runner), mode, title, *(str(value) for value in geometry)],
                                   cwd=work, stdout=output, stderr=error, creationflags=subprocess.CREATE_NO_WINDOW)
        window = None
        try:
            def read_fixture():
                if process.poll() is not None:
                    raise RuntimeError(f"{mode} exited: {stderr.read_text(errors='replace').strip()}")
                handle = find_window(window_kind, title)
                if handle and window_visible(handle):
                    if pid(handle) != process.pid:
                        raise UnsafeDesktop("Unexpected window owner for unique fixture title")
                    return handle
                return None

            window = wait_for(read_fixture)
            if not window:
                raise RuntimeError(f"No validated {mode} HWND appeared")
            yield window, process.pid
        finally:
            if window and pid(window) == process.pid:
                post(window, 0x0010, 0, 0)  # WM_CLOSE on only the owned fixture.
            try:
                process.wait(timeout=2)
            except subprocess.TimeoutExpired:
                process.terminate()
                process.wait(timeout=3)


def sample_at(x, y):
    dc = get_dc(None)
    if not dc:
        raise RuntimeError("GetDC desktop RGB sample failed")
    try:
        color = pixel(dc, x, y)
        if color == 0xFFFFFFFF:
            raise RuntimeError("GetPixel failed")
        return tuple((color >> shift) & 255 for shift in (0, 8, 16))
    finally:
        release_dc(None, dc)


def matches(color, expected):
    return all(abs(actual - target) <= 2 for actual, target in zip(color, expected))


def sample_points(geometry):
    x, y, width, height = geometry
    return ((x + width // 6, y + height // 6), (x + width // 2, y + height // 2),
            (x + 5 * width // 6, y + 5 * height // 6))


def measure(initial, geometry, expected_rgb):
    points = sample_points(geometry)

    def sample():
        checked_state(initial)
        rgb = [sample_at(*point) for point in points]
        return rgb if all(matches(value, target) for value, target in zip(rgb, expected_rgb)) else None

    rgb = wait_for(sample)
    if rgb is None:
        raise RuntimeError(f"Expected RGB was not composed at the safe test points: {expected_rgb}")
    observations = []
    for point, value in zip(points, rgb):
        hit = from_point(POINT(*point))
        root = ancestor(hit, 2)
        observations.append({"point": point, "rgb": value, "hit": hit, "hit_class": classname(hit),
                             "root": root, "root_pid": pid(root)})
    checked_state(initial)
    return observations


def require_hit(samples, source, process):
    if any(item["root"] != source or item["root_pid"] != process for item in samples):
        raise ValueError("Layered visual blocked a source hit in another process")
    if samples[1]["hit_class"] != "VnDCompProbe.Child":
        raise ValueError("The source child did not receive the center hit")


def align(window, geometry, visible):
    flags = NOACTIVATE | (SHOW if visible else HIDE)
    if not set_window(window, None, *geometry, flags):
        raise RuntimeError("Cannot align exact owned test window")


def run(runner, work, initial, result):
    left, top, right, bottom = safe_rectangle(initial)
    result.update(reserved_work_area=[left, top, right, bottom], preexisting_input_state=initial)
    start = left + 8, top + 8, 142, 90
    moved = left + 23, top + 19, 183, 120
    source_colors = RGB_SOURCE, RGB_CHILD, RGB_SOURCE
    visual_colors = (RGB_VISUAL,) * 3
    with fixture(runner, work, "source", start, SOURCE) as (source, source_pid):
        result["source"] = {"hwnd": source, "pid": source_pid, "reported_bounds": bounds(source)}
        reference = measure(initial, start, source_colors)
        require_hit(reference, source, source_pid)
        result["source_only"] = reference
        for mode in ("gdi-opaque", "dcomp-opaque", "dcomp-ht", "dcomp-through"):
            with fixture(runner, work, mode, start, OVERLAY) as (overlay, overlay_pid):
                if overlay_pid == source_pid or bounds(overlay) != bounds(source):
                    raise ValueError("Overlay was not aligned across separate processes")
                observations = measure(initial, start, visual_colors)
                result[mode] = {"hwnd": overlay, "pid": overlay_pid, "style": window_style(overlay, -20),
                                "observations": observations}
                if mode == "gdi-opaque" and any(point["root"] != overlay for point in observations):
                    raise ValueError("The ordinary opaque-window control did not intercept the hit test")
                if mode != "dcomp-through":
                    continue
                mask = 0x80000 | 0x20 | 0x8000000 | 0x200000
                if window_style(overlay, -20) & mask != mask:
                    raise ValueError("The DComp layered pass-through styles were not enabled")
                require_hit(observations, source, source_pid)
                checked_state(initial)
                if not set_window(overlay, None, 0, 0, 0, 0, NOACTIVATE | HIDE | NOZORDER | NOMOVE | NOSIZE):
                    raise RuntimeError("Cannot hide owned stale overlay before resize")
                align(source, moved, True)
                require_hit(measure(initial, moved, source_colors), source, source_pid)
                align(overlay, moved, True)
                if bounds(overlay) != bounds(source):
                    raise ValueError("Resized overlay does not align with exact source")
                resized = measure(initial, moved, visual_colors)
                require_hit(resized, source, source_pid)
                result[mode]["after_resize"] = {"bounds": bounds(overlay), "observations": resized}
                old = POINT(start[0] + 4, start[1] + 4)
                stale = ancestor(from_point(old), 2)
                if stale in (overlay, source):
                    raise ValueError("A stale old-rectangle window still hit after move/resize")
    result["after_cleanup"] = checked_state(initial)
    result["source_window_events"] = (work / "source.stdout.txt").read_text(errors="replace").splitlines()
    if result["source_window_events"]:
        raise UnsafeDesktop("A source focus or input event occurred during the passive probe")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    runner = args.runner.resolve(strict=True)
    work = args.work.resolve()
    work.mkdir(parents=True)
    report = {"scope": "passive only, no input injection or foreground changes", "runner": str(runner),
              "sha256": hashlib.sha256(runner.read_bytes()).hexdigest()}
    previous_dpi = thread_dpi(c.c_void_p(-4))
    try:
        if not previous_dpi:
            raise UnsafeDesktop("Cannot establish per-monitor-aware physical pixel sampling")
        run(runner, work, state(), report)
        report["status"] = "pass"
        status = 0
    except UnsafeDesktop as error:
        report.update(status="blocked", reason=str(error))
        status = 2
    except (OSError, RuntimeError, ValueError) as error:
        report.update(status="fail", reason=str(error))
        status = 1
    finally:
        if previous_dpi:
            thread_dpi(previous_dpi)
    result = work / "result.json"
    result.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(result)
    return status


if __name__ == "__main__":
    raise SystemExit(main())
