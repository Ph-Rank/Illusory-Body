"""Exercise original RPG Maker MV choices and exact WGC output in an owned NW.js window."""
import argparse
import ctypes as c
import ctypes.wintypes as w
import hashlib
import json
import re
import runpy
import shutil
import subprocess
import tempfile
import time
from pathlib import Path


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
CHROMIUM_CLASS = "Chrome_WidgetWin_1"
CAPTURE_EXTENT = re.compile(r"\|_InitFrameSource\|捕获尺寸: (\d+)x(\d+)")
CAPTURE_RECT = re.compile(r"\|LogRects\|源矩形: (-?\d+),(-?\d+),(-?\d+),(-?\d+)")
OUTPUT_BOUNDS = (1600, 1080)


def capture_rect(log, offset):
    if not log.is_file():
        return None
    text = log.read_text(encoding="utf-8", errors="replace")[offset:]
    extents = CAPTURE_EXTENT.findall(text)
    rects = CAPTURE_RECT.findall(text)
    if extents and rects:
        left, top, right, bottom = rect = tuple(map(int, rects[-1]))
        if (right - left, bottom - top) == tuple(map(int, extents[-1])):
            return rect
    return None


def aspect_fit(width, height):
    out_width, out_height = OUTPUT_BOUNDS
    if out_height * width > out_width * height:
        return out_width, (out_width * height + width // 2) // width
    return (out_height * width + height // 2) // height, out_height


def scene_position(layout, client, x, y):
    left, top, width, height = layout["canvas"]
    dpr = layout["dpr"]
    return client[0] + (left + x * width / 800) * dpr, client[1] + (top + y * height / 600) * dpr


def roi_for_layout(layout, client, capture):
    points = [scene_position(layout, client, *point) for point in ((45, 100), (160, 160))]
    left, top, right, bottom = capture
    region = [(x - left) / (right - left) for x, _ in points]
    vertical = [(y - top) / (bottom - top) for _, y in points]
    values = [region[0], vertical[0], region[1], vertical[1]]
    if any(value < 0 or value > 1 for value in values):
        raise RuntimeError("expected color marker is outside the new MV capture rectangle")
    return tuple(f"{value:.7f}" for value in values)


def naive_stretch_position(client, x, y):
    left, top, right, bottom = client
    return left + x * (right - left) / 800, top + y * (bottom - top) / 600


def resize_window(probe, hwnd):
    bounds = w.RECT()
    if not probe["get_window_rect"](hwnd, c.byref(bounds)):
        raise RuntimeError("could not measure the original MV window before resize")
    width = bounds.right - bounds.left
    height = bounds.bottom - bounds.top
    no_move_order_activate = 0x0002 | 0x0004 | 0x0010 | 0x0200  # SWP_NOMOVE, NOZORDER, NOACTIVATE, NOOWNERZORDER
    if not probe["set_window_pos"](hwnd, None, 0, 0, width * 3 // 4, height, no_move_order_activate):
        raise RuntimeError("could not resize the exact original MV fixture without activating it")


def test(args, probe, fixture, shared, work, evidence):
    foreground = probe["foreground"]()
    cursor = probe["cursor_position"]()
    if not foreground:
        raise RuntimeError("keep a separate foreground window available for the detached test")
    engine = host = None
    try:
        engine, source = fixture["launch"](fixture["prepare"](), args.renderer, hidden=args.startup_only,
                                          native_frame=args.native_frame_and_resize)
        evidence["engine"] = source
        profile = Path(source["profile"])
        trace = Path(source["events"])
        until = shared["until"]

        def records():
            pages = fixture["events"](trace)
            if errors := [item for item in pages if item["event"] == "error"]:
                raise RuntimeError(f"original MV script failed: {errors[-1]}")
            return pages

        def page(event, after=0):
            return next((item for item in records()[after:] if item["event"] == event), None)

        initial = until(lambda: page("initialized"), "pinned CoreScript and Pixi initialization", 10)
        evidence["initialization"] = initial
        if initial["mode"] != args.renderer or not Path(initial["profile"]).is_relative_to(profile):
            raise RuntimeError("MV did not use its requested mode or private NW.js profile")
        ready = until(lambda: page("ready"), "original MV scene", 10)
        evidence["renderer"] = ready
        if (ready["mode"] != args.renderer or ready["logical"] != [800, 600]
                or not ready["chromium"].startswith("158.")
                or (args.renderer == "webgl" and not ready["renderer"])):
            raise RuntimeError(f"unexpected RPG Maker MV rendering details: {ready}")
        if args.startup_only:
            until(lambda: page("choices-open"), "original native MV choice window")
            if (probe["foreground"]() != foreground or probe["cursor_position"]() != cursor
                    or any(item["visible"] for item in probe["list_windows"](engine.pid))):
                raise RuntimeError("the hidden MV initialization affected desktop state")
            evidence.update(status="pass", hidden_only=True)
            return
        window = probe["await_window"](engine.pid, lambda item: item["visible"] and item["class"] == CHROMIUM_CLASS
                                       and item["title"] == source["caption"], 5)
        hwnd = window["hwnd"]
        viewport = probe["inspect_browser_client"](hwnd, engine.pid)
        child = viewport["hwnd"]
        if not args.native_frame_and_resize and (ready["canvas"] != [0, 0, 800, 600]
                or viewport["root_client"] != viewport["raw_child_client"]):
            raise RuntimeError(f"MV render canvas and HWND must have coincident bounds: {ready}, {viewport}")
        evidence["window"] = {**window, "viewport": viewport}
        if probe["foreground"]() != foreground:
            raise RuntimeError("the original NW.js scene took foreground focus")

        scaler = probe["e_executable"](args.scaler_exe)
        reader = probe["e_executable"](args.reader_exe)
        routing = probe["e_executable"](args.routing_probe) if args.routing_probe else None
        candidate = work / "candidate"
        candidate.mkdir()
        exe = Path(shutil.copy2(scaler, candidate / scaler.name))
        shutil.copytree(scaler.parent / "effects", candidate / "effects")
        with exe.open("rb") as file:
            evidence["scaler_sha256"] = hashlib.file_digest(file, "sha256").hexdigest()
        evidence["candidate"] = str(scaler)
        manifest = work / "mv.vns"
        host = subprocess.Popen(
            [str(exe), "--window", str(hwnd), "--wgc", "--lanczos", "--hidden", "--render-only", "1600x1080",
             "--share-texture", str(manifest)], cwd=candidate, creationflags=subprocess.CREATE_NO_WINDOW,
        )
        until(lambda: manifest.is_file() and manifest.stat().st_size > 0, "MV WGC texture", 14)
        scaler_log = candidate / "logs" / "vn-upscaler.log"
        capture = until(lambda: capture_rect(scaler_log, 0), "MV WGC capture rectangle")
        capture_width, capture_height = capture[2] - capture[0], capture[3] - capture[1]
        client = viewport["raw_child_client"]
        if not args.native_frame_and_resize and (not 0 <= client[2] - client[0] - capture_width <= 4
                or not 0 <= client[3] - client[1] - capture_height <= 4):
            raise RuntimeError("WGC content did not closely bound the verified MV client")
        expected_size = aspect_fit(capture_width, capture_height)
        evidence["capture_size"] = [capture_width, capture_height]
        evidence["capture_rect"] = capture
        evidence["using_streaming_input"] = bool(routing)
        layout = ready
        region = roi_for_layout(layout, client, capture)

        def scene_color(branch, changing_size=False):
            def get_color():
                try:
                    frame = shared["frame"](reader, manifest, host.pid, expected_size, region)
                except RuntimeError as error:
                    if not changing_size:
                        raise
                    evidence["resize"].update(last_reader_error=str(error))
                    return None
                evidence["last_texture"] = frame
                expected = shared["expected_color_hash"](frame["region"], fixture["PALETTE"][branch])
                return frame if frame["region_rgb_hash"] == expected else None
            return until(get_color, f"original MV branch color {branch}", 8)

        evidence["first_texture"] = initial_frame = scene_color(0)
        generation = initial_frame["generation"]
        evidence["choices"] = []
        seen = {initial_frame["frame_rgb_hash"]}
        for sequence in (1, 2, 3, 4):
            choice = until(lambda: next((item for item in records() if item["event"] == "choices-open"
                                         and item["sequence"] == sequence), None), f"MV choice window {sequence}")
            if probe["foreground"]() != foreground or probe["inspect_browser_client"](hwnd, engine.pid) != viewport:
                raise RuntimeError("the verified Chromium source or prior foreground changed before sending mouse input")
            x, y = choice["targets"][sequence - 1] if sequence < 4 else (60, 350)
            physical_x, physical_y = map(round, scene_position(layout, client, x, y))
            bounds_x, bounds_y = physical_x - client[0], physical_y - client[1]
            if not 0 <= bounds_x < client[2] - client[0] or not 0 <= bounds_y < client[3] - client[1]:
                raise RuntimeError("an original MV menu item is outside the verified client")
            payload = bounds_x | (bounds_y << 16)
            start = len(records())
            if not routing and not probe["post"](child, 0x0200, 0, payload):
                raise RuntimeError("could not send motion to the verified MV web-content window")
            # RPG Maker MV first selects a non-current item and confirms it with a second press.
            clicks = 1 if sequence in (1, 4) else 2
            right_click = sequence == 4
            for _ in range(clicks):
                if routing:
                    route_args = [hwnd, engine.pid, source["executable"], child, physical_x, physical_y, *capture,
                                  "right" if right_click else "left"]
                    routed = subprocess.run([str(routing), "--rpgmaker-mv-button", *map(str, route_args)],
                                            cwd=work, capture_output=True, text=True, timeout=5,
                                            creationflags=subprocess.CREATE_NO_WINDOW)
                    if routed.returncode:
                        raise RuntimeError(f"production mouse route failed ({routed.returncode}): {routed.stderr.strip()}")
                else:
                    for message, flags in ((0x0204, 2), (0x0205, 0)) if right_click else ((0x0201, 1), (0x0202, 0)):
                        if not probe["post"](child, message, flags, payload):
                            raise RuntimeError("could not send a button to the verified MV web-content window")
                        time.sleep(0.09)
                time.sleep(0.15)
            branch = until(lambda: page("branch", start), f"native MV interpreter branch {sequence}")
            clicks_received = [item for item in records()[start:] if item["event"] == "mousedown"
                               and item["trusted"] and item["button"] == (2 if right_click else 0)]
            if (branch["branch"] != sequence or len(clicks_received) != clicks
                    or any(abs(item["x"] - x) > 1 or abs(item["y"] - y) > 1 for item in clicks_received)):
                raise RuntimeError(f"unexpected MV native branch or mouse route: {branch}, {clicks_received}")
            frame = scene_color(sequence)
            if frame["generation"] != generation or frame["frame_rgb_hash"] in seen:
                raise RuntimeError("MV branch did not update the original texture generation")
            seen.add(frame["frame_rgb_hash"])
            evidence["choices"].append({"branch": branch, "points": clicks_received, "output": frame,
                                        "screen": [physical_x, physical_y]})

            if sequence == 1 and args.native_frame_and_resize:
                prior_capture = capture
                prior_layout = layout
                clip = len(scaler_log.read_text(encoding="utf-8", errors="replace"))
                trace_clip = len(records())
                evidence["resize"] = {"before": {"capture": prior_capture, "layout": prior_layout,
                                                 "viewport": viewport}}
                resize_window(probe, hwnd)
                layout = until(lambda: page("layout", trace_clip), "MV's post-resize canvas layout", 8)
                viewport = probe["inspect_browser_client"](hwnd, engine.pid)
                if viewport["hwnd"] != child or layout["canvas"] == prior_layout["canvas"]:
                    raise RuntimeError("resizing did not move the original MV canvas inside the same nested HWND")
                client = viewport["raw_child_client"]
                capture = until(lambda: capture_rect(scaler_log, clip), "updated MV WGC capture rectangle", 10)
                expected_size = aspect_fit(capture[2] - capture[0], capture[3] - capture[1])
                region = roi_for_layout(layout, client, capture)
                fresh = scene_color(1, changing_size=True)
                if fresh["generation"] == generation or capture == prior_capture:
                    raise RuntimeError("the native WGC host did not publish the resized source geometry")
                generation = fresh["generation"]
                evidence["resize"].pop("last_reader_error", None)
                last_choice = choice["targets"][2]
                evidence["resize"]["after"] = {
                    "capture": capture, "layout": layout, "viewport": viewport, "output": fresh,
                    "canvas_content_at_choice_3": scene_position(layout, client, *last_choice),
                    "uncropped_stretch_guess_at_choice_3": naive_stretch_position(client, *last_choice),
                }

        visible = [window for window in probe["list_windows"](host.pid) if window["visible"]]
        evidence["desktop"] = {"foreground_preserved": probe["foreground"]() == foreground,
                               "cursor_preserved": probe["cursor_position"]() == cursor,
                               "scaler_windows": visible}
        if not evidence["desktop"]["foreground_preserved"] or not evidence["desktop"]["cursor_preserved"] or visible:
            raise RuntimeError("the detached RPG Maker MV probe affected existing desktop state")
        probe["close_process"](engine)
        cleanup = shared["finish_source_close"](host, manifest, probe["close_process"])
        evidence.pop("last_texture")
        evidence.update(status="pass", source_close_cleared_texture=True, source_cleanup=cleanup)
    finally:
        if host is not None:
            probe["close_process"](host)
        if engine is not None:
            probe["close_process"](engine)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", choices=("webgl", "canvas"), default="webgl")
    parser.add_argument("--startup-only", action="store_true")
    parser.add_argument("--scaler-exe")
    parser.add_argument("--reader-exe")
    parser.add_argument("--routing-probe")
    parser.add_argument("--native-frame-and-resize", action="store_true")
    args = parser.parse_args()
    if not args.startup_only and not (args.scaler_exe and args.reader_exe):
        parser.error("the detached test requires both --scaler-exe and --reader-exe")
    if args.native_frame_and_resize and (args.startup_only or not args.routing_probe):
        parser.error("--native-frame-and-resize requires --routing-probe during a detached test")
    probe = runpy.run_path(str(HERE / "test-capture.py"))
    fixture = runpy.run_path(str(HERE / "run-rpgmaker-mv.py"))
    shared = runpy.run_path(str(HERE / "test-suika3-detached.py"))
    probe["set_dpi"](c.c_void_p(-4))
    results = ROOT / "work" / "fixtures"
    results.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix=f"rpgmaker-mv-{args.renderer}-", dir=results))
    evidence = {"status": "fail", "work": str(work), "mode": args.renderer}
    try:
        test(args, probe, fixture, shared, work, evidence)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        evidence["failure"] = str(error)
    summary = json.dumps(evidence, indent=2)
    (work / "result.json").write_text(summary + "\n", encoding="utf-8")
    print(summary)
    return int(evidence["status"] != "pass")


if __name__ == "__main__":
    raise SystemExit(main())
