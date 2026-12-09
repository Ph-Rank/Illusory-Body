"""Close a game that saves its window on every resize, then reopen it without the scaler."""
import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
from pathlib import Path
import tempfile
import uuid

from default_play_probe import Interface
from gui_publication_probe import (
    Process, close_desktop, create_desktop, current_thread, get_desktop, input_desktop, set_desktop,
)
from hybrid_probe import candidate_copy
from run_fixture import (
    PROJECT_ROOT, artifact, bind, find_window, ready_event, set_thread_dpi, wait_for, window_pid,
)
from uu_aligned_probe import bounds, get_window, is_visible, pixel_client, rows


def exercise(app, fixture, root, desktop, ui, report, label, *, mapped=False, old=False, early=False, crash=False):
    folder = root / label
    folder.mkdir()
    setting, log = folder / "placement.txt", folder / "events.jsonl"
    args = ["--x", -48 if mapped else 125, "--y", 148, "--width", 640, "--height", 480,
            "--no-activate", "--remember-window", setting, "--log", log]
    if mapped:
        args.append("--mapped-window")
    scene = host = window = None

    def launch():
        nonlocal scene, window
        scene = Process(fixture, args, desktop, folder)
        window = wait_for(lambda: ready_event(log, scene.pid), "game launch")["hwnd"]
        return bounds(window), pixel_client(window)

    def close_game():
        nonlocal scene
        status = scene.close(window)
        scene = None
        if status != 0:
            raise RuntimeError(f"game did not exit normally: {status}")

    try:
        initial = launch()
        original_setting = setting.read_bytes()
        host = Interface(app, desktop, folder)
        host.send(op="connect", window=ui)
        host.send(op="select", id=window)
        host.send(op="action", value="start")
        output_bounds = None
        if not early:
            wait_for(lambda: host.send(op="status")["runtime"]["state"] == "active", "first frame", 26)
            overlay = find_window("VN_Upscaler_Scaling", "VN Upscaler")
            if not overlay or window_pid(overlay) != host.process.pid or get_window(overlay, 4) != window:
                raise AssertionError("render window belongs to a different session")
            output_bounds = bounds(overlay)
            if mapped:
                if output_bounds[2] - output_bounds[0] <= initial[1][2] - initial[1][0]:
                    raise AssertionError("mapped engine did not receive an enlarged output")
            elif not is_visible(overlay):
                raise AssertionError("aligned output was invisible")
        during = bounds(window), pixel_client(window)
        game_pid = scene.pid
        if crash:
            status = host.process.close()
            host.sender.close()
            host.reader.close()
            host = None
            if status != 99:
                raise AssertionError("fixture did not forcibly terminate its scaler")
            close_game()
        else:
            close_game()
            if early:
                wait_for(lambda: host.send(op="status")["runtime"]["state"] == "idle", "source closed during startup")
            host.close()  # Close the WinUI connection without sending Stop.
            host = None
        saved = setting.read_bytes()
        log_first, log = log, folder / "reopened.jsonl"
        args[args.index("--log") + 1] = log
        reopened = launch()
        record = dict(case=label, initial=initial, during=during, output=output_bounds,
                      saved=saved.decode().strip(), reopened=reopened)
        report["cases"].append(record)
        if old:
            if during == initial or reopened != during or saved == original_setting:
                raise AssertionError("previous release did not reproduce the saved enlargement")
        else:
            if during != initial or saved != original_setting or reopened != initial:
                raise AssertionError("game window or its saved preferences changed")
            seen_ready = False
            for row in rows(log_first, game_pid):
                if row["event"] == "ready":
                    seen_ready = True
                if seen_ready and row["event"] in {"size", "move", "ready"}:
                    if (row["width"], row["height"]) != (640, 480):
                        raise AssertionError("source was resized temporarily during the session")
            if not seen_ready:
                raise AssertionError("missing first launch's geometry history")
        close_game()
    finally:
        try:
            if host: host.close()
        finally:
            if scene: scene.close(window)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler", required=True)
    parser.add_argument("--fixture", required=True)
    parser.add_argument("--baseline", action="store_true", help="require the older build to reproduce the defect")
    options = parser.parse_args()
    scaler = artifact(options.scaler, "VnUpscaler.exe")
    fixture = artifact(options.fixture, "VnEngineFixture.exe")
    root = Path(tempfile.mkdtemp(prefix="window-persistence-", dir=PROJECT_ROOT / "work"))
    print(root, flush=True)
    report = dict(status="failed", scaler_sha256=hashlib.sha256(scaler.read_bytes()).hexdigest(), cases=[])
    original, active = get_desktop(current_thread()), input_desktop()
    name = "VN_WindowPersistence_" + uuid.uuid4().hex
    desk = create_desktop(name, None, None, 0, 0x1ff, None)
    ui = None
    try:
        if not desk or not set_desktop(desk) or not set_thread_dpi(W.HANDLE(-4)):
            raise C.WinError()
        create = bind("CreateWindowExW", W.HWND, W.DWORD, W.LPCWSTR, W.LPCWSTR, W.DWORD,
                      C.c_int, C.c_int, C.c_int, C.c_int, W.HWND, W.HMENU, W.HINSTANCE, W.LPVOID)
        ui = create(0, "STATIC", "VN test interface", 0x80000000, 0, 0, 8, 8, None, None, None, None)
        if not ui: raise C.WinError()
        app = candidate_copy(scaler, root / "candidate")
        exercise(app, fixture, root, name, ui, report, "game-first", old=options.baseline)
        if not options.baseline:
            exercise(app, fixture, root, name, ui, report, "projected-game-first", mapped=True)
            exercise(app, fixture, root, name, ui, report, "closed-during-start", early=True)
            exercise(app, fixture, root, name, ui, report, "scaler-killed", mapped=True, crash=True)
        if input_desktop() != active:
            raise AssertionError("interactive desktop changed")
        report["status"] = "pass"
    except Exception as error:
        report["error"] = repr(error)
        raise
    finally:
        if ui: bind("DestroyWindow", W.BOOL, W.HWND)(ui)
        set_desktop(original)
        if desk: close_desktop(desk)
        (root / "result.json").write_text(json.dumps(report, indent=2), "utf-8")


if __name__ == "__main__":
    main()
