"""Verify title-specific profiles through the normal panel and detached native startup."""

import argparse
import ctypes as C
import ctypes.wintypes as W
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

from run_fixture import (
    CONTROL_CLASS, CREATE_NO_WINDOW, PROJECT_ROOT, artifact, bind, close_ours, find_window, foreground_window,
    is_visible, manifest_metadata, post_message, ready_event, wait_for, window_pid,
)
from stream_probe import cursor_position


FIXTURE_CLASS = "VNUpscalerOriginalFixture"
TITLES = ("VN Owned Profile Fixture | Letter", "VN Owned Profile Fixture | Harbor", "VN Owned Profile Fixture | Changed")
GAME_ID, EFFECT_ID, SAVE_ID, SCOPE_ID = 104, 112, 103, 115
WM_COMMAND, WM_SETTEXT, CBN_SELCHANGE = 0x0111, 0x000C, 1
CB_GETCURSEL, CB_SETCURSEL, CB_FINDSTRINGEXACT = 0x0147, 0x014E, 0x0158
BM_GETCHECK, BM_SETCHECK = 0x00F0, 0x00F1
GET_CONTROL = bind("GetDlgItem", W.HWND, W.HWND, C.c_int)
SEND_TIMEOUT = bind("SendMessageTimeoutW", W.LPARAM, W.HWND, W.UINT, W.WPARAM, W.LPARAM, W.UINT,
                    W.UINT, C.POINTER(C.c_size_t))


def send(hwnd, owner, message, wparam=0, lparam=0):
    if window_pid(hwnd) != owner:
        raise RuntimeError("The message would leave its owned test process")
    result = C.c_size_t()
    if not SEND_TIMEOUT(hwnd, message, wparam, lparam, 0x2, 850, C.byref(result)):
        raise RuntimeError(f"Owned message {message:#x} timed out")
    return C.c_ssize_t(result.value).value


def send_text(hwnd, owner, message, value, wparam=0):
    buffer = C.create_unicode_buffer(value)
    return send(hwnd, owner, message, wparam, C.addressof(buffer))


def launch_fixture(exe, root, label, x):
    logfile = root / f"novel-{x}.jsonl"
    process = subprocess.Popen([str(exe), "--x", str(x), "--y", "210", "--log", str(logfile), "--no-activate",
                                "--profile-caption", label], cwd=root, creationflags=CREATE_NO_WINDOW)
    try:
        event = wait_for(lambda: ready_event(logfile, process.pid), "exact original caption fixture")
        return process, event["hwnd"]
    except BaseException:
        close_ours(None, process)
        raise


def find_panel(process):
    hwnd = find_window(CONTROL_CLASS, None)
    return hwnd if hwnd and window_pid(hwnd) == process.pid else None


def profile(executable, bounds, effect, caption=None):
    result = {"executable": str(executable), "captureBounds": bounds, "effect": effect, "capture": 0}
    if caption is not None:
        result.update({"windowTitle": caption, "windowClass": FIXTURE_CLASS})
    return result


def save_config(file, fixture):
    file.parent.mkdir()
    original = {"version": 1, "games": [profile(fixture, [0, 0, 1, 1], 3)], "windowProfiles": [
        profile(fixture, [0.125, 0, 0.875, 1], 3, TITLES[0]), profile(fixture, [0, 0.125, 1, 0.875], 4, TITLES[1])],
    }
    file.write_text(json.dumps(original, indent=2) + "\n", encoding="utf-8")


def capture(exe, root, reader, selector, title, expected, extra=()):
    manifest = root / f"{title}.vns"
    args = [str(exe), *selector, "--render-only", "1600x1080", "--share-texture", str(manifest), *extra]
    process = subprocess.Popen(args, cwd=exe.parent, creationflags=CREATE_NO_WINDOW)
    panel = None
    try:
        panel = wait_for(lambda: find_panel(process), "exact detached control")
        if is_visible(panel):
            raise RuntimeError("Detached mode activated the profile panel")
        wait_for(lambda: manifest_metadata(manifest), "profile capture from the requested source", 15)
        result = subprocess.run([str(reader), "--read-manifest", str(manifest)], cwd=root, check=True, timeout=12,
                                capture_output=True)
        frame = json.loads(result.stdout)
        measured = (frame["width"], frame["height"])
        if measured != expected or frame["producer_pid"] != process.pid or frame["color_samples"] < 20:
            raise RuntimeError(f"{title} used {measured}, expected the scoped profile dimensions {expected}")
    finally:
        close_ours(panel, process)
    if manifest.exists():
        raise RuntimeError("Detached profile manifest remained after exit")
    return measured


def verify_rejected_title(exe, fixture, root):
    manifest = root / "wrong-title-class.vns"
    command = [str(exe), "--attach", str(fixture), "--attach-title", TITLES[1], "--attach-class", FIXTURE_CLASS.lower(),
               "--wait-seconds", "1", "--render-only", "1600x1080", "--share-texture", str(manifest)]
    wrong = subprocess.run(command, cwd=exe.parent, creationflags=CREATE_NO_WINDOW, timeout=8)
    if wrong.returncode != 5 or manifest.exists():
        raise RuntimeError("A wrong window class should time out and remove its unused manifest")
    syntax = subprocess.run([str(exe), "--attach-title", TITLES[1]], cwd=exe.parent,
                            creationflags=CREATE_NO_WINDOW, timeout=5)
    if syntax.returncode != 2:
        raise RuntimeError("A title filter without an executable attachment was accepted")


def panel_roundtrip(exe, config, fixture, alpha, alpha_pid, original_foreground):
    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    startup.wShowWindow = 4  # SW_SHOWNOACTIVATE
    process = subprocess.Popen([str(exe)], cwd=exe.parent, startupinfo=startup, creationflags=CREATE_NO_WINDOW)
    panel = None
    try:
        def visible_panel():
            found = find_panel(process)
            return found if found and is_visible(found) else None

        panel = wait_for(visible_panel, "the visible, nonactivating owned Settings panel")
        if foreground_window() != original_foreground:
            raise RuntimeError("The panel changed foreground during its nonactivating launch")
        game, effect, scope = (GET_CONTROL(panel, ident) for ident in (GAME_ID, EFFECT_ID, SCOPE_ID))
        if not game or not effect or not scope:
            raise RuntimeError("The actual profile controls were missing")

        def current(caption):
            label = f"{caption}  [{fixture.name}]"
            index = send_text(game, process.pid, CB_FINDSTRINGEXACT, label, W.WPARAM(-1).value)
            if index < 0:
                raise RuntimeError(f"Exact original window was absent from the Settings list: {label}")
            send(game, process.pid, CB_SETCURSEL, index)
            send(panel, process.pid, WM_COMMAND, GAME_ID | (CBN_SELCHANGE << 16), game)
            return (send(effect, process.pid, CB_GETCURSEL), send(scope, process.pid, BM_GETCHECK))

        if current(TITLES[0]) != (3, 1) or current(TITLES[1]) != (4, 1) or current(TITLES[0]) != (3, 1):
            raise RuntimeError("The real panel did not present two independent title profiles")
        send(effect, process.pid, CB_SETCURSEL, 9)
        send(panel, process.pid, WM_COMMAND, SAVE_ID)
        saved = json.loads(config.read_text(encoding="utf-8"))
        scopes = {entry["windowTitle"]: entry for entry in saved["windowProfiles"]}
        if saved["games"][0]["effect"] != 3 or scopes[TITLES[0]]["effect"] != 9 or scopes[TITLES[1]]["effect"] != 4:
            raise RuntimeError("Editing one title changed another title or the executable default")

        previous = config.read_bytes()
        send_text(alpha, alpha_pid, WM_SETTEXT, TITLES[2])
        send(effect, process.pid, CB_SETCURSEL, 3)
        send(panel, process.pid, WM_COMMAND, SAVE_ID)
        if config.read_bytes() != previous:
            raise RuntimeError("A changed caption wrote pending scoped settings to disk")

        send_text(alpha, alpha_pid, WM_SETTEXT, "\u3000" + TITLES[0] + "\u00a0")
        send(effect, process.pid, CB_SETCURSEL, 10)
        send(panel, process.pid, WM_COMMAND, SAVE_ID)
        saved = json.loads(config.read_text(encoding="utf-8"))
        scopes = {entry["windowTitle"]: entry for entry in saved["windowProfiles"]}
        if scopes[TITLES[0]]["effect"] != 10 or len(scopes) != 2:
            raise RuntimeError("A padding-only title change did not retain the original scope")
        send_text(alpha, alpha_pid, WM_SETTEXT, TITLES[0])
        send(effect, process.pid, CB_SETCURSEL, 9)
        send(scope, process.pid, BM_SETCHECK, 0)
        send(panel, process.pid, WM_COMMAND, SAVE_ID)
        saved = json.loads(config.read_text(encoding="utf-8"))
        if (saved["games"][0]["effect"] != 9 or saved["games"][0]["captureBounds"] != [0.125, 0, 0.875, 1]
                or len(saved["windowProfiles"]) != 1 or saved["windowProfiles"][0]["windowTitle"] != TITLES[1]):
            raise RuntimeError("Saving for the executable did not move only the chosen title to inheritance")
        if current(TITLES[0]) != (9, 0) or current(TITLES[1]) != (4, 1):
            raise RuntimeError("The resulting panel states do not match the disk data")
    finally:
        close_ours(panel, process)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("scaler", "fixture", "reader"):
        parser.add_argument(f"--{name}", required=True)
    parser.add_argument("--attachment-filters", action="store_true")
    args = parser.parse_args()
    candidate = artifact(args.scaler, "VnUpscaler.exe")
    fixture = artifact(args.fixture, "VnEngineFixture.exe")
    reader = artifact(args.reader, "SharedTextureCheck.exe")
    root = Path(tempfile.mkdtemp(prefix="native-window-profiles-", dir=PROJECT_ROOT / "work"))
    print(root, flush=True)
    result = {"status": "failed", "scaler_sha256": hashlib.sha256(candidate.read_bytes()).hexdigest(), "captures": {}}
    alpha = beta = alpha_window = beta_window = None
    try:
        foreground, cursor = foreground_window(), cursor_position()
        if not foreground or find_window(CONTROL_CLASS, None):
            raise RuntimeError("Need a stable separate foreground window and unused scaler slot")
        runtime = root / "candidate"
        runtime.mkdir()
        shutil.copytree(candidate.parent / "effects", runtime / "effects")
        exe = Path(shutil.copyfile(candidate, runtime / candidate.name))
        config = runtime / "config/vn-profiles.json"
        save_config(config, fixture)
        alpha, alpha_window = launch_fixture(fixture, root, TITLES[0], 220)
        beta, beta_window = launch_fixture(fixture, root, TITLES[1], 580)
        for source, label, expected, extra in ((alpha_window, "letter", (1080, 1080), ()),
                                                (beta_window, "harbor", (1600, 900), ()),
                                                (beta_window, "harbor-override", (1440, 1080), ("--crop", "0,0,1,1"))):
            result["captures"][label] = capture(exe, root, reader, ("--window", str(source)), label, expected, extra)
        if args.attachment_filters:
            selected = ("--attach", str(fixture), "--attach-title", "\u3000" + TITLES[1], "--attach-class", FIXTURE_CLASS)
            result["captures"]["attachment-between-two-titles"] = capture(
                exe, root, reader, selected, "attachment-between-two-titles", (1600, 900))
            verify_rejected_title(exe, fixture, root)
            result["wrong_class_and_standalone_title_rejected"] = True
        panel_roundtrip(exe, config, fixture, alpha_window, alpha.pid, foreground)
        result["panel_save_and_change_guard"] = True

        send_text(alpha_window, alpha.pid, WM_SETTEXT, TITLES[2])
        result["captures"]["new-title-default"] = capture(exe, root, reader, ("--window", str(alpha_window)),
                                                          "new-title-default", (1080, 1080))
        close_ours(alpha_window, alpha)
        result["captures"]["attachment-title"] = capture(exe, root, reader, ("--attach", str(fixture)), "attachment-title", (1600, 900))
        if foreground_window() != foreground or cursor_position() != cursor:
            raise RuntimeError("Scoped tests changed the separate foreground or system cursor")
        result["status"] = "pass"
    except (OSError, RuntimeError, ValueError, KeyError, subprocess.SubprocessError) as error:
        result["error"] = str(error)
    finally:
        close_ours(alpha_window, alpha)
        close_ours(beta_window, beta)
        (root / "result.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
        print(json.dumps({"status": result["status"], "error": result.get("error")}))
    return int(result["status"] != "pass")


if __name__ == "__main__":
    raise SystemExit(main())
