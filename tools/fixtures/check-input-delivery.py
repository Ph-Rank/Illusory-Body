"""Compare queue delivery with semantic action in two offscreen original fixtures."""

import ctypes as C
import hashlib
import json
import runpy
import subprocess
import sys
import tempfile
import time
from pathlib import Path

FIXTURES = Path(__file__).resolve().parent
TARGETS = (1, 5, 9)
WM_MOUSEMOVE, WM_LBUTTONDOWN, WM_LBUTTONUP = 0x0200, 0x0201, 0x0202


def require(condition, error):
    if not condition:
        raise RuntimeError(error)


def probe(api, executable, work, position, desktop_span, background, polled, result):
    mode = "poll-cursor" if polled else "message"
    title = "VN Engine Fixture [GDI]"
    events = work / f"{mode}.jsonl"
    command = [str(executable), "--renderer", "gdi", "--width", "480", "--height", "320", "--duration", "12",
               "--x", str(position[0]), "--y", str(position[1]), "--log", str(events), "--log-move"]
    if polled:
        command.append("--poll-cursor")
    process = subprocess.Popen(command, cwd=work, creationflags=subprocess.CREATE_NO_WINDOW)
    pinned = None
    hwnd = None

    def is_target(item):
        return item["class"] == api["NATIVE_CLASS"] and item["title"] == title and item["visible"]

    def check_scope():
        require(process.poll() is None and hwnd != background[0] and
                any(is_target(item) and item["hwnd"] == hwnd for item in api["list_windows"](process.pid)),
                "the exact offscreen fixture is no longer available")
        require((api["foreground"](), api["cursor_position"]()) == background,
                "foreground or cursor changed independently of the scoped comparison")

    try:
        pinned = api["pin_fixture_process"](process.pid, executable)
        ready = api["fixture_ready"](events, "gdi")
        window = api["await_window"](process.pid, is_target, 3)
        hwnd = window["hwnd"]
        require(ready["hwnd"] == hwnd and ready["pid"] == process.pid and ready["renderer"] == "gdi",
                "fixture telemetry did not match the launched window")
        check_scope()
        client = api["screen_client"](hwnd)
        require(client[2] <= desktop_span[0] or client[0] >= desktop_span[1],
                "Windows did not leave the original fixture outside the virtual desktop")
        px, py = background[1]
        require(not (client[0] <= px < client[2] and client[1] <= py < client[3]),
                "desktop cursor lies inside the original fixture")
        width, height = ready["width"], ready["height"]
        points = [(width * ((target - 1) % 3 * 3 + 2) // 10,
                   height * ((target - 1) // 3 * 3 + 2) // 10) for target in TARGETS]
        result.update(pid=process.pid, hwnd=hwnd, client=client, points=points, queued=[])
        for x, y in points:
            check_scope()
            packed = (y << 16) | x
            for message, flags in ((WM_MOUSEMOVE, 0), (WM_LBUTTONDOWN, 1), (WM_LBUTTONUP, 0)):
                posted = bool(api["post"](hwnd, message, flags, packed))
                result["queued"].append(posted)
                require(posted, f"PostMessageW rejected message {message:#06x}")
            time.sleep(0.08)
        time.sleep(0.15)
        check_scope()

        records = api["input_events"](events, "gdi")
        releases = [item for item in records if item["event"] == "left-up"]
        downs = [item for item in records if item["event"] == "left-down"]
        advances = [item["line"] for item in records if item["event"] == "advance"]
        result.update(releases=releases, advances=advances)
        for buttons in (downs, releases):
            require([(item["x"], item["y"], item["target"]) for item in buttons] ==
                    [(*point, target) for point, target in zip(points, TARGETS)],
                    "fixture received an unexpected coordinate or target")
            require(all((item["physical_cursor_x"], item["physical_cursor_y"]) == background[1]
                        for item in buttons), "source sampled a changed physical cursor")
        require(advances == ([] if polled else [1, 2, 3]), "engine action did not match this fixture's input policy")
        if polled:
            require(all(item["polled_target"] == item["effective_target"] == 0 for item in releases),
                    "cursor-polling fixture selected a target outside the actual cursor")
    finally:
        if hwnd and process.poll() is None and any(
                item["hwnd"] == hwnd and is_target(item) for item in api["list_windows"](process.pid)):
            api["post"](hwnd, 0x0010, 0, 0)  # WM_CLOSE
        try:
            try:
                result["process_exit"] = process.wait(timeout=2)
            except subprocess.TimeoutExpired:
                process.terminate()
                result["process_exit"] = process.wait(timeout=3)
        finally:
            if pinned:
                api["close_handle"](pinned)
    require(result["process_exit"] == 0, "original fixture did not exit cleanly")


def main():
    if sys.argv[1:]:
        raise SystemExit("This check takes no target arguments. It launches only the staged original fixture.")
    api = runpy.run_path(str(FIXTURES / "test-capture.py"))
    require(api["set_dpi"](C.c_void_p(-4)), "cannot select physical per-monitor DPI coordinates")
    work_root = api["WORK"].resolve(strict=True)
    require(work_root.drive.upper() == "E:", "fixture evidence must stay on E:")
    work = Path(tempfile.mkdtemp(prefix="input-delivery-", dir=work_root))
    result = {"status": "failed", "cases": {"message": {}, "poll-cursor": {}}}
    try:
        executable = api["e_executable"](api["NATIVE_FIXTURES"] / "VnEngineFixture.exe")
        require(executable.parent == api["NATIVE_FIXTURES"], "fixture path does not match the staged build")
        result["fixture_path"] = str(executable)
        result["fixture_sha256"] = hashlib.sha256(executable.read_bytes()).hexdigest()
        background = (api["foreground"](), api["cursor_position"]())
        get_metric = api["bind"]("GetSystemMetrics", C.c_int, C.c_int)
        left = get_metric(76)  # SM_XVIRTUALSCREEN
        right = left + get_metric(78)  # SM_CXVIRTUALSCREEN
        x = right + 128 if right < 29000 else left - 2048
        y = get_metric(77)  # SM_YVIRTUALSCREEN
        require(left < right and -31900 < x < 31900, "no offscreen fixture position for this virtual desktop")
        result["desktop_horizontal_bounds"] = [left, right]
        for case, polled in (("message", False), ("poll-cursor", True)):
            probe(api, executable, work, (x, y), (left, right), background, polled, result["cases"][case])
        require((api["foreground"](), api["cursor_position"]()) == background, "foreground or cursor changed")
        result["foreground_unchanged"] = result["cursor_unchanged"] = True
        result["status"] = "passed"
    except Exception as exc:
        result["error"] = str(exc)
    finally:
        (work / "result.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
        print(f"{result['status']}: {work / 'result.json'}")
    return 0 if result["status"] == "passed" else 1


if __name__ == "__main__":
    raise SystemExit(main())