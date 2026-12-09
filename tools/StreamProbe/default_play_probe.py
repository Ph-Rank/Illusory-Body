"""Exercise the same select/start/stop pipe commands as the portable WinUI, on a private desktop."""
import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
import msvcrt
import os
from pathlib import Path
import tempfile
import uuid

from game_window_fit_probe import set_style
from gui_publication_probe import (
    Process, close_desktop, create_desktop, current_thread, get_desktop, input_desktop, set_desktop,
)
from hybrid_probe import candidate_copy
from run_fixture import PROJECT_ROOT, artifact, bind, ready_event, set_thread_dpi, set_window_pos, wait_for
from uu_aligned_probe import bounds, get_style, rows, scenario


class Interface:
    def __init__(self, app, desktop, root):
        child_input, sender = os.pipe()
        reader, child_output = os.pipe()
        self.sender = os.fdopen(sender, "wb", buffering=0)
        self.reader = os.fdopen(reader, "rb", buffering=0)
        with os.fdopen(child_input, "rb") as receive, os.fdopen(child_output, "wb") as reply, (root / "host.err").open("ab") as log:
            handles = [msvcrt.get_osfhandle(stream.fileno()) for stream in (receive, reply, log)]
            for handle in handles:
                os.set_handle_inheritable(handle, True)
            self.process = Process(app, ("--ui-session", os.getpid(), "zh-Hans"), desktop, app.parent, stdio=handles)

    def send(self, **request):
        self.sender.write(json.dumps(request).encode() + b"\n")
        available = W.DWORD()
        handle = msvcrt.get_osfhandle(self.reader.fileno())
        peek = C.windll.kernel32.PeekNamedPipe
        wait_for(lambda: peek(W.HANDLE(handle), None, 0, None, C.byref(available), None) and available.value,
                 "WinUI host reply", 12)
        reply = json.loads(self.reader.readline())
        if not reply["ok"]:
            raise AssertionError(f"{request} rejected: {reply['runtime']}")
        return reply

    def close(self):
        self.sender.close()
        try:
            wait_for(lambda: self.process.poll() is not None, "UI disconnect releases the host", 10)
        finally:
            self.reader.close()
            status = self.process.close()
        if status:
            raise RuntimeError(f"Host exit code {status}")


def run(app, fixture, root, report):
    original_desktop, active = get_desktop(current_thread()), input_desktop()
    name = "VN_DefaultPlay_" + uuid.uuid4().hex
    desk = create_desktop(name, None, None, 0, 0x1ff, None)
    if not desk:
        raise C.WinError()
    interface = scene = window = client = None
    try:
        if not set_desktop(desk) or not set_thread_dpi(W.HANDLE(-4)):
            raise C.WinError()
        make = bind("CreateWindowExW", W.HWND, W.DWORD, W.LPCWSTR, W.LPCWSTR, W.DWORD,
                    C.c_int, C.c_int, C.c_int, C.c_int, W.HWND, W.HMENU, W.HINSTANCE, W.LPVOID)
        client = make(0, "STATIC", "VN test interface", 0x80000000, 0, 0, 8, 8, None, None, None, None)
        if not client:
            raise C.WinError()
        log = root / "scene.jsonl"
        scene = Process(fixture, ("--x", 120, "--y", 142, "--width", 640, "--height", 480,
                                  "--first-frame-reply-ms", 900, "--no-activate", "--log", log), name, root)
        window = wait_for(lambda: ready_event(log, scene.pid), "original fixture")["hwnd"]
        original = bounds(window)

        def connect():
            nonlocal interface
            interface = Interface(app, name, root)
            interface.send(op="connect", window=client)
            return interface.send(op="select", id=window)

        def action(value):
            return interface.send(op="action", value=value)["runtime"]

        def play(label):
            action("start")
            wait_for(lambda: interface.send(op="status")["runtime"]["state"] == "active", label, 27)
            scenario(scene, window, interface.process, log, report, label, False)

        first = connect()
        if first["settings"]["effect"] != 0 or first["settings"]["capture"] != 3:
            raise AssertionError("fresh configuration did not use the player's default image settings")
        play("fresh-default")
        if not any(row["event"] == "first-frame-reply-end" for row in rows(log, scene.pid)):
            raise AssertionError("the fixture did not exercise its 900 ms first-frame response")
        if bounds(window) != original:
            raise AssertionError("default start changed the original game window")
        action("stop")
        wait_for(lambda: bounds(window) == original, "original position and size after stop")
        wait_for(lambda: interface.send(op="status")["runtime"]["state"] == "idle", "stopped")
        action("start")
        action("stop")
        wait_for(lambda: bounds(window) == original, "quick start/stop preserves original placement")
        interface.close()
        interface = None

        config = app.parent / "config" / "vn-profiles.json"
        config.parent.mkdir(exist_ok=True)
        previous = json.dumps({"version": 1, "games": [{"executable": str(fixture), "effect": 1,
            "capture": 1, "streaming": True, "alignedInput": False, "dialogue": [0, 0, .1, .1, 8, 1]}]}).encode()
        config.write_bytes(previous)
        legacy = connect()
        if legacy["settings"]["effect"] != 0 or legacy["settings"]["capture"] != 1:
            raise AssertionError("legacy manual preset failed to adopt integrated play")
        play("legacy-profile")
        interface.close()
        interface = None
        wait_for(lambda: bounds(window) == original, "closing UI preserves the original game")
        if config.read_bytes() != previous:
            raise AssertionError("opening the old profile rewrote the file")
        connect()
        play("before-player-move")
        if not set_window_pos(window, None, original[0] + 9, original[1] + 7, 0, 0, 0x0015):
            raise C.WinError()
        moved = bounds(window)
        action("stop")
        wait_for(lambda: interface.send(op="status")["runtime"]["state"] == "idle", "stopped after manual move")
        if bounds(window) != moved or moved == original:
            raise AssertionError("stop undid the player's move")
        if not set_style(window, -16, get_style(window, -16) & ~0x40000):
            raise C.WinError()
        if not set_window_pos(window, None, *original[:2], original[2] - original[0], original[3] - original[1], 0x0034):
            raise C.WinError()
        fixed = bounds(window)
        play("fixed-size")
        if bounds(window) != fixed:
            raise AssertionError("fixed game was moved or resized by automatic play")
        action("stop")
        interface.close()
        interface = None
        scene.close(window)
        scene = None
        log = root / "fixed-canvas.jsonl"
        scene = Process(fixture, ("--x", 120, "--y", 142, "--width", 640, "--height", 480,
                                  "--fixed-canvas", "--no-activate", "--log", log), name, root)
        window = wait_for(lambda: ready_event(log, scene.pid), "fixed canvas inside a resizable window")["hwnd"]
        native_bounds = bounds(window)
        connect()
        action("start")
        wait_for(lambda: interface.send(op="status")["runtime"]["state"] == "active", "continued play")
        if bounds(window) != native_bounds:
            raise AssertionError("fixed drawing area changed its original footprint")
        scenario(scene, window, interface.process, log, report, "fixed-canvas", False)
        action("stop")
        engine_log = (app.parent / "logs/vn-upscaler.log").read_text("utf-8", errors="replace")
        if "Automatic dialogue protection active" not in engine_log:
            raise AssertionError("the real renderer did not initialize automatic dialogue protection")
        interface.close()
        interface = None
        scene.close(window)
        scene = None
        log = root / "late-first-frame.jsonl"
        scene = Process(fixture, ("--x", 120, "--y", 142, "--width", 640, "--height", 480,
                                  "--first-frame-reply-ms", 3400, "--no-activate", "--log", log), name, root)
        window = wait_for(lambda: ready_event(log, scene.pid), "delayed-response window")["hwnd"]
        before_timeout = bounds(window)
        connect()
        action("start")

        def timeout_reported():
            status = interface.send(op="status")["runtime"]
            return status["state"] == "idle" and "该窗口当前不可用" in status["status"]

        wait_for(timeout_reported, "bounded failure reported to the same UI", 25)
        wait_for(lambda: bounds(window) == before_timeout, "original geometry after the real timeout")
        wait_for(lambda: any(row["event"] == "first-frame-reply-end" for row in rows(log, scene.pid)),
                 "the fixture finished its 3400 ms first-frame response")
        play("retry-after-late-first-frame")
        action("stop")
        report.update(fresh_capture="automatic", original=original, fixed=fixed,
                      stop_preserved=True, disconnect_preserved=True, player_move_preserved=True,
                      old_profile_preserved=True, fixed_canvas_preserved=True, slow_first_frame_ms=900,
                      timed_out_first_frame_ms=3400, retry_after_timeout=True)
        if input_desktop() != active:
            raise AssertionError("test switched the interactive desktop")
    finally:
        try:
            if interface: interface.close()
        finally:
            if scene: scene.close(window)
            if client: bind("DestroyWindow", W.BOOL, W.HWND)(client)
            set_desktop(original_desktop)
            close_desktop(desk)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler", required=True)
    parser.add_argument("--fixture", required=True)
    args = parser.parse_args()
    scaler = artifact(args.scaler, "VnUpscaler.exe")
    fixture = artifact(args.fixture, "VnEngineFixture.exe")
    root = Path(tempfile.mkdtemp(prefix="integrated-play-", dir=PROJECT_ROOT / "work"))
    print(root, flush=True)
    report = {"status": "failed", "scaler_sha256": hashlib.sha256(scaler.read_bytes()).hexdigest(), "stages": []}
    try:
        run(candidate_copy(scaler, root / "candidate"), fixture, root, report)
        report["status"] = "pass"
    except Exception as error:
        report["error"] = repr(error)
        raise
    finally:
        (root / "result.json").write_text(json.dumps(report, indent=2), "utf-8")


if __name__ == "__main__":
    main()
