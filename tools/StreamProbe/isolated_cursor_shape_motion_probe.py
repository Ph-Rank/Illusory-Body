"""Check the pointer path, game hits and selected cursor against an original Win32 game."""
import argparse
from ctypes import windll
import json
from pathlib import Path
from queue import Queue
import subprocess
import tempfile
from threading import Thread
import time

import psutil

from fixture_input import absolute_game_pointer, picture_point
from input_to_texture import KERNEL, next_reader_value, query, reader_lines
from isolated_cursor_motion_probe import trace
from isolated_player_probe import (close_window, focus_fixture, presentation, registered_location,
                                   start_foreground_fixture, start_player)
from isolated_projected_probe import cursor_signature
from run_fixture import PROJECT_ROOT, artifact, foreground_window, output_geometry, ready_event, set_thread_dpi, wait_for
from uu_aligned_probe import native_cursor, pixel_client, rows


def run(root, report, fixture, sampler, raw_contacts, window_capture, desktop_capture, observe_mouse_device):
    runtime = registered_location()
    report["runtime"] = str(runtime)
    log = root / "game.jsonl"
    original = native_cursor()
    last = None
    game = None
    watchers = []
    source = 0
    ui, home, worker, panel = start_player(runtime)
    try:
        game = psutil.Popen([str(fixture), "--solid-cursor-scene", "--cursor-frame-pulse", "--x", "750", "--y", "570",
                            "--width", "600", "--height", "380", "--log", str(log),
                            "--log-move", "--poll-cursor", "--capture-drag",
                            *(["--observe-mouse-device", "--input-timestamps"] if observe_mouse_device else []),
                            *(["--raw-contacts"] if raw_contacts else [])], cwd=root)
        ready = wait_for(lambda: ready_event(log, game.pid), "authored menu")
        if observe_mouse_device and not any(row.get("ready") for row in rows(log, game.pid)
                                           if row["event"] == "mouse-device-monitor"):
            raise RuntimeError("The fixture could not observe physical mouse motion")
        source = ready["hwnd"]
        focus_fixture(game, source)
        client = list(pixel_client(source))
        size = [client[2] - client[0], client[3] - client[1]]
        targets = [(size[0] * k // 5, size[1] // 5) for k in (1, 2, 4)]
        shapes = []
        for x, y in targets:
            last = (client[0] + x, client[1] + y)
            absolute_game_pointer(source, *last)
            time.sleep(.07)
            shapes.append(wait_for(lambda: cursor_signature(source, source, last), "original cursor", 1))
        if not shapes[0]["visible"] or shapes[1]["visible"] or shapes[2].get("hotspot") != [3, 9]:
            raise AssertionError("The original hand, hidden pointer or asymmetric cursor was unavailable")
        report.update(client=client, original_shapes=shapes)
        start_foreground_fixture(ui, home, panel, game, source)
        output = wait_for(lambda: presentation(worker, source, (1,)), "enlarged menu", 8)
        picture = output_geometry(output)
        if picture[2] - picture[0] <= size[0]:
            raise AssertionError("Expected actual enlargement")
        report["picture"] = picture
        captures = {"desktop": "--watch-player-cursor"} if desktop_capture else {}
        if window_capture:
            captures.update(window="--watch-window-cursor", window_with_os="--watch-window-os-cursor")
        for name, mode in captures.items():
            command = [str(sampler), mode, str(output), str(runtime / "VnUpscaler.exe"), str(game.pid), str(fixture)]
            with (root / f"{name}-capture-errors.txt").open("wb") as errors:
                watcher = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=errors, cwd=root, text=True,
                                           encoding="ascii", creationflags=subprocess.CREATE_NO_WINDOW)
            seen = Queue()
            reader = Thread(target=reader_lines, args=(watcher, root / f"{name}-frames.jsonl", seen), daemon=True)
            reader.start()
            watchers.append((watcher, reader))
            first = next_reader_value(seen, f"the authored {name} frame")
            if not first.get("ready"):
                raise RuntimeError(f"The {name} observer did not initialize")
        gestures = (("hover", 0), ("hover", 1), ("hover", 2), ("click", 0), ("click", 2),
                    ("stationary-click", 0), ("stationary-click", 2), ("stationary-click", 1),
                    ("stationary-right", 0), ("stationary-wheel", 2))
        if window_capture:
            gestures = (("stationary-click", 2), ("stationary-wheel", 2))
        for action, i in gestures:
            xy = targets[i]
            last = picture_point(xy, size, picture)
            if action.startswith("stationary-"):
                absolute_game_pointer(source, *last, surface=output)
                time.sleep(.35)
                wait_for(lambda: cursor_signature(source, output, last) == shapes[i], "stationary game cursor", 1)
            mark = len(rows(log, game.pid))
            start = query(KERNEL.QueryPerformanceCounter)
            record = trace(source, output, last, action)
            end = query(KERNEL.QueryPerformanceCounter)
            if any(watcher.poll() is not None for watcher, _ in watchers):
                raise RuntimeError("The composed-frame observer lost the game during input")
            record.update(begin_qpc=start, end_qpc=end, target_index=i)
            signature = cursor_signature(source, output, last)
            observed = rows(log, game.pid)[mark:]
            events = [e for e in observed if e["event"] in
                      ("mouse-move", "left-down", "left-up", "right-down", "right-up", "wheel")]
            expected = {"hover": ("mouse-move",), "stationary-right": ("right-down", "right-up"),
                        "stationary-wheel": ("wheel",)}.get(action, ("left-down", "left-up"))
            hits = {kind: sum(e["event"] == kind and (e["x"], e["y"]) == xy and
                              (e.get("polled_x"), e.get("polled_y")) == xy for e in events) for kind in expected}
            buttons = [e["event"] for e in events if e["event"] != "mouse-move"]
            record.update(expected_shape=shapes[i], actual_shape=signature, expected_game=xy,
                          hits=hits, button_sequence=buttons)
            report["traces"].append(record)
            failures = []
            if observe_mouse_device:
                # The Windows input broker also creates a device handle for its
                # mouse packets. The visible trajectory and game events decide
                # whether this stationary sample departed from its pixel.
                record["raw_motion"] = [row for row in observed if row["event"] == "mouse-device-motion"]
            if record["visible_excursion_px"] > 0:
                failures.append("visible cursor left the requested pixel")
            if signature != shapes[i]:
                failures.append("final cursor differs from the game")
            if shapes[i]["visible"] and record["missing_display_pointer_ms"] > 2:
                failures.append("both the desktop pointer and the display pointer disappeared")
            if not shapes[i]["visible"] and record["samples"][-1]["image"]:
                failures.append("the renderer continued drawing a pointer in the hidden zone")
            if not all(hits.values()) or buttons != ([] if action == "hover" else list(expected)):
                failures.append("native game input did not match the displayed location")
            report["issues"].extend(f"{action} at {xy}: {issue}" for issue in failures)
        if list(pixel_client(source)) != client or output_geometry(output) != picture:
            report["issues"].append("Window geometry changed")
    finally:
        try:
            if last and source and foreground_window() == source and native_cursor() == list(last):
                windll.user32.SetCursorPos(*original)
            if game and source:
                close_window(game, source)
        finally:
            for watcher, reader in watchers:
                if watcher.poll() is None:
                    watcher.terminate()
                    watcher.wait(timeout=4)
                reader.join(timeout=2)
            close_window(ui, home)
    desktop_frames = root / "desktop-frames.jsonl"
    frames = [json.loads(line) for line in desktop_frames.read_text(encoding="ascii").splitlines() if line] if desktop_capture else []
    window_frames = {}
    if window_capture:
        for name in ("window", "window_with_os"):
            window_frames[name] = [json.loads(line) for line in (root / f"{name}-frames.jsonl").read_text(encoding="ascii").splitlines() if line]
            if not any(row.get("ready") and row.get("os_cursor") == (name == "window_with_os") for row in window_frames[name]):
                raise RuntimeError(f"The {name} observer did not establish its Windows cursor capture mode")
        frequency = query(KERNEL.QueryPerformanceFrequency)
    for record in report["traces"]:
        i = record["target_index"]
        counts = [f["ink"] for f in frames if f.get("ink") and record["begin_qpc"] <= f.get("presented", 0) <= record["end_qpc"]]
        record["native_ink"] = [row[2 * i] for row in counts]
        record["display_ink"] = [row[2 * i + 1] for row in counts]
        if window_capture:
            begin = record["begin_qpc"] * 10_000_000 // frequency
            end = record["end_qpc"] * 10_000_000 // frequency
            for name, samples in window_frames.items():
                matching = [f for f in samples if f.get("ink") and begin <= f["presented_100ns"] <= end]
                visible = [f["ink"][i] for f in matching]
                native = [f["original_ink"][i] for f in matching]
                record[f"{name}_ink"], record[f"{name}_original_ink"] = visible, native
                if not matching:
                    report["issues"].append(f'{record["action"]}: {name} has no frames during the gesture')
                elif max(native) >= 8:
                    report["issues"].append(f'{record["action"]}: {name} captured a pointer at the original position')
                needs_cursor = (max(record["display_ink"], default=0) >= 8 if desktop_capture
                                else record["expected_shape"]["visible"])
                if needs_cursor and max(visible, default=0) < 8:
                    report["issues"].append(f'{record["action"]}: {name} missed the displayed pointer')
        nx, ny = (client[axis] + record["expected_game"][axis] for axis in (0, 1))
        record["hardware_visible_at_game"] = [f for f in frames if f.get("hardware_visible") and
            f.get("hardware_has_ink") is not False and record["begin_qpc"] <= f.get("mouse_updated", 0) <= record["end_qpc"] and
            abs(f["hardware_xy"][0] + f["hardware_hotspot"][0] - nx) <= 3 and
            abs(f["hardware_xy"][1] + f["hardware_hotspot"][1] - ny) <= 3]
        location = f'{record["action"]} at {record["expected_game"]}'
        if desktop_capture and not counts:
            report["issues"].append(f"{location}: no desktop frames covered the gesture")
        elif any(pixels >= 8 for pixels in record["native_ink"]):
            report["issues"].append(f"{location}: the composed desktop showed a cursor at the original game position")
        if record["hardware_visible_at_game"]:
            report["issues"].append(f"{location}: desktop duplication reported a visible hardware cursor at the original game position")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--fixture", type=Path, default=PROJECT_ROOT / "work/fixtures/bin/VnEngineFixture.exe")
    parser.add_argument("--sampler", type=Path, default=PROJECT_ROOT / "artifacts/stream-probe/OutputCapture.exe")
    parser.add_argument("--raw-contacts", action="store_true", help="Have the game consume native WM_POINTER messages")
    parser.add_argument("--observe-mouse-device", action="store_true", help="Record physical mouse motion in the authored fixture")
    scope = parser.add_mutually_exclusive_group()
    scope.add_argument("--capture-window", action="store_true", help="Compare desktop capture and both WGC cursor settings")
    scope.add_argument("--window-only", action="store_true", help="Capture the owned window with each WGC cursor setting")
    args = parser.parse_args()
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="cursor-shapes-", dir=PROJECT_ROOT / "work/fixtures"))
    root.mkdir(parents=True, exist_ok=True)
    set_thread_dpi(-4)
    window_capture = args.capture_window or args.window_only
    desktop_capture = not args.window_only
    report = {"traces": [], "issues": [], "raw_contacts": args.raw_contacts,
              "capture_window": window_capture, "capture_desktop": desktop_capture}
    try:
        run(root, report, artifact(args.fixture, "VnEngineFixture.exe"), artifact(args.sampler, "OutputCapture.exe"), args.raw_contacts,
            window_capture, desktop_capture, args.observe_mouse_device)
    except Exception as error:
        report["issues"].append(f"{type(error).__name__}: {error}")
    path = root / "motion.json"
    path.write_text(json.dumps(report, indent=2), encoding="utf-8")
    print(path)
    for row in report["traces"]:
        print(row["action"], row["expected_game"], row["visible_excursion_px"], row["visible_off_target_ms"])
    if report["issues"]:
        raise SystemExit("\n".join(report["issues"]))
