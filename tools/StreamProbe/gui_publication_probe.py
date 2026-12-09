"""Drive only the candidate and its own save dialog on a private Windows desktop."""

import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import uuid

from hybrid_probe import candidate_copy
from run_fixture import (
    CONTROL_CLASS, PROJECT_ROOT, artifact, bind, get_window_rect, manifest_metadata, post_message,
    ready_event, reserved_metadata, wait_for, window_pid,
)


class StartupInfo(C.Structure):
    _fields_ = [
        ("cb", W.DWORD), ("reserved", W.LPWSTR), ("desktop", W.LPWSTR), ("title", W.LPWSTR),
        ("x", W.DWORD), ("y", W.DWORD), ("xsize", W.DWORD), ("ysize", W.DWORD),
        ("xchars", W.DWORD), ("ychars", W.DWORD), ("fill", W.DWORD), ("flags", W.DWORD),
        ("show", W.WORD), ("reserved2Size", W.WORD), ("reserved2", C.POINTER(W.BYTE)),
        ("stdIn", W.HANDLE), ("stdOut", W.HANDLE), ("stdErr", W.HANDLE),
    ]


class ProcessInfo(C.Structure):
    _fields_ = [("process", W.HANDLE), ("thread", W.HANDLE), ("pid", W.DWORD), ("tid", W.DWORD)]


kernel = C.WinDLL("kernel32", use_last_error=True)


def signature(library, name, result, *arguments):
    entry = getattr(library, name)
    entry.argtypes = arguments
    entry.restype = result
    return entry


create_process = signature(kernel, "CreateProcessW", W.BOOL, W.LPCWSTR, W.LPWSTR, C.c_void_p, C.c_void_p,
                           W.BOOL, W.DWORD, C.c_void_p, W.LPCWSTR, C.POINTER(StartupInfo), C.POINTER(ProcessInfo))
close_handle = signature(kernel, "CloseHandle", W.BOOL, W.HANDLE)
current_thread = signature(kernel, "GetCurrentThreadId", W.DWORD)
wait_process = signature(kernel, "WaitForSingleObject", W.DWORD, W.HANDLE, W.DWORD)
exit_code = signature(kernel, "GetExitCodeProcess", W.BOOL, W.HANDLE, C.POINTER(W.DWORD))
terminate = signature(kernel, "TerminateProcess", W.BOOL, W.HANDLE, W.UINT)

create_desktop = bind("CreateDesktopW", W.HANDLE, W.LPCWSTR, W.LPCWSTR, C.c_void_p, W.DWORD, W.DWORD, C.c_void_p)
get_desktop = bind("GetThreadDesktop", W.HANDLE, W.DWORD)
set_desktop = bind("SetThreadDesktop", W.BOOL, W.HANDLE)
close_desktop = bind("CloseDesktop", W.BOOL, W.HANDLE)
open_input_desktop = bind("OpenInputDesktop", W.HANDLE, W.DWORD, W.BOOL, W.DWORD)
get_object_info = bind("GetUserObjectInformationW", W.BOOL, W.HANDLE, C.c_int, C.c_void_p, W.DWORD, C.POINTER(W.DWORD))
get_child = bind("GetDlgItem", W.HWND, W.HWND, C.c_int)
get_child_id = bind("GetDlgCtrlID", C.c_int, W.HWND)
get_class = bind("GetClassNameW", C.c_int, W.HWND, W.LPWSTR, C.c_int)
get_window = bind("GetWindow", W.HWND, W.HWND, W.UINT)
is_visible = bind("IsWindowVisible", W.BOOL, W.HWND)
find_window = bind("FindWindowW", W.HWND, W.LPCWSTR, W.LPCWSTR)
send_message = bind("SendMessageTimeoutW", W.LPARAM, W.HWND, W.UINT, W.WPARAM, W.LPARAM,
                    W.UINT, W.UINT, C.POINTER(C.c_size_t))
EnumCallback = C.WINFUNCTYPE(W.BOOL, W.HWND, W.LPARAM)
enum_windows = bind("EnumDesktopWindows", W.BOOL, W.HANDLE, EnumCallback, W.LPARAM)
enum_children = bind("EnumChildWindows", W.BOOL, W.HWND, EnumCallback, W.LPARAM)


class Process:
    def __init__(self, path, arguments, desktop, directory, *, stdio=None):
        self.info = ProcessInfo()
        startup = StartupInfo(cb=C.sizeof(StartupInfo), desktop=desktop, flags=1, show=4)
        if stdio:
            startup.flags |= 0x0100  # STARTF_USESTDHANDLES
            startup.stdIn, startup.stdOut, startup.stdErr = stdio
        command = C.create_unicode_buffer(subprocess.list2cmdline([str(path), *map(str, arguments)]))
        if not create_process(str(path), command, None, None, bool(stdio), 0x08000000, None, str(directory),
                              C.byref(startup), C.byref(self.info)):
            raise C.WinError(C.get_last_error())
        close_handle(self.info.thread)
        self.pid = self.info.pid

    def poll(self):
        if wait_process(self.info.process, 0) == 0x102:
            return None
        status = W.DWORD()
        if not exit_code(self.info.process, C.byref(status)):
            raise C.WinError(C.get_last_error())
        return status.value

    def close(self, hwnd=None):
        if self.poll() is None and hwnd and window_pid(hwnd) == self.pid:
            post_message(hwnd, 0x10, 0, 0)
            wait_process(self.info.process, 3500)
        if self.poll() is None:
            terminate(self.info.process, 99)
            wait_process(self.info.process, 3500)
        result = self.poll()
        close_handle(self.info.process)
        return result


def enumerated(entry, target):
    result = []

    @EnumCallback
    def take(hwnd, unused):
        result.append(hwnd)
        return True

    entry(target, take, 0)
    return result


def class_name(hwnd):
    value = C.create_unicode_buffer(100)
    get_class(hwnd, value, len(value))
    return value.value


def input_desktop():
    desktop = open_input_desktop(0, False, 0x0001)
    if not desktop:
        raise C.WinError(C.get_last_error())
    try:
        text = C.create_unicode_buffer(260)
        needed = W.DWORD()
        if not get_object_info(desktop, 2, text, C.sizeof(text), C.byref(needed)):
            raise C.WinError(C.get_last_error())
        return text.value
    finally:
        close_desktop(desktop)


def send(hwnd, message, word=0, parameter=0):
    result = C.c_size_t()
    if not send_message(hwnd, message, word, parameter, 2, 2500, C.byref(result)):
        raise C.WinError(C.get_last_error())
    return result.value


def fill_dialog(desktop, panel, owner, path):
    button = get_child(panel, 116)
    if not button or window_pid(button) != owner or not post_message(panel, 0x0111, 116, button):
        raise RuntimeError("The candidate did not expose the background publication control")

    def own_dialog():
        return next((hwnd for hwnd in enumerated(enum_windows, desktop)
                     if window_pid(hwnd) == owner and class_name(hwnd) == "#32770"
                     and get_window(hwnd, 4) == panel and is_visible(hwnd)), None)

    dialog = wait_for(own_dialog, "owned Windows save dialog", 12)
    controls = enumerated(enum_children, dialog)
    fields = [hwnd for hwnd in controls if window_pid(hwnd) == owner and class_name(hwnd) == "Edit"
              and is_visible(hwnd) and get_child_id(hwnd) == 1001]
    accept = get_child(dialog, 1)
    if len(fields) != 1 or not accept or window_pid(accept) != owner:
        structure = [(class_name(hwnd), get_child_id(hwnd)) for hwnd in controls if window_pid(hwnd) == owner]
        raise RuntimeError(f"The scoped dialog did not expose its filename edit: {structure}")
    requested = C.create_unicode_buffer(str(path))
    if not send(fields[0], 0x000C, parameter=C.addressof(requested)) or not post_message(dialog, 0x0111, 1, accept):
        raise RuntimeError("Could not select the exact E-drive publication file")
    wait_for(lambda: not own_dialog(), "dismissed scoped save dialog", 10)


def run(candidate, fixture, reader, root, report):
    current = input_desktop()
    desktop_name = "VN_Publication_" + uuid.uuid4().hex
    original = get_desktop(current_thread())
    alternate = create_desktop(desktop_name, None, None, 0, 0x01FF, None)
    if not alternate:
        raise C.WinError(C.get_last_error())
    source = app = source_window = panel = None
    try:
        if not set_desktop(alternate):
            raise C.WinError(C.get_last_error())
        trace = root / "scene.jsonl"
        source = Process(fixture, ("--no-activate", "--x", "140", "--y", "160", "--log", trace), desktop_name, root)
        source_window = wait_for(lambda: ready_event(trace, source.pid), "owned source fixture")["hwnd"]
        app = Process(candidate, ("--classic",), desktop_name, candidate.parent)
        panel = wait_for(lambda: find_window(CONTROL_CLASS, None), "new settings panel")
        if window_pid(panel) != app.pid:
            raise RuntimeError("The alternate desktop settings window does not belong to the exact candidate")
        def only_fixture():
            games = get_child(panel, 104)
            count = send(games, 0x0146) if games else 0   # CB_GETCOUNT
            if count > 1:
                raise RuntimeError("The alternate desktop must expose only the original owned window")
            return games if count == 1 else None

        games = wait_for(only_fixture, "ready game list containing only the original fixture")
        send(games, 0x014E, 0)   # CB_SETCURSEL
        send(panel, 0x0111, (1 << 16) | 104, games)   # CBN_SELCHANGE
        canvas = get_child(panel, 118)
        coordinates = get_child(panel, 117)
        if not canvas or not coordinates or send(canvas, 0x0147) != 2:  # CB_GETCURSEL
            raise RuntimeError("The original settings window is missing its streaming controls or default")
        send(canvas, 0x014E, 0)
        send(coordinates, 0x00F1, 1)  # BM_SETCHECK
        bounds = W.RECT()
        report["settings_panel_created"] = bool(get_window_rect(panel, C.byref(bounds)))

        first = root / "interactive-first.vns"
        fill_dialog(alternate, panel, app.pid, first)
        report["native_save_dialog_observed"] = True
        wait_for(lambda: manifest_metadata(first), "actual background publication from the panel", 24)
        picture = subprocess.run([str(reader), "--read-manifest", str(first)], cwd=reader.parent,
                                 capture_output=True, timeout=12, check=True)
        frame = json.loads(picture.stdout)
        if (frame["producer_pid"] != app.pid or not frame["nonblack_samples"] or
                (frame["width"], frame["height"]) != (960, 720)):
            raise RuntimeError("the actual GUI export did not publish the original picture")
        report["gui_first_frame"] = frame
        geometry = first.with_suffix(".vnv")
        if not geometry.exists():
            raise RuntimeError("The optional checkbox did not reserve a matching geometry file")
        report["geometry_requested"] = True
        report["geometry_data_available"] = bool(reserved_metadata(geometry))
        post_message(panel, 0x0111, 102, get_child(panel, 102))
        wait_for(lambda: not first.exists() and not geometry.exists(), "manual stop reclaiming the selected files", 10)
        report["file_reclaimed_on_manual_stop"] = True

        busy = root / "occupied.vns"
        busy.write_bytes(b"original fixture bytes")
        fill_dialog(alternate, panel, app.pid, busy)
        if busy.read_bytes() != b"original fixture bytes":
            raise RuntimeError("Existing destination bytes changed")
        report["existing_destination_preserved"] = True

        second = root / "interactive-source-close.vns"
        fill_dialog(alternate, panel, app.pid, second)
        wait_for(lambda: manifest_metadata(second), "second interactive publication", 18)
        source_status = source.close(source_window)
        source = None
        if source_status:
            raise RuntimeError("Original fixture did not close normally")
        wait_for(lambda: not second.exists() and not second.with_suffix(".vnv").exists(),
                 "source close reclaiming the selection", 10)
        if app.poll() is not None or window_pid(panel) != app.pid or reserved_metadata(second):
            raise RuntimeError("The control panel cannot continue after its selected window closes")
        report["source_close_retained_panel"] = True
    finally:
        if app is not None:
            report["app_exit_code"] = app.close(panel)
        if source is not None:
            report["source_exit_code"] = source.close(source_window)
        restored = set_desktop(original)
        close_desktop(alternate)
        report["input_desktop_remained_active"] = bool(restored and input_desktop() == current)
    if report.get("app_exit_code") != 0 or not report["input_desktop_remained_active"]:
        raise RuntimeError("The candidate or alternate-desktop control did not clean up")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("scaler", "fixture", "reader"):
        parser.add_argument(f"--{name}", required=True)
    args = parser.parse_args()
    candidate = artifact(args.scaler, "VnUpscaler.exe")
    fixture = artifact(args.fixture, "VnEngineFixture.exe")
    reader = artifact(args.reader, "SharedTextureCheck.exe")
    root = Path(tempfile.mkdtemp(prefix="native-gui-publication-", dir=PROJECT_ROOT / "work"))
    print(root, flush=True)
    image = candidate_copy(candidate, root / "candidate")
    report = {"status": "fail", "sha256": hashlib.sha256(image.read_bytes()).hexdigest()}
    try:
        run(image, fixture, reader, root, report)
        report["status"] = "pass"
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        report["error"] = str(error)
    finally:
        (root / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(report["status"], report.get("error", ""))
    return int(report["status"] != "pass")


if __name__ == "__main__":
    raise SystemExit(main())
