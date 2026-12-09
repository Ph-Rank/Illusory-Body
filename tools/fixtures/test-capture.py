"""Exercise a local upscaler on original fixture windows and sample its output."""
import argparse
import ctypes as c
import ctypes.wintypes as w
import hashlib
import json
import os
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WORK = ROOT / "work" / "fixtures"
NATIVE_FIXTURES = WORK / "bin"
FIXTURE_SCRIPTS = Path(__file__).resolve().parent
PREVIEW_CLASS = "VN_Upscaler_Scaling"
RENDERER_CLASS = "VN_Upscaler_Renderer"
PANEL_CLASS = "VN_Upscaler_Control"
NATIVE_CLASS = "VNUpscalerOriginalFixture"
CANVAS_CLASS = "VNUpscalerOriginalFixtureCanvas"
CANVAS_TITLE = "VN Engine Fixture Canvas"
CHROMIUM_CONTENT_CLASS = "Chrome_RenderWidgetHostHWND"
MODAL_TITLE = "VN Engine Fixture [Owned Modal]"
KIR_EVENT = re.compile(r"VN_FIXTURE ([a-z-]+)([^\r\n]*)")
KIR_FIELD = re.compile(r"([a-z_]+)=(-?\d+|[a-z-]+)")
SUIKA_EVENT = re.compile(rb"fixture (\d+) ([a-z-]+) (-?\d+) (-?\d+) (-?\d+)")
REAL_ENGINES = {
    "renpy": ("run-renpy.py", "SDL_app", "VN Engine Fixture [RenPy]"),
    "kirikiri": ("run-kirikiri.py", "TVPMainWindow", "VN Engine Fixture [KirikiriZ]"),
    "godot-vulkan": ("run-godot.py", "Engine", "VN Engine Fixture [Godot] (DEBUG)"),
    "godot-d3d12": ("run-godot.py", "Engine", "VN Engine Fixture [Godot] (DEBUG)"),
    "godot-opengl": ("run-godot.py", "Engine", "VN Engine Fixture [Godot] (DEBUG)"),
    "tyrano": ("run-tyrano.py", "Chrome_WidgetWin_1", "VN Engine Fixture [TyranoScript]"),
    "onscripter": ("launch-onscripter.py", "SDL_app", "VN Engine Fixture [ONScripter]"),
    "nscripter": ("run-nscripter.py", "NScripter", "VN Engine Fixture [NScripter]"),
    "suika3": ("run-suika3.py", "AppMain", "VN Engine Fixture [Suika3]"),
    "axmol": ("run-axmol.py", "GLFW30", "VN Engine Fixture [Axmol]"),
}
GODOT_DRIVERS = {"godot-vulkan": "vulkan", "godot-d3d12": "d3d12", "godot-opengl": "opengl3"}

user32 = c.WinDLL("user32")
kernel32 = c.WinDLL("kernel32")
EnumWindow = c.WINFUNCTYPE(w.BOOL, w.HWND, w.LPARAM)


class MouseInput(c.Structure):
    _fields_ = [
        ("dx", w.LONG), ("dy", w.LONG), ("mouseData", w.DWORD), ("dwFlags", w.DWORD),
        ("time", w.DWORD), ("dwExtraInfo", c.c_size_t),
    ]


class Input(c.Structure):
    # The Win32 INPUT union's longest member is MOUSEINPUT.
    _fields_ = [("type", w.DWORD), ("mouse", MouseInput)]


class GuiThreadInfo(c.Structure):
    _fields_ = [
        ("size", w.DWORD), ("flags", w.DWORD), ("active", w.HWND), ("focus", w.HWND),
        ("capture", w.HWND), ("menu_owner", w.HWND), ("move_size", w.HWND), ("caret", w.HWND),
        ("caret_rect", w.RECT),
    ]


def bind(name, result, *parameters, dll=user32):
    fn = getattr(dll, name)
    fn.restype = result
    fn.argtypes = list(parameters)
    return fn


enum_windows = bind("EnumWindows", w.BOOL, EnumWindow, w.LPARAM)
pid_of = bind("GetWindowThreadProcessId", w.DWORD, w.HWND, c.POINTER(w.DWORD))
window_class = bind("GetClassNameW", c.c_int, w.HWND, w.LPWSTR, c.c_int)
window_caption = bind("GetWindowTextW", c.c_int, w.HWND, w.LPWSTR, c.c_int)
window_visible = bind("IsWindowVisible", w.BOOL, w.HWND)
get_prop = bind("GetPropW", w.HANDLE, w.HWND, w.LPCWSTR)
post = bind("PostMessageW", w.BOOL, w.HWND, w.UINT, w.WPARAM, w.LPARAM)
foreground = bind("GetForegroundWindow", w.HWND)
find_window_child = bind("FindWindowExW", w.HWND, w.HWND, w.HWND, w.LPCWSTR, w.LPCWSTR)
screen_to_client = bind("ScreenToClient", w.BOOL, w.HWND, c.POINTER(w.POINT))
client_to_screen = bind("ClientToScreen", w.BOOL, w.HWND, c.POINTER(w.POINT))
from_point = bind("WindowFromPoint", w.HWND, w.POINT)
get_cursor = bind("GetCursorPos", w.BOOL, c.POINTER(w.POINT))
set_cursor = bind("SetCursorPos", w.BOOL, c.c_int, c.c_int)
get_root_window = bind("GetAncestor", w.HWND, w.HWND, w.UINT)
get_key_state = bind("GetAsyncKeyState", w.SHORT, c.c_int)
send_input = bind("SendInput", w.UINT, w.UINT, c.POINTER(Input), c.c_int)
set_dpi = bind("SetProcessDpiAwarenessContext", w.BOOL, w.HANDLE)
get_dpi = bind("GetDpiForWindow", w.UINT, w.HWND)
get_client_rect = bind("GetClientRect", w.BOOL, w.HWND, c.POINTER(w.RECT))
get_window_rect = bind("GetWindowRect", w.BOOL, w.HWND, c.POINTER(w.RECT))
get_window = bind("GetWindow", w.HWND, w.HWND, w.UINT)
window_enabled = bind("IsWindowEnabled", w.BOOL, w.HWND)
set_window_pos = bind("SetWindowPos", w.BOOL, w.HWND, w.HWND, c.c_int, c.c_int, c.c_int, c.c_int, w.UINT)
show_async = bind("ShowWindowAsync", w.BOOL, w.HWND, c.c_int)
dialog_item = bind("GetDlgItem", w.HWND, w.HWND, c.c_int)
child_id = bind("GetDlgCtrlID", c.c_int, w.HWND)
send_timeout = bind("SendMessageTimeoutW", w.LPARAM, w.HWND, w.UINT, w.WPARAM, w.LPARAM,
                    w.UINT, w.UINT, c.POINTER(c.c_size_t))
open_process = bind("OpenProcess", w.HANDLE, w.DWORD, w.BOOL, w.DWORD, dll=kernel32)
process_image = bind("QueryFullProcessImageNameW", w.BOOL, w.HANDLE, w.DWORD, w.LPWSTR,
                     c.POINTER(w.DWORD), dll=kernel32)
wait_for_process = bind("WaitForSingleObject", w.DWORD, w.HANDLE, w.DWORD, dll=kernel32)
terminate_process = bind("TerminateProcess", w.BOOL, w.HANDLE, w.UINT, dll=kernel32)
close_handle = bind("CloseHandle", w.BOOL, w.HANDLE, dll=kernel32)
gui_thread_info = bind("GetGUIThreadInfo", w.BOOL, w.DWORD, c.POINTER(GuiThreadInfo))


def list_windows(pid):
    results = []

    @EnumWindow
    def collect(hwnd, _):
        owner = w.DWORD()
        pid_of(hwnd, c.byref(owner))
        if owner.value == pid:
            cls = c.create_unicode_buffer(256)
            title = c.create_unicode_buffer(256)
            window_class(hwnd, cls, len(cls))
            window_caption(hwnd, title, len(title))
            results.append({
                "hwnd": hwnd,
                "class": cls.value,
                "title": title.value,
                "visible": bool(window_visible(hwnd)),
            })
        return True

    enum_windows(collect, 0)
    return results


def await_window(pid, condition, seconds):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        for item in list_windows(pid):
            if condition(item):
                return item
        time.sleep(0.1)
    raise RuntimeError(f"no expected window for process {pid}")


def close_process(process):
    if process.poll() is not None:
        return
    for window in list_windows(process.pid):
        if window["class"] not in {"IME", "MSCTFIME UI", "tooltips_class32"}:
            post(window["hwnd"], 0x10, 0, 0)  # WM_CLOSE
    try:
        process.wait(timeout=4)
    except subprocess.TimeoutExpired:
        process.terminate()
        process.wait(timeout=4)


def e_executable(path):
    resolved = Path(path).resolve(strict=True)
    if resolved.drive.upper() != "E:" or resolved.suffix.lower() != ".exe":
        raise ValueError(f"expected an executable on E: {resolved}")
    return resolved


def pin_fixture_process(pid, executable):
    rights = 0x00100000 | 0x1000 | 0x0001  # Synchronize, query image and terminate the scoped fixture.
    handle = open_process(rights, False, pid)
    if not handle:
        raise RuntimeError("original engine process exited before inspection")
    image = c.create_unicode_buffer(32768)
    length = w.DWORD(len(image))
    if process_image(handle, 0, image, c.byref(length)) and Path(image.value) == executable:
        return handle
    close_handle(handle)
    raise RuntimeError("launched process did not match the original fixture executable")


def cursor_position():
    cursor = w.POINT()
    if not get_cursor(c.byref(cursor)):
        raise RuntimeError("cannot sample host cursor")
    return (cursor.x, cursor.y)


def screen_client(hwnd):
    rect = w.RECT()
    if not get_client_rect(hwnd, c.byref(rect)):
        raise RuntimeError("cannot measure the chosen original client bounds")
    first = w.POINT(rect.left, rect.top)
    last = w.POINT(rect.right, rect.bottom)
    if not client_to_screen(hwnd, c.byref(first)) or not client_to_screen(hwnd, c.byref(last)):
        raise RuntimeError("cannot map the chosen original client to the physical screen")
    return first.x, first.y, last.x, last.y


def inspect_browser_client(source, expected_pid):
    contents = []
    previous = None
    while found := find_window_child(source, previous, CHROMIUM_CONTENT_CLASS, None):
        previous = found
        owner = w.DWORD()
        pid_of(found, c.byref(owner))
        if owner.value == expected_pid and window_visible(found):
            contents.append(found)
    if len(contents) != 1:
        raise RuntimeError("expected one independent Chromium content child in the original fixture")
    child = contents[0]
    root_rect = screen_client(source)
    raw = screen_client(child)
    bounds = (max(root_rect[0], raw[0]), max(root_rect[1], raw[1]),
              min(root_rect[2], raw[2]), min(root_rect[3], raw[3]))
    if bounds[2] <= bounds[0] or bounds[3] <= bounds[1]:
        raise RuntimeError(f"verified Chromium content {raw} does not intersect its original root {root_rect}")
    return {"hwnd": child, "root_client": root_rect, "child_client": bounds, "control_id": max(child_id(child), 0),
            "class": CHROMIUM_CONTENT_CLASS, "raw_child_client": raw}


def suika_renderer(source, source_pid):
    render = find_window_child(source, None, "AppRender", None)
    owner = w.DWORD()
    if not render or not pid_of(render, c.byref(owner)) or owner.value != source_pid or not window_visible(render):
        raise RuntimeError("the pinned Suika3 scene did not expose its StratoHAL renderer child")
    return render


def input_events(events, engine):
    if engine == "suika3":
        records = []
        for file in events.iterdir():
            if not file.name.lower().startswith(b"fixture ".hex()) or not file.is_file():
                continue
            try:
                decoded_key = bytes.fromhex(file.name)
            except ValueError:
                continue
            record = SUIKA_EVENT.fullmatch(decoded_key)
            if record:
                sequence, kind, target, x, y = record.groups()
                records.append(dict(sequence=int(sequence), event=kind.decode("ascii"), target=int(target), x=int(x), y=int(y)))
        return sorted(records, key=lambda record: record["sequence"])
    raw = events.read_bytes()
    if engine != "kirikiri":
        return [json.loads(line) for line in raw.splitlines(keepends=True) if line.endswith(b"\n")]
    complete_bytes = len(raw) & ~1
    console = raw[:complete_bytes].decode("utf-16", errors="replace")
    return [dict(event=kind, **{key: int(value) if value.lstrip("-").isdigit() else value
                               for key, value in KIR_FIELD.findall(fields)})
            for kind, fields in KIR_EVENT.findall(console)]


def fixture_ready(events, engine):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        if events.exists():
            for record in input_events(events, engine):
                if record["event"] == "ready":
                    return record
        time.sleep(0.10)
    raise RuntimeError("expected original fixture scene did not become ready")


def property_rect(output, property_prefix):
    rect_keys = ("Left", "Top", "Right", "Bottom")
    left, top, right, bottom = (
        c.c_ssize_t(get_prop(output, f"Magpie.{property_prefix}{key}") or 0).value for key in rect_keys
    )
    if not 1 < right - left < 32767 or not 1 < bottom - top < 32767:
        raise RuntimeError(f"invalid {property_prefix} rectangle")
    return left, top, right, bottom


def target_points(source_rect, dest_rect, canvas_rect):
    source_left, source_top, source_right, source_bottom = source_rect
    dest_left, dest_top, dest_right, dest_bottom = dest_rect
    canvas_left, canvas_top, canvas_right, canvas_bottom = canvas_rect
    x_scale = (dest_right - dest_left - 1) / (source_right - source_left - 1)
    y_scale = (dest_bottom - dest_top - 1) / (source_bottom - source_top - 1)
    targets = {}
    for target, fraction in ((1, 0.2), (5, 0.5), (9, 0.8)):
        x = canvas_left + round((canvas_right - canvas_left - 1) * fraction)
        y = canvas_top + round((canvas_bottom - canvas_top - 1) * fraction)
        targets[target] = (dest_left + round((x - source_left) * x_scale),
                           dest_top + round((y - source_top) * y_scale))
    return targets


def physical_mouse_sequence(point, source, canvas, actions, *, activate_caption=False, on_dispatched=None):
    def target_is_clear():
        hit = from_point(point)
        if activate_caption:
            coords = point.x & 0xffff | (point.y & 0xffff) << 16
            return hit == source and window_message(source, 0x84, 0, coords) == 2  # WM_NCHITTEST, HTCAPTION
        return foreground() == source and (hit == canvas if canvas else get_root_window(hit, 2) == source)

    if not target_is_clear():
        raise RuntimeError("physical click would miss the expected fixture window")
    if any(get_key_state(button) < 0 for button in (1, 2, 4)):
        raise RuntimeError("mouse buttons are already pressed")
    before = cursor_position()
    destination = (point.x, point.y)
    if not set_cursor(*destination):
        raise RuntimeError("cannot place the scoped test cursor")
    try:
        time.sleep(0.10)
        arrived = cursor_position()
        if arrived != destination or not target_is_clear():
            origin = foreground()
            hit = from_point(point)
            raise RuntimeError(f"Fixture click at {destination}: cursor {arrived}, foreground {origin}/{source}, "
                               f"hit {hit}, expected {canvas or source}")
        payload = (Input * len(actions))(
            *(Input(0, MouseInput(mouseData=data & 0xffffffff, dwFlags=flags)) for flags, data in actions))
        dispatched = time.perf_counter()
        if send_input(len(payload), payload, c.sizeof(Input)) != len(payload):
            raise RuntimeError("local mouse input was rejected")
        if on_dispatched:
            on_dispatched(dispatched)
        time.sleep(0.10)
    finally:
        if cursor_position() == destination:
            if not set_cursor(*before):
                raise RuntimeError("cannot restore the scoped test cursor")


def preview_mouse_sequence(output, source, point, actions):
    renderer = find_window_child(output, None, RENDERER_CLASS, None) or output
    if from_point(point) not in (output, renderer):
        raise RuntimeError("expected preview is occluded at probe point")
    screen_x, screen_y = point.x, point.y
    if foreground() != source or not screen_to_client(renderer, c.byref(point)):
        raise RuntimeError("original fixture is no longer foreground or mapping failed")
    for message, state in actions:
        x, y = (screen_x, screen_y) if message == 0x020A else (point.x, point.y)  # WM_MOUSEWHEEL uses screen coordinates.
        packed = (x & 65535) | ((y & 65535) << 16)
        if not post(renderer, message, state, packed):
            raise RuntimeError("cannot deliver scoped mouse input to the exact preview")
        time.sleep(0.05)


def replay_clicks(output, source, events, engine, targets, aligned, canvas, physical_output=False, dispatch=None):
    before = cursor_position()
    results = []
    activation = "left-up"
    if engine in REAL_ENGINES:
        activation = "up" if engine == "kirikiri" else "target"
    for target, screen_point in targets.items():
        previous_count = len(input_events(events, engine))
        point = w.POINT(*screen_point)
        if dispatch:
            dispatch(screen_point, ((0x0002, 0), (0x0004, 0)))
        elif aligned or physical_output:
            target_window = (find_window_child(output, None, RENDERER_CLASS, None) or output) if physical_output else canvas
            physical_mouse_sequence(point, source, target_window, ((0x0002, 0), (0x0004, 0)))
        else:
            preview_mouse_sequence(output, source, point, ((0x0200, 0), (0x0201, 1), (0x0202, 0)))
        observed = []
        actual = None
        deadline = time.monotonic() + 1.5
        while time.monotonic() < deadline:
            observed = input_events(events, engine)[previous_count:]
            actual = next((record["target"] for record in observed if record["event"] == activation), None)
            if actual is not None:
                break
            time.sleep(0.035)
        results.append({"expected_target": target, "activated_target": actual, "point": screen_point,
                        "engine_events": observed})
    return {
        "transport": "local OS mouse input" if aligned or physical_output or dispatch else "local preview window messages",
        "cursor_before": before,
        "cursor_after": cursor_position(),
        "probes": results,
    }


def sample_preview(command):
    result = subprocess.run(command, capture_output=True, text=True, timeout=8)
    if result.returncode == 0:
        try:
            return json.loads(result.stdout)
        except json.JSONDecodeError:
            pass
    return {"error": "no JSON sample from the verified preview", "exit_code": result.returncode,
            "stdout": result.stdout[:512], "stderr": result.stderr[:512]}


def replay_controls(output, source, events, engine, screen_point, aligned, sampler_command, base_sample):
    actions = (
        ("menu", "toggle-menu", ((0x0204, 2), (0x0205, 0)), ((0x0008, 0), (0x0010, 0))),
        ("backlog", "backlog", ((0x020A, 120 << 16),), ((0x0800, 120),)),
        ("dialogue", "close-backlog", ((0x020A, (65536 - 120) << 16),), ((0x0800, -120),)),
    )
    cursor_before = cursor_position()
    panels = []
    previous_sample = base_sample
    pane_field = "name" if engine in REAL_ENGINES else "panel"
    for panel, renpy_event, messages, os_actions in actions:
        previous_count = len(input_events(events, engine))
        point = w.POINT(*screen_point)
        if aligned:
            physical_mouse_sequence(point, source, None, os_actions)
        else:
            preview_mouse_sequence(output, source, point, ((0x0200, 0), *messages))
        observed = []
        activated = False
        deadline = time.monotonic() + 1.25
        while time.monotonic() < deadline:
            observed = input_events(events, engine)[previous_count:]
            if engine == "renpy":
                activated = any(event["event"] == renpy_event for event in observed)
            else:
                activated = any(event["event"] == "panel" and event.get(pane_field) == panel for event in observed)
            if activated:
                break
            time.sleep(0.04)
        coordinate_events = {"up", "mouse-up", "right-up"} if panel == "menu" else {"wheel", "mouse-down"}
        positions = [[event["x"], event["y"]] for event in observed
                     if event["event"] in coordinate_events and "x" in event and "y" in event]
        coordinate_match = all(abs(x - 400) <= 1 and abs(y - 300) <= 1 for x, y in positions) if positions else None
        record = {"expected_panel": panel, "activated": activated, "events": observed,
                  "expected_logical_position": [400, 300], "reported_positions": positions,
                  "mapped_position_matches": coordinate_match}
        if activated:
            time.sleep(0.14)
            updated = sample_preview(sampler_command)
            record["sample"] = updated
            record["output_changed"] = bool(updated.get("sample_hash")) and (
                updated.get("sample_hash") != previous_sample.get("sample_hash"))
            if "error" not in updated:
                previous_sample = updated
        panels.append(record)
    return {"transport": "local OS mouse input" if aligned else "local preview window messages",
            "cursor_before": cursor_before, "cursor_after": cursor_position(), "panels": panels}


def source_capture_owner(source):
    owner = w.DWORD()
    thread = pid_of(source, c.byref(owner))
    info = GuiThreadInfo(size=c.sizeof(GuiThreadInfo))
    if not thread or not gui_thread_info(thread, c.byref(info)):
        raise RuntimeError("cannot query mouse capture for the scoped source thread")
    return {"window": info.capture, "owned_by_source": bool(info.capture and get_root_window(info.capture, 2) == source)}


def probe_godot_capture(output, source, events, engine, source_rect, targets, result):
    previous_count = len(input_events(events, engine))
    cursor_before = cursor_position()
    result["cursor_before"] = cursor_before
    result["capture_initial"] = source_capture_owner(source)
    preview_mouse_sequence(output, source, w.POINT(*targets[5]), ((0x0200, 0), (0x0204, 2)))
    try:
        result["capture_pressed"] = source_capture_owner(source)
        preview_mouse_sequence(output, source, w.POINT(*targets[9]), ((0x0200, 2),))
        result["capture_after_mapped_move"] = source_capture_owner(source)
    finally:
        preview_mouse_sequence(output, source, w.POINT(*targets[9]), ((0x0205, 0),))
    time.sleep(0.16)
    result["capture_released"] = source_capture_owner(source)
    result["cursor_after"] = cursor_position()
    observed = input_events(events, engine)[previous_count:]
    result["source_events"] = observed
    raw_physical = [cursor_before[0] - source_rect[0], cursor_before[1] - source_rect[1]]
    result["untranslated_host_position"] = raw_physical
    released = next((i for i, event in enumerate(observed)
                     if event["event"] == "mouse-up" and event.get("button") == 2), None)
    if released is None:
        raise RuntimeError("engine did not record the scoped right-button release")
    result["reported_release_position"] = [observed[released]["x"], observed[released]["y"]]
    result["motions_after_release"] = [[event["x"], event["y"]] for event in observed[released + 1:]
                                       if event["event"] == "motion"]
    result["hover_before_release"] = [event for event in observed[:released]
                                      if event["event"] in {"hover-enter", "hover-exit"}]
    result["hover_after_release"] = [event for event in observed[released + 1:]
                                     if event["event"] in {"hover-enter", "hover-exit"}]
    if result["cursor_after"] != cursor_before or result["capture_released"]["owned_by_source"]:
        raise RuntimeError("right-button probe changed the host cursor or left source capture active")


def window_message(hwnd, message, wparam=0, lparam=0):
    value = c.c_size_t()
    if not send_timeout(hwnd, message, wparam, lparam, 0x0002, 4000, c.byref(value)):
        raise RuntimeError(f"fixture UI command {message:#x} did not complete")
    return c.c_ssize_t(value.value).value


def combo_items(combo):
    count = window_message(combo, 0x0146)  # CB_GETCOUNT
    if not 0 <= count <= 4096:
        raise RuntimeError("unexpected original panel list size")
    items = []
    for index in range(count):
        size = window_message(combo, 0x0149, index)  # CB_GETLBTEXTLEN
        if not 0 <= size <= 512:
            raise RuntimeError("unexpected original panel label size")
        label = c.create_unicode_buffer(size + 1)
        window_message(combo, 0x0148, index, c.addressof(label))  # CB_GETLBTEXT
        items.append(label.value)
    return items


def unique_row(combo, expected_labels):
    matches = [index for index, label in enumerate(combo_items(combo)) if label in expected_labels]
    if len(matches) != 1:
        raise RuntimeError("verified fixture requires one exact panel row")
    return matches[0]


def select_row(combo, row, panel=None, control_id=None):
    if window_message(combo, 0x014E, row) != row:  # CB_SETCURSEL
        raise RuntimeError("cannot select exact fixture option")
    if panel:
        window_message(panel, 0x0111, control_id | (1 << 16), combo)  # CBN_SELCHANGE


def panel_button(panel, control_id):
    button = dialog_item(panel, control_id)
    if not button or not window_enabled(button):
        raise RuntimeError("expected enabled control in the disposable fixture panel")
    window_message(button, 0x00F5)  # BM_CLICK


def panel_text_of(panel, labels):
    control = None
    while True:
        control = find_window_child(panel, control, "Static", None)
        if not control:
            return None
        size = window_message(control, 0x000E)  # WM_GETTEXTLENGTH
        if 0 < size <= 512:
            label = c.create_unicode_buffer(size + 1)
            window_message(control, 0x000D, size + 1, c.addressof(label))  # WM_GETTEXT
            if label.value in labels:
                return label.value


def open_profile_panel(process, source_label, viewport_label):
    panel = await_window(process.pid, lambda item: item["visible"] and item["class"] == PANEL_CLASS, 10)["hwnd"]
    windows = dialog_item(panel, 104)
    viewports = dialog_item(panel, 110)
    select_row(windows, unique_row(windows, {source_label}), panel, 104)
    panel_button(panel, 111)
    viewport_row = unique_row(viewports, {viewport_label})
    return panel, viewports, viewport_row


def panel_combo(panel, expected_labels):
    combo = None
    while True:
        combo = find_window_child(panel, combo, "ComboBox", None)
        if not combo:
            raise RuntimeError("cannot find original panel option")
        if expected_labels.intersection(combo_items(combo)):
            return combo


def save_child_profile(panel, viewports, row, source_exe, profile_path, mode, backend, selection):
    select_row(viewports, row, panel, 110)
    renderer = panel_combo(panel, {"Lanczos"})
    select_row(renderer, unique_row(renderer, {"Lanczos"}))
    capture_names = {
        "wgc": {"Windows Graphics Capture", "Windows 图形捕获"},
        "gdi": {"GDI (older 2D games)", "GDI（旧版 2D 游戏）"},
        "dwm": {"DWM shared surface (legacy fallback)", "DWM 共享表面（旧版捕获备选）"},
    }
    capture = panel_combo(panel, capture_names[backend])
    select_row(capture, unique_row(capture, capture_names[backend]))
    select_row(dialog_item(panel, 106), 2 if mode == "aligned" else 1, panel, 106)
    panel_button(panel, 103)
    if not profile_path.is_file():
        raise RuntimeError("normal panel did not save the child viewport profile")
    saved = json.loads(profile_path.read_text(encoding="utf-8"))
    profiles = saved.get("games", [])
    if len(profiles) != 1 or Path(profiles[0].get("executable", "")) != source_exe:
        raise RuntimeError("saved profile did not match the exact original fixture")
    if profiles[0].get("childViewport") != selection or profiles[0].get("captureBounds") != [0, 0, 1, 1]:
        raise RuntimeError("normal profile did not store only the stable child identity for the viewport")
    return selection


def current_preview(pid, source, wanted_rect=None):
    for item in list_windows(pid):
        hwnd = item["hwnd"]
        if item["visible"] and item["class"] == PREVIEW_CLASS and get_prop(hwnd, "Magpie.SrcHWND") == source:
            if wanted_rect is None:
                return item
            try:
                if property_rect(hwnd, "Src") == wanted_rect:
                    return item
            except RuntimeError:
                continue
    return None


def await_preview_geometry(pid, source, expected, seconds=5.0):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if item := current_preview(pid, source, expected):
            return item
        time.sleep(0.035)
    raise RuntimeError(f"preview did not publish expected source rectangle {expected}")


def set_canvas_visible(canvas, visible):
    if not show_async(canvas, 8 if visible else 0):
        raise RuntimeError("cannot change visibility of the exact original child")
    deadline = time.monotonic() + 1
    while time.monotonic() < deadline:
        if bool(window_visible(canvas)) == visible:
            return
        time.sleep(0.01)
    raise RuntimeError("the original child did not reach requested visibility")


def test_viewport_transitions(process, app_exe, sampler, source, source_exe, canvas, initial, events, engine, aligned, result):
    left, top, right, bottom = initial["child_client"]
    offset_left, offset_top, _, _ = initial["crop_ltrb"]
    deadline = time.monotonic() + 1.5
    while foreground() != source and time.monotonic() < deadline:
        time.sleep(0.025)
    if foreground() != source or get_root_window(canvas, 2) != source or not set_window_pos(
        canvas, None, offset_left + 32, offset_top + 20, right - left - 96, bottom - top - 64, 0x0014
    ):
        raise RuntimeError("could not resize the verified child fixture")
    scoped_viewport = sample_preview([str(sampler), "--inspect-child", str(source), str(canvas), str(source_exe)])
    if "error" in scoped_viewport:
        raise RuntimeError("could not remeasure child-only viewport resize")
    original_root = tuple(initial["root_client"])
    resized_canvas = tuple(scoped_viewport["child_client"])
    result["root_before"] = list(original_root)
    result["root_after"] = scoped_viewport["root_client"]
    result["child_before"] = initial["child_client"]
    result["child_after"] = resized_canvas
    if tuple(scoped_viewport["root_client"]) != original_root or resized_canvas == tuple(initial["child_client"]):
        raise RuntimeError("the intended resize did not affect only the child viewport")
    preview = await_preview_geometry(process.pid, source, resized_canvas)
    dest = property_rect(preview["hwnd"], "Dest")
    result["resized_destination"] = dest
    result["resized_sample"] = sample_preview(
        [str(sampler), str(preview["hwnd"]), str(app_exe), str(source_exe)])
    if "error" in result["resized_sample"]:
        raise RuntimeError("the resized child viewport did not produce a capture sample")
    targets = target_points(resized_canvas, dest, resized_canvas)
    clicks = replay_clicks(preview["hwnd"], source, events, engine, targets, aligned, canvas)
    result["resized_clicks"] = clicks
    if clicks["cursor_before"] != clicks["cursor_after"] or any(
        row["activated_target"] != row["expected_target"] for row in clicks["probes"]
    ):
        raise RuntimeError("post-resize routing did not hit each original child target")
    result["transient_hide_samples"] = 0
    result["transient_held_samples"] = 0
    result["saw_transient_full_parent"] = False
    set_canvas_visible(canvas, False)
    try:
        deadline = time.monotonic() + 0.22
        while time.monotonic() < deadline:
            result["transient_hide_samples"] += 1
            if current := current_preview(process.pid, source):
                bounds = property_rect(current["hwnd"], "Src")
                result["saw_transient_full_parent"] |= bounds == original_root
                result["transient_held_samples"] += bounds == resized_canvas
            time.sleep(0.012)
    finally:
        set_canvas_visible(canvas, True)
    await_preview_geometry(process.pid, source, resized_canvas)
    if result["saw_transient_full_parent"] or not result["transient_held_samples"]:
        raise RuntimeError("transient child hide exposed the full parent viewport")

    set_canvas_visible(canvas, False)
    try:
        unavailable_labels = {
            "The saved child area is unavailable. Refresh the source areas or choose the whole window.",
            "已保存的子窗口区域不可用。请刷新区域或选择整个窗口。",
        }
        panel = await_window(process.pid, lambda item: item["visible"] and item["class"] == PANEL_CLASS, 3)["hwnd"]
        result["saw_full_parent_during_durable_loss"] = False
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            if current := current_preview(process.pid, source):
                if property_rect(current["hwnd"], "Src") == original_root:
                    result["saw_full_parent_during_durable_loss"] = True
            elif status := panel_text_of(panel, unavailable_labels):
                result["durable_stop_status"] = status
                break
            time.sleep(0.04)
        if "durable_stop_status" not in result or result["saw_full_parent_during_durable_loss"]:
            raise RuntimeError("durable child loss did not stop safely and report the unavailable viewport")
    finally:
        set_canvas_visible(canvas, True)
    time.sleep(0.22)
    if current_preview(process.pid, source):
        raise RuntimeError("the original profile resumed without the explicit Start action during this test")
    panel_button(panel, 101)
    recovered = await_preview_geometry(process.pid, source, resized_canvas)
    result["recovered_child"] = property_rect(recovered["hwnd"], "Src")
    result["recovered_sample"] = sample_preview(
        [str(sampler), str(recovered["hwnd"]), str(app_exe), str(source_exe)])
    if "error" in result["recovered_sample"]:
        raise RuntimeError("the recovered child viewport did not produce a capture sample")
    destination = property_rect(recovered["hwnd"], "Dest")
    recovered_targets = target_points(resized_canvas, destination, resized_canvas)
    recovered_clicks = replay_clicks(recovered["hwnd"], source, events, engine, {5: recovered_targets[5]}, aligned, canvas)
    result["recovered_center_click"] = recovered_clicks
    if recovered_clicks["probes"][0]["activated_target"] != 5:
        raise RuntimeError("the recovered viewport did not restore its center input target")


def modal_test(preview, source, canvas, source_pid, point, events, engine):
    if foreground() != source or not post(canvas, 0x0100, 0x72, 1):  # WM_KEYDOWN F3
        raise RuntimeError("failed to open the original fixture's modal dialog")
    dialog = await_window(source_pid,
        lambda item: item["visible"] and item["class"] == "#32770" and item["title"] == MODAL_TITLE, 5)["hwnd"]
    try:
        if get_window(dialog, 4) != source or window_enabled(source):
            raise RuntimeError("owned dialog did not disable the original fixture")
        bounds = w.RECT()
        if not get_window_rect(dialog, c.byref(bounds)):
            raise RuntimeError("cannot query the original fixture dialog bounds")
        center = w.POINT((bounds.left + bounds.right) // 2, (bounds.top + bounds.bottom) // 2)
        deadline = time.monotonic() + 2
        while time.monotonic() < deadline and get_root_window(from_point(center), 2) != dialog:
            time.sleep(0.10)
        top_at_center = get_root_window(from_point(center), 2)

        before = len(input_events(events, engine))
        renderer = find_window_child(preview, None, RENDERER_CLASS, None) or preview
        expected_preview = get_prop(preview, "Magpie.SrcHWND") == source
        attempted = False
        if expected_preview and window_visible(preview):
            scaled_point = w.POINT(*point)
            if not screen_to_client(renderer, c.byref(scaled_point)):
                raise RuntimeError("cannot map the original test click while the modal is displayed")
            packed = (scaled_point.x & 65535) | ((scaled_point.y & 65535) << 16)
            if not post(renderer, 0x0201, 1, packed) or not post(renderer, 0x0202, 0, packed):
                raise RuntimeError("cannot reach the original preview while testing modal gating")
            attempted = True
        time.sleep(0.25)
        return {
            "dialog": dialog,
            "root_at_center": top_at_center,
            "dialog_focus": foreground() == dialog,
            "source_clicks": [record for record in input_events(events, engine)[before:]
                              if record["event"] in {"left-down", "left-up"}],
            "preview_replay_accepted": attempted,
            "preview_visible_during_modal": bool(expected_preview and window_visible(preview)),
        }
    finally:
        if get_window(dialog, 4) == source:
            post(dialog, 0x0010, 0, 0)  # WM_CLOSE for the exact fixture's dialog


def test(args, scaler, sampler):
    engine, mode = args.engine, args.mode
    work = Path(tempfile.mkdtemp(prefix=f"{engine}-capture-", dir=WORK))
    source_window = None
    source_process = None
    pinned_engine = None
    scaler_process = None
    interface = ui_window = None
    launch_exe = scaler
    real_engine = engine in REAL_ENGINES
    child_fixture = engine.startswith("child-")
    canvas = None
    canvas_ready = {}
    viewport = None
    ready = {}
    evidence = {"engine": engine, "mode": mode, "capture_backend": args.capture, "work": str(work), "candidate": str(scaler)}
    with scaler.open("rb") as executable:
        evidence["candidate_sha256"] = hashlib.file_digest(executable, "sha256").hexdigest()
    try:
        if real_engine:
            launcher, expected_class, expected_title = REAL_ENGINES[engine]
            if engine in {"onscripter", "axmol"}:
                launch = runpy.run_path(str(FIXTURE_SCRIPTS / launcher))["launch"]
                runtime = args.onscripter_runtime if engine == "onscripter" else args.axmol_runtime
                source_process, spawned = launch(runtime)
            elif engine in ("suika3", "nscripter"):
                runtime_fixture = runpy.run_path(str(FIXTURE_SCRIPTS / launcher))
                source_process, spawned = runtime_fixture["launch"]()
            else:
                command = [sys.executable, str(FIXTURE_SCRIPTS / launcher), "--duration", "40"]
                if engine in GODOT_DRIVERS:
                    command.extend(("--driver", engine.removeprefix("godot-")))
                    if args.clicks or args.controls or args.capture_trace:
                        command.append("--motion")
                if args.message_wheel:
                    command.append("--message-wheel")
                if args.tyrano_native_frame:
                    command.append("--native-frame")
                start = subprocess.run(command, stdout=subprocess.PIPE, text=True, timeout=10, check=True, cwd=ROOT,
                    env=dict(os.environ, VN_FIXTURE_LOG_MOTION="1")
                    if engine in {"renpy", "tyrano"} and (args.clicks or args.controls) else None)
                spawned = json.loads(start.stdout)
            source_pid = spawned["pid"]
            events = Path(spawned["events"])
            source_exe = e_executable(spawned["executable"])
            evidence["engine_launch"] = spawned
            if source_process is None:
                pinned_engine = pin_fixture_process(source_pid, source_exe)
        else:
            backend = "gdi" if engine == "legacy-gdi" else engine.removeprefix("child-")
            architecture = NATIVE_FIXTURES / "Win32" if backend == "d3d9" or engine == "legacy-gdi" else NATIVE_FIXTURES
            source_exe = e_executable(architecture / "VnEngineFixture.exe")
            events = work / "events.jsonl"
            fixture_command = [str(source_exe), "--renderer", backend, "--log", str(events)]
            if engine == "legacy-gdi" or args.legacy_dpi:
                fixture_command.append("--legacy-dpi")
            if child_fixture:
                fixture_command.append("--child-client")
            suffix = " child" if child_fixture else ""
            expected_class, expected_title = NATIVE_CLASS, f"VN Engine Fixture [{backend.upper()}{suffix}]"
            source_process = subprocess.Popen(fixture_command, cwd=work)
            source_pid = source_process.pid

        hwnd = await_window(source_pid,
            lambda item: item["visible"] and item["class"] == expected_class and item["title"] == expected_title, 12)
        source_window = hwnd["hwnd"]
        if real_engine:
            ready = fixture_ready(events, engine)
            evidence["engine_ready"] = ready
        if engine in GODOT_DRIVERS and ready.get("driver") != GODOT_DRIVERS[engine]:
            raise RuntimeError(f"Godot selected {ready.get('driver')} instead of {GODOT_DRIVERS[engine]}")
        if engine == "suika3":
            render = suika_renderer(source_window, source_pid)
            evidence["engine_render"] = {"class": "AppRender", "client": screen_client(render),
                                         "modules": runtime_fixture["graphics_modules"](source_process)}
        if engine == "axmol":
            renderer, version = Path(spawned["backend"]).read_text(encoding="utf-8").splitlines()
            evidence["engine_render"] = {"renderer": renderer, "version": version}
        if engine == "tyrano":
            webgl = next((record for record in input_events(events, engine) if record["event"] == "webgl"), {})
            evidence["engine_webgl"] = webgl
            if ready.get("nw") != "0.121.0" or not ready.get("chromium", "").startswith("158.") or not webgl:
                raise RuntimeError("TyranoScript did not report the pinned NW.js Chromium renderer with WebGL2")
        if child_fixture:
            canvas_ready = fixture_ready(events, engine)
            canvas = find_window_child(source_window, None, CANVAS_CLASS, CANVAS_TITLE)
            if not canvas or canvas != canvas_ready["hwnd"] or source_window != canvas_ready["root_hwnd"]:
                raise RuntimeError("could not verify the source fixture's child canvas")
        if foreground() != source_window:
            raise RuntimeError("expected source fixture is not foreground")
        if args.tyrano_native_frame:
            viewport = inspect_browser_client(source_window, source_pid)
            evidence["chromium_content"] = viewport
        client = w.RECT()
        if not get_client_rect(source_window, c.byref(client)):
            raise RuntimeError("cannot query expected source fixture client size")
        evidence["source"] = dict(hwnd, pid=source_pid, executable=str(source_exe), events=str(events),
                                  window_dpi=get_dpi(source_window), client=[client.right, client.bottom])
        if canvas:
            evidence["source"]["canvas"] = canvas_ready
            inspect_command = [str(sampler), "--inspect-child", str(source_window), str(canvas), str(source_exe)]
            viewport = sample_preview(inspect_command)
            evidence["child_viewport"] = viewport
            if "error" in viewport:
                raise RuntimeError("could not inspect the verified child viewport")

        scaler_command = [str(scaler), "--window", str(source_window), f"--{mode}", "--lanczos", "--hidden"]
        if args.capture != "wgc":
            scaler_command.append(f"--{args.capture}")
        if args.crop_child:
            source_left, source_top, source_right, source_bottom = viewport["root_client"]
            width, height = source_right - source_left, source_bottom - source_top
            left, top, right, bottom = viewport["child_client"]
            normalized = ((left - source_left) / width, (top - source_top) / height,
                          (right - source_left) / width, (bottom - source_top) / height)
            scaler_command.extend(("--crop", ",".join(f"{value:.9f}" for value in normalized)))
            evidence["requested_crop"] = normalized
        if args.play_ui:
            sys.path.insert(0, str(ROOT / "tools/StreamProbe"))
            from default_play_probe import Interface
            from hybrid_probe import candidate_copy
            from run_fixture import bind as bind_ui
            make_ui = bind_ui("CreateWindowExW", w.HWND, w.DWORD, w.LPCWSTR, w.LPCWSTR, w.DWORD,
                c.c_int, c.c_int, c.c_int, c.c_int, w.HWND, w.HMENU, w.HINSTANCE, w.LPVOID)
            ui_window = make_ui(0, "STATIC", "VN fixture controller", 0x80000000, 0, 0, 8, 8, None, None, None, None)
            if not ui_window: raise c.WinError()
            launch_exe = candidate_copy(scaler, work / "candidate")
            interface = Interface(launch_exe, None, work)
            interface.send(op="connect", window=ui_window)
            interface.send(op="select", id=source_window)
            evidence["source_before_play"] = screen_client(source_window)
            interface.send(op="action", value="start")
        elif args.child_profile_ui:
            app = work / "disposable-app"
            app.mkdir()
            launch_exe = app / scaler.name
            shutil.copy2(scaler, launch_exe)
            shutil.copytree(scaler.parent / "effects", app / "effects")
            evidence["disposable_app"] = str(launch_exe)
            source_label = f"{expected_title}  [{source_exe.name}]"
            left, top, right, bottom = viewport["child_client"]
            view_class = viewport["class"] if args.tyrano_native_frame else CANVAS_CLASS
            control_id = viewport["control_id"] if args.tyrano_native_frame else 101
            control_label = f" #{control_id}" if control_id else ""
            area_label = f"{view_class}{control_label}   ({right - left} × {bottom - top})"
            expected_selector = {"version": 1, "path": [{"class": view_class, "controlId": control_id}]}
            profile_path = app / "config" / "vn-profiles.json"
            scaler_process = subprocess.Popen([str(launch_exe)], cwd=app)
            panel, selector, row = open_profile_panel(scaler_process, source_label, area_label)
            evidence["profile_ui"] = {"source_label": source_label, "viewport_label": area_label,
                                      "profile_path": str(profile_path)}
            evidence["profile_ui"]["saved_selector"] = save_child_profile(
                panel, selector, row, source_exe, profile_path, mode, args.capture, expected_selector)
            close_process(scaler_process)
            scaler_process = subprocess.Popen([str(launch_exe)], cwd=app)
            panel, selector, row = open_profile_panel(scaler_process, source_label, area_label)
            restored = window_message(selector, 0x0147) == row  # CB_GETCURSEL
            evidence["profile_ui"]["restored_after_relaunch"] = restored
            if not restored:
                raise RuntimeError("normal panel did not restore the verified saved child row")
            panel_button(panel, 101)
        else:
            scaler_process = subprocess.Popen(scaler_command, cwd=scaler.parent)
        preview = await_window(interface.process.pid if interface else scaler_process.pid,
            lambda item: item["visible"] and item["class"] == PREVIEW_CLASS
            and get_prop(item["hwnd"], "Magpie.SrcHWND") == source_window, 17)
        evidence["preview"] = preview
        sample_command = [str(sampler), str(preview["hwnd"]), str(launch_exe), str(source_exe)]
        if real_engine:
            sample_command.append(str(source_pid))
        sample = sample_preview(sample_command)
        evidence["sample"] = sample
        if "error" in sample:
            raise RuntimeError("WGC output sampler did not pass")
        aligned = mode == "aligned"
        dest_rect = property_rect(preview["hwnd"], "Dest")
        if interface:
            expected = screen_client(source_window)
            if expected != evidence["source_before_play"]:
                raise RuntimeError("one-click play changed source geometry")
            if not aligned and (dest_rect[2] - dest_rect[0]) <= expected[2] - expected[0]:
                raise RuntimeError("expected enlarged playable output")
        source_rect = property_rect(preview["hwnd"], "Src")
        canvas_rect = tuple(viewport["child_client"]) if viewport else source_rect
        target_rect = tuple(viewport.get("raw_child_client", canvas_rect)) if viewport else canvas_rect
        targets = target_points(source_rect, dest_rect, target_rect)
        evidence["preview_geometry"] = {"destination": dest_rect, "source": source_rect}
        if args.child_profile_ui and args.tyrano_native_frame:
            crop_edges = [source_rect[0] - canvas_rect[0], source_rect[1] - canvas_rect[1],
                          canvas_rect[2] - source_rect[2], canvas_rect[3] - source_rect[3]]
            evidence["profile_ui"]["capture_border_trim"] = crop_edges
            if any(not 0 <= trim <= 4 for trim in crop_edges):
                raise RuntimeError("crop does not match the Chromium content within its DWM border")
        elif (args.crop_child or args.child_profile_ui) and source_rect != canvas_rect:
            raise RuntimeError("crop does not match the inspected child viewport")
        if aligned:
            hits = [from_point(w.POINT(*point)) for point in targets.values()]
            roots = [get_root_window(hit, 2) for hit in hits]
            evidence["preview_geometry"]["target_windows"] = hits
            evidence["preview_geometry"]["target_window_roots"] = roots
            if dest_rect != source_rect or any(root != source_window for root in roots) or (canvas and any(hit != canvas for hit in hits)):
                raise RuntimeError("aligned output geometry or original-window hit testing failed")
        check_changed = True
        if args.clicks:
            click_evidence = replay_clicks(preview["hwnd"], source_window, events, engine, targets, aligned, canvas,
                                         physical_output=args.play_ui and not aligned)
            evidence["local_input"] = click_evidence
            if click_evidence["cursor_before"] != click_evidence["cursor_after"] or any(
                result["activated_target"] != result["expected_target"] for result in click_evidence["probes"]
            ):
                raise RuntimeError("engine target activation or final cursor position differed")
            evidence["post_click_samples"] = []
            for _ in range(2):
                time.sleep(0.12)
                updated = sample_preview(sample_command)
                evidence["post_click_samples"].append(updated)
                if updated.get("sample_hash") and updated["sample_hash"] != sample.get("sample_hash"):
                    break
            else:
                check_changed = False
        if args.modal_check:
            evidence["modal"] = modal_test(preview["hwnd"], source_window, canvas, source_pid, targets[5], events, engine)
            modal = evidence["modal"]
            if not modal["dialog_focus"] or modal["root_at_center"] != modal["dialog"] or modal["source_clicks"]:
                raise RuntimeError("owned dialog was obscured or the preview sent input to its disabled source")
        if not check_changed:
            raise RuntimeError("preview sample did not change after successful engine actions")
        if args.controls:
            base_sample = evidence.get("post_click_samples", [sample])[-1]
            control_evidence = replay_controls(
                preview["hwnd"], source_window, events, engine, targets[5], aligned, sample_command, base_sample)
            evidence["engine_controls"] = control_evidence
            if control_evidence["cursor_before"] != control_evidence["cursor_after"] or not all(
                panel["activated"] and panel.get("output_changed") for panel in control_evidence["panels"]
            ):
                raise RuntimeError("one or more expected menu/backlog actions did not update the engine output")
        if args.viewport_transitions:
            evidence["viewport_transitions"] = {}
            test_viewport_transitions(scaler_process, launch_exe, sampler, source_window, source_exe, canvas, viewport,
                events, engine, aligned, evidence["viewport_transitions"])
        if args.capture_trace:
            evidence["engine_capture_trace"] = {}
            probe_godot_capture(preview["hwnd"], source_window, events, engine, source_rect, targets,
                                evidence["engine_capture_trace"])
        evidence["status"] = "pass"
    except (RuntimeError, OSError, ValueError, subprocess.SubprocessError) as error:
        evidence.update(status="fail", failure=str(error))
    finally:
        if interface is not None:
            interface.close()
        if ui_window:
            bind_ui("DestroyWindow", w.BOOL, w.HWND)(ui_window)
        if scaler_process is not None:
            close_process(scaler_process)
        if source_process is not None:
            close_process(source_process)
        elif pinned_engine:
            if source_window:
                # This HWND was identified by PID, class and title during our scoped engine launch.
                owner = w.DWORD()
                pid_of(source_window, c.byref(owner))
                if owner.value == source_pid:
                    post(source_window, 0x10, 0, 0)
            if wait_for_process(pinned_engine, 4000 if source_window else 0) == 258:
                terminate_process(pinned_engine, 2)
                wait_for_process(pinned_engine, 4000)
            close_handle(pinned_engine)
        (work / "result.json").write_text(json.dumps(evidence, indent=2), encoding="utf-8")
    print(json.dumps(evidence))
    return evidence["status"] == "pass"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler-exe", required=True)
    parser.add_argument("--sampler-exe", required=True)
    parser.add_argument("--engine", choices=["gdi", "legacy-gdi", "d3d9", "d3d11",
        "child-gdi", "child-d3d9", "child-d3d11", *REAL_ENGINES], required=True)
    parser.add_argument("--mode", choices=["stream", "aligned"], default="stream")
    parser.add_argument("--play-ui", action="store_true", help="Use the default WinUI start action; --mode is the expected result.")
    parser.add_argument("--capture", choices=["wgc", "gdi", "dwm"], default="wgc")
    parser.add_argument("--clicks", "--renpy-clicks", action="store_true")
    parser.add_argument("--controls", action="store_true", help="Verify right-click menu and wheel backlog/return.")
    parser.add_argument("--message-wheel", action="store_true", help="Use KirikiriZ Win32 wheel messages.")
    parser.add_argument("--capture-trace", action="store_true", help="Observe mouse capture across Godot right-button actions.")
    parser.add_argument("--modal-check", action="store_true")
    crop_methods = parser.add_mutually_exclusive_group()
    crop_methods.add_argument("--crop-child", action="store_true")
    crop_methods.add_argument("--child-profile-ui", action="store_true")
    parser.add_argument("--viewport-transitions", action="store_true")
    parser.add_argument("--tyrano-native-frame", action="store_true")
    parser.add_argument("--onscripter-runtime", help="Pinned ONScripter executable built on E.")
    parser.add_argument("--axmol-runtime", help="Axmol fixture executable built from the pinned SDK on E.")
    parser.add_argument("--legacy-dpi", action="store_true")
    args = parser.parse_args()
    if args.play_ui and (args.engine not in REAL_ENGINES or args.child_profile_ui or args.crop_child or args.capture != "wgc"):
        parser.error("--play-ui exercises a real engine with the unmodified default profile")
    if args.clicks and args.engine not in REAL_ENGINES and not args.engine.startswith("child-"):
        parser.error("--clicks requires an engine fixture or a child-window fixture")
    if args.controls and (args.engine not in REAL_ENGINES or args.engine in {"tyrano", "onscripter", "nscripter", "suika3", "axmol"}):
        parser.error("--controls requires a concrete engine fixture")
    if (args.engine == "onscripter") != bool(args.onscripter_runtime):
        parser.error("use --onscripter-runtime together with --engine onscripter")
    if (args.engine == "axmol") != bool(args.axmol_runtime):
        parser.error("use --axmol-runtime together with --engine axmol")
    if args.message_wheel and args.engine != "kirikiri":
        parser.error("--message-wheel requires --engine kirikiri")
    if args.tyrano_native_frame and args.engine != "tyrano":
        parser.error("--tyrano-native-frame requires --engine tyrano")
    if args.capture_trace and (args.engine not in GODOT_DRIVERS or args.mode != "stream" or args.controls):
        parser.error("--capture-trace requires Godot streaming mode and a separate run from --controls")
    if (args.modal_check or args.crop_child or args.legacy_dpi) and not args.engine.startswith("child-"):
        parser.error("modal checks, explicit child crops and legacy DPI require a native child-window fixture")
    if args.child_profile_ui and not (args.engine.startswith("child-") or args.tyrano_native_frame):
        parser.error("--child-profile-ui requires a child-window or framed TyranoScript fixture")
    if args.viewport_transitions and not (args.child_profile_ui and args.engine.startswith("child-")):
        parser.error("--viewport-transitions requires --child-profile-ui with a native child-window fixture")
    set_dpi(c.c_void_p(-4))
    WORK.mkdir(parents=True, exist_ok=True)
    return 0 if test(args, e_executable(args.scaler_exe), e_executable(args.sampler_exe)) else 1


if __name__ == "__main__":
    sys.exit(main())
