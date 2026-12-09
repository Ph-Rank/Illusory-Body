"""Replay standard mouse messages against an exact VN Upscaler test instance."""

import argparse
import ctypes as C
import ctypes.wintypes as W
from collections import deque
import json
from pathlib import Path
import sys
import time


SCALING_CLASS = "VN_Upscaler_Scaling"
RENDERER_CLASS = "VN_Upscaler_Renderer"
SCALING_TITLE = "VN Upscaler"
FIXTURE_CLASS = "VNUpscalerOriginalFixture"
FIXTURE_TITLES = {"VN Engine Fixture [GDI]", "VN Engine Fixture [D3D9]", "VN Engine Fixture [D3D11]"}
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
WM_MOUSEMOVE = 0x0200
WM_LBUTTONDOWN = 0x0201
WM_LBUTTONUP = 0x0202
WM_RBUTTONDOWN = 0x0204
WM_RBUTTONUP = 0x0205
WM_MOUSEWHEEL = 0x020A
POINTER_EVENTS = {"left-down", "left-up", "right-down", "right-up", "wheel"}

user32 = C.WinDLL("user32", use_last_error=True)
kernel32 = C.WinDLL("kernel32", use_last_error=True)


def bind(dll, name, result, *arguments):
    entry = getattr(dll, name)
    entry.restype = result
    entry.argtypes = list(arguments)
    return entry


get_class = bind(user32, "GetClassNameW", C.c_int, W.HWND, W.LPWSTR, C.c_int)
get_title = bind(user32, "GetWindowTextW", C.c_int, W.HWND, W.LPWSTR, C.c_int)
is_visible = bind(user32, "IsWindowVisible", W.BOOL, W.HWND)
is_window = bind(user32, "IsWindow", W.BOOL, W.HWND)
get_pid = bind(user32, "GetWindowThreadProcessId", W.DWORD, W.HWND, C.POINTER(W.DWORD))
get_property = bind(user32, "GetPropW", W.HANDLE, W.HWND, W.LPCWSTR)
find_child = bind(user32, "FindWindowExW", W.HWND, W.HWND, W.HWND, W.LPCWSTR, W.LPCWSTR)
get_client_rect = bind(user32, "GetClientRect", W.BOOL, W.HWND, C.POINTER(W.RECT))
client_to_screen = bind(user32, "ClientToScreen", W.BOOL, W.HWND, C.POINTER(W.POINT))
screen_to_client = bind(user32, "ScreenToClient", W.BOOL, W.HWND, C.POINTER(W.POINT))
get_cursor = bind(user32, "GetCursorPos", W.BOOL, C.POINTER(W.POINT))
set_cursor = bind(user32, "SetCursorPos", W.BOOL, C.c_int, C.c_int)
get_foreground = bind(user32, "GetForegroundWindow", W.HWND)
window_from_point = bind(user32, "WindowFromPoint", W.HWND, W.POINT)
is_child = bind(user32, "IsChild", W.BOOL, W.HWND, W.HWND)
post_message = bind(user32, "PostMessageW", W.BOOL, W.HWND, W.UINT, W.WPARAM, W.LPARAM)
set_thread_dpi = bind(user32, "SetThreadDpiAwarenessContext", W.HANDLE, W.HANDLE)
logical_to_physical = bind(
    user32, "LogicalToPhysicalPointForPerMonitorDPI", W.BOOL, W.HWND, C.POINTER(W.POINT)
)
open_process = bind(kernel32, "OpenProcess", W.HANDLE, W.DWORD, W.BOOL, W.DWORD)
query_image = bind(
    kernel32, "QueryFullProcessImageNameW", W.BOOL, W.HANDLE, W.DWORD, W.LPWSTR, C.POINTER(W.DWORD)
)
close_handle = bind(kernel32, "CloseHandle", W.BOOL, W.HANDLE)
ENUM_PROC = C.WINFUNCTYPE(W.BOOL, W.HWND, W.LPARAM)
enum_windows = bind(user32, "EnumWindows", W.BOOL, ENUM_PROC, W.LPARAM)

class MouseInput(C.Structure):
    _fields_ = (
        ("dx", W.LONG), ("dy", W.LONG), ("mouse_data", W.DWORD),
        ("flags", W.DWORD), ("time", W.DWORD), ("extra_info", C.c_size_t),
    )


class Input(C.Structure):
    # MOUSEINPUT is the largest member of the native INPUT union.
    _fields_ = (("kind", W.DWORD), ("mouse", MouseInput))


send_input = bind(user32, "SendInput", W.UINT, W.UINT, C.POINTER(Input), C.c_int)
MOUSEEVENTF_WHEEL = 0x0800


def require(condition, description):
    if not condition:
        raise RuntimeError(description)


def win_check(result, description):
    if not result:
        raise RuntimeError(f"{description}: {C.WinError(C.get_last_error())}")


def window_string(api, handle):
    out = C.create_unicode_buffer(256)
    api(handle, out, len(out))
    return out.value


def window_pid(handle):
    pid = W.DWORD()
    win_check(get_pid(handle, C.byref(pid)), "GetWindowThreadProcessId")
    return pid.value


def window_image(handle):
    process = open_process(PROCESS_QUERY_LIMITED_INFORMATION, False, window_pid(handle))
    win_check(process, "OpenProcess")
    try:
        buffer = C.create_unicode_buffer(32768)
        length = W.DWORD(len(buffer))
        win_check(query_image(process, 0, buffer, C.byref(length)), "QueryFullProcessImageNameW")
        return Path(buffer.value)
    finally:
        close_handle(process)


def locate_scaler(path):
    candidates = []

    @ENUM_PROC
    def select(handle, _):
        if window_string(get_class, handle) == SCALING_CLASS:
            if is_visible(handle) and window_string(get_title, handle) == SCALING_TITLE:
                candidates.append(handle)
        return True

    win_check(enum_windows(select, 0), "EnumWindows")
    exact = [handle for handle in candidates if window_image(handle).samefile(path)]
    require(len(exact) == 1, f"expected one visible streaming output from the exact fork executable, got {len(exact)}")
    return exact[0]


def geometry(rect):
    ints = tuple(int(value) for value in rect)
    require(ints[0] < ints[2] and ints[1] < ints[3], f"invalid geometry {ints}")
    return ints


def property_rect(handle, prefix):
    return geometry(
        C.c_ssize_t(get_property(handle, f"Magpie.{prefix}{edge}") or 0).value
        for edge in ("Left", "Top", "Right", "Bottom")
    )


def client_bounds(handle):
    rect = W.RECT()
    win_check(get_client_rect(handle, C.byref(rect)), "GetClientRect")
    first = W.POINT(rect.left, rect.top)
    last = W.POINT(rect.right, rect.bottom)
    win_check(client_to_screen(handle, C.byref(first)), "ClientToScreen")
    win_check(client_to_screen(handle, C.byref(last)), "ClientToScreen")
    return geometry((first.x, first.y, last.x, last.y))


def inside(point, rect):
    x, y = point
    left, top, right, bottom = rect
    return left <= x < right and top <= y < bottom


def map_axis(value, start, stop, target_start, target_stop):
    span = stop - start - 1
    target_span = target_stop - target_start - 1
    return target_start + (
        ((value - start) * target_span + span // 2) // span if span else target_span // 2
    )


def map_point(point, source, output):
    require(inside(point, source), f"fixture test point {point} outside captured source {source}")
    return (
        map_axis(point[0], source[0], source[2], output[0], output[2]),
        map_axis(point[1], source[1], source[3], output[1], output[3]),
    )


def fixture_screen(handle, ready, point):
    logical = W.POINT(ready["left"] + point[0], ready["top"] + point[1])
    win_check(logical_to_physical(handle, C.byref(logical)), "LogicalToPhysicalPointForPerMonitorDPI")
    return logical.x, logical.y


def cursor_position():
    point = W.POINT()
    win_check(get_cursor(C.byref(point)), "GetCursorPos")
    return point.x, point.y


def packed(point):
    x, y = point
    require(-32768 <= x < 32768 and -32768 <= y < 32768, f"Win32 LPARAM overflow {point}")
    return (x & 0xFFFF) | ((y & 0xFFFF) << 16)


def send(receiver, event, flag, screen, *, wheel=False):
    position = W.POINT(*screen)
    if not wheel:
        win_check(screen_to_client(receiver, C.byref(position)), "ScreenToClient")
    win_check(post_message(receiver, event, flag, packed((position.x, position.y))), "PostMessageW")


class FixtureLog:
    def __init__(self, stream, pid):
        self.stream = stream
        self.pid = pid
        self.pending = deque()

    def read(self):
        rows = []
        while True:
            pos = self.stream.tell()
            raw = self.stream.readline()
            if not raw.endswith(b"\n"):
                self.stream.seek(pos)
                return rows
            row = json.loads(raw)
            if row["pid"] == self.pid:
                rows.append(row)

    def pointer_events(self):
        self.pending.extend(row for row in self.read() if row["event"] in POINTER_EVENTS)
        return self.pending

    def expected(self, event, *, point, target, wheel=None):
        deadline = time.monotonic() + 2
        while time.monotonic() < deadline:
            if self.pointer_events():
                row = self.pending.popleft()
                require(row["event"] == event, f"unexpected fixture input {row}")
                require(
                    abs(row["x"] - point[0]) <= 1 and abs(row["y"] - point[1]) <= 1,
                    f"fixture coordinate differs from expected {point}: {row}",
                )
                require(row["inside"] and row["target"] == target, f"wrong fixture target: {row}")
                if wheel is not None:
                    require(row["wheel"] == wheel, f"wrong fixture wheel delta: {row}")
                return row
            time.sleep(0.015)
        raise RuntimeError(f"fixture did not record {event} at {point} within 2 seconds")

    def ensure_no_pointer_events(self, timeout, description):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            unexpected = self.pointer_events()
            require(not unexpected, f"{description}: {list(unexpected)}")
            time.sleep(0.015)

def make_plan(scaler, fixture, latest):
    source = property_rect(scaler, "Src")
    output = property_rect(scaler, "Dest")
    renderer = find_child(scaler, None, RENDERER_CLASS, None) or scaler
    bounds = client_bounds(renderer)
    require(
        inside((output[0], output[1]), bounds) and inside((output[2] - 1, output[3] - 1), bounds),
        f"output rectangle {output} outside renderer client bounds {bounds}",
    )
    positions = []
    for row, y_ratio in enumerate((20, 50, 80)):
        for column, x_ratio in enumerate((20, 50, 80)):
            point = (latest["width"] * x_ratio // 100, latest["height"] * y_ratio // 100)
            screen = map_point(fixture_screen(fixture, latest, point), source, output)
            hit = window_from_point(W.POINT(*screen))
            positions.append({
                "target": row * 3 + column + 1,
                "fixture_point": point,
                "output_screen": screen,
                "preview_hit_at_point": bool(hit and (hit == renderer or hit == scaler or is_child(scaler, hit))),
            })

    center_x = (output[0] + output[2]) // 2
    center_y = (output[1] + output[3]) // 2
    edge_points = (
        (output[0] - 2, center_y),
        (output[2] + 1, center_y),
        (center_x, output[1] - 2),
        (center_x, output[3] + 1),
    )
    bars = [point for point in edge_points if inside(point, bounds) and not inside(point, output)]
    return renderer, {
        "test": "synthetic HWND messages only",
        "scaler_hwnd": scaler,
        "source_hwnd": fixture,
        "renderer_hwnd": renderer,
        "source_rect": source,
        "output_rect": output,
        "renderer_client_screen_rect": bounds,
        "plan": positions,
        "bar_points": bars,
        "source_dpi": latest["dpi"],
        "source_legacy_dpi": latest["legacy_dpi"],
        "source_renderer": latest["renderer"],
    }


def replay(renderer, fixture, log, report, require_bars, route_only):
    require(get_foreground() == fixture, "the exact fixture must already be the foreground window")
    require(not require_bars or report["bar_points"], "no letterbox bars in this configuration")
    report["physical_hit_test_pass"] = all(p["preview_hit_at_point"] for p in report["plan"])
    require(
        route_only or report["physical_hit_test_pass"],
        "the preview/body is not the actual screen hit target at all projected grid positions",
    )
    cursor_before = cursor_position()
    captures = report["fixture_events"] = []

    def click(position, press, lift, flag, prefix):
        point = position["fixture_point"]
        target = position["target"]
        screen = position["output_screen"]
        send(renderer, WM_MOUSEMOVE, 0, screen)
        send(renderer, press, flag, screen)
        captures.append(log.expected(f"{prefix}-down", point=point, target=target))
        log.ensure_no_pointer_events(0.035, "fixture received unexpected input before button release")
        send(renderer, lift, 0, screen)
        captures.append(log.expected(f"{prefix}-up", point=point, target=target))

    for position in report["plan"]:
        click(position, WM_LBUTTONDOWN, WM_LBUTTONUP, 1, "left")

    center = report["plan"][4]
    click(center, WM_RBUTTONDOWN, WM_RBUTTONUP, 2, "right")
    for delta in (120, -120):
        send(renderer, WM_MOUSEWHEEL, (delta & 0xFFFF) << 16, center["output_screen"], wheel=True)
        captures.append(log.expected("wheel", point=center["fixture_point"], target=5, wheel=delta))

    for bar in report["bar_points"]:
        send(renderer, WM_MOUSEMOVE, 0, bar)
        send(renderer, WM_LBUTTONDOWN, 1, bar)
        send(renderer, WM_LBUTTONUP, 0, bar)
        send(renderer, WM_MOUSEWHEEL, 120 << 16, bar, wheel=True)
    if report["bar_points"]:
        log.ensure_no_pointer_events(0.3, "letterbox input reached the fixture")

    report["cursor_before"] = cursor_before
    report["cursor_after"] = cursor_position()
    def observed_cursor(row):
        if "physical_cursor_x" in row and "physical_cursor_y" in row:
            return row["physical_cursor_x"], row["physical_cursor_y"]
        require(not report["source_legacy_dpi"], "legacy fixture must log the physical cursor position")
        return row["cursor_x"], row["cursor_y"]

    report["cursor_same_in_every_sample"] = (
        report["cursor_after"] == cursor_before
        and all(observed_cursor(row) == cursor_before for row in captures)
    )
    require(report["cursor_same_in_every_sample"], "cursor changed during replay, possibly due to external input")


def os_wheel(scaler, renderer, fixture, log, report):
    # This opt-in test uses a real Windows input event, only while our own
    # preview is hit-testable and the known source fixture owns foreground.
    data = report["os_wheel"] = {"status": "failed"}
    center = report["plan"][4]
    point = tuple(center["output_screen"])

    def verify_destination():
        hit = window_from_point(W.POINT(*point))
        require(is_visible(scaler) and hit in {scaler, renderer}, "OS wheel point does not hit exact preview")
        require(get_property(scaler, "Magpie.SrcHWND") == fixture, "OS wheel source HWND changed")
        require(get_foreground() == fixture, "OS wheel requires original fixture foreground")

    verify_destination()
    before = cursor_position()
    data["cursor_before"] = before
    data["pointer_at_wheel"] = point
    moved_pointer = False
    try:
        if before != point:
            win_check(set_cursor(*point), "SetCursorPos to exact fixture preview")
            moved_pointer = True
        time.sleep(0.04)
        verify_destination()
        require(cursor_position() == point, "pointer moved before OS wheel test")
        log.ensure_no_pointer_events(0.05, "unexpected external button input before OS wheel")
        verify_destination()
        require(cursor_position() == point, "pointer moved during OS wheel test")
        original_wheel = Input(0, MouseInput(0, 0, 120, MOUSEEVENTF_WHEEL, 0, 0))
        win_check(send_input(1, C.byref(original_wheel), C.sizeof(original_wheel)) == 1, "SendInput wheel")
        actual = log.expected("wheel", point=center["fixture_point"], target=5, wheel=120)
        data["event"] = actual
        require(
            (actual.get("physical_cursor_x"), actual.get("physical_cursor_y")) == point,
            "OS wheel did not leave the pointer at its preview position",
        )
        log.ensure_no_pointer_events(0.16, "duplicate OS wheel delivery")
        data["status"] = "pass"
    finally:
        data["cursor_after_delivery"] = cursor_position()
        if moved_pointer and data["cursor_after_delivery"] == point:
            data["restore_cursor_ok"] = bool(set_cursor(*before))
        data["cursor_after_cleanup"] = cursor_position()


def drive_e_path(raw, *, existing):
    path = Path(raw).resolve(strict=existing)
    require(path.drive.casefold() == "e:", f"expected an E drive path: {path}")
    return path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler-exe", required=True, help="Exact fork executable on E:")
    parser.add_argument("--fixture-exe", required=True, help="Exact test fixture executable on E:")
    parser.add_argument("--fixture-log", required=True, help="Fixture log containing its ready entry")
    parser.add_argument("--output", help="Optional new JSON result file on E:")
    parser.add_argument("--replay", action="store_true", help="Explicitly send mouse messages to verified fork")
    parser.add_argument("--os-wheel", action="store_true",
                        help="Opt in to one Windows wheel input over the verified focus-owned preview")
    parser.add_argument("--require-bars", action="store_true", help="Require at least one actual letterbox bar")
    parser.add_argument("--expect-poll-divergence", action="store_true",
                        help="Show the separate behavior of a fixture that reads the real cursor")
    parser.add_argument("--route-only", action="store_true",
                        help="Run synthetic replay despite masked hit points, preserving failed hit diagnostics")
    args = parser.parse_args()
    if args.os_wheel and not args.replay:
        parser.error("--os-wheel requires --replay")
    report = {"status": "failed", "test": "synthetic HWND messages only"}
    output = None
    try:
        if args.output:
            output_path = drive_e_path(args.output, existing=False)
            output = output_path.open("x", encoding="utf-8")
        win_check(set_thread_dpi(W.HANDLE(-4)), "SetThreadDpiAwarenessContext per-monitor V2")
        scaler = locate_scaler(drive_e_path(args.scaler_exe, existing=True))
        fixture = get_property(scaler, "Magpie.SrcHWND")
        require(fixture and is_window(fixture), "live scaler has no source property")
        require(window_string(get_class, fixture) == FIXTURE_CLASS, "source class does not identify the test fixture")
        require(window_string(get_title, fixture) in FIXTURE_TITLES, "source title does not identify the test fixture")
        require(window_image(fixture).samefile(drive_e_path(args.fixture_exe, existing=True)), "fixture image mismatch")
        with drive_e_path(args.fixture_log, existing=True).open("rb") as stream:
            log = FixtureLog(stream, window_pid(fixture))
            geometry_events = [
                row for row in log.read()
                if row["event"] in {"ready", "move", "size"} and row["hwnd"] == fixture
            ]
            require(any(row["event"] == "ready" for row in geometry_events), "fixture ready event not found")
            renderer, report_plan = make_plan(scaler, fixture, geometry_events[-1])
            report.update(report_plan)
            if args.replay:
                replay(renderer, fixture, log, report, args.require_bars, args.route_only)
                if args.expect_poll_divergence:
                    clicks = [row for row in report["fixture_events"] if row["event"] == "left-up"]
                    require(all("effective_target" in row for row in clicks), "fixture did not log polled targets")
                    mismatch_count = sum(row["effective_target"] != row["target"] for row in clicks)
                    report["polled_clicks_different_from_message"] = mismatch_count
                    require(mismatch_count > 0, "polled cursor did not expose a transport difference")
                if args.os_wheel:
                    report["test"] = "synthetic HWND replay and one Windows wheel event"
                    os_wheel(scaler, renderer, fixture, log, report)
                report["status"] = "pass" if report["physical_hit_test_pass"] else "synthetic-route-pass"
            else:
                report["status"] = "discovery"
    except (OSError, RuntimeError, ValueError, KeyError) as error:
        report["error"] = str(error)
    finally:
        serialized = json.dumps(report, ensure_ascii=False, indent=2)
        if output is not None:
            with output:
                output.write(serialized + "\n")
        print(serialized)
    return 1 if report["status"] == "failed" else 0


if __name__ == "__main__":
    sys.exit(main())
