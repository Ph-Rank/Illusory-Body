"""Observe actual compositor timestamps for known frames in a game and its registered enlarged window."""
import argparse
import json
import math
from pathlib import Path
from queue import Queue
import statistics
import subprocess
import tempfile
from threading import Thread
import time
import uuid

import psutil

from fixture_input import press_game_key
from input_to_texture import KERNEL, MARKER_MESSAGE, next_reader_value, query, reader_lines
from isolated_player_probe import close_window, presentation, registered_location, start_foreground_fixture, start_player
from run_fixture import PROJECT_ROOT, foreground_window, output_geometry, post_message, ready_event, set_thread_dpi, wait_for, window_pid
from uu_aligned_probe import pixel_client, rows


def summary(values):
    if not values:
        return None
    ordered = sorted(values)
    return dict(n=len(values), median_ms=round(statistics.median(ordered), 3),
                p90_ms=round(ordered[math.ceil(0.9 * len(values)) - 1], 3))


def exercise(root, width, height, report):
    fixture = PROJECT_ROOT / "work/fixtures/bin/VnEngineFixture.exe"
    runtime = registered_location()
    ui, home, worker, panel = start_player(runtime)
    game = watcher = None
    source = 0
    try:
        trace = root / "game.jsonl"
        title = "VN Frame Times " + uuid.uuid4().hex[:8]
        game = psutil.Popen([str(fixture), "--profile-caption", title, "--timing-marker", "--width", str(width),
                             "--height", str(height), "--log", str(trace)], cwd=root)
        source = wait_for(lambda: ready_event(trace, game.pid), "timed game window", 6)["hwnd"]
        start_foreground_fixture(ui, home, panel, game, source)
        output = wait_for(lambda: presentation(worker, source, (1,)), "windowed timed picture", 8)
        report.update(revision=runtime.name, source=list(pixel_client(source)), picture=output_geometry(output))

        def guard():
            if foreground_window() != source or window_pid(source) != game.pid or presentation(worker, source, (1,)) != output:
                raise RuntimeError("The fixture or the registered picture left the test")

        log = root / "capture.jsonl"
        command = [str(PROJECT_ROOT / "artifacts/stream-probe/OutputCapture.exe"), "--watch-player-markers",
                   str(output), str(runtime / "VnUpscaler.exe"), str(game.pid), str(fixture)]
        with (root / "capture-errors.txt").open("wb") as errors:
            watcher = subprocess.Popen(command, cwd=root, stdout=subprocess.PIPE, stderr=errors,
                                       text=True, encoding="ascii", creationflags=subprocess.CREATE_NO_WINDOW)
            seen = Queue()
            reader = Thread(target=reader_lines, args=(watcher, log, seen), daemon=True)
            reader.start()
            if not next_reader_value(seen, "WGC initialization").get("ready"):
                raise RuntimeError("The observer did not start")
            first = set()
            while len(first) != 2:
                event = next_reader_value(seen, "initial timing patch on both surfaces")
                if event.get("marker") != 0:
                    raise RuntimeError("The initial source timing marker was not visible on both surfaces")
                first.add(event["side"])
            groups = {}
            sequence = 0
            for label, count, period in (("page", 8, 0.08), ("animation", 54, 1 / 60)):
                if label == "animation":
                    press_game_key(source, 0x71)
                phase = []
                zero = time.monotonic()
                for i in range(count):
                    time.sleep(max(0, zero + i * period - time.monotonic()))
                    guard()
                    sequence += 1
                    marker = (sequence * 137) % 509
                    if not post_message(source, MARKER_MESSAGE, marker, 0):
                        raise RuntimeError("Cannot update the owned game's marker")
                    phase.append(marker)
                groups[label] = phase
                time.sleep(0.13)
            guard()
            if not post_message(source, MARKER_MESSAGE, 511, 0):
                raise RuntimeError("Cannot finish the marker run")
            if watcher.wait(timeout=6) != 0:
                raise RuntimeError("Both surfaces did not present the terminal marker")
            reader.join(timeout=1)
        frequency = query(KERNEL.QueryPerformanceFrequency)
        drawn = {r["marker"]: r["qpc"] * 1000 / frequency for r in rows(trace, game.pid) if r["event"] == "timing-drawn"}
        observed = [json.loads(line) for line in log.read_text(encoding="ascii").splitlines() if line]
        sides = {side: {r["marker"]: r["compositor_100ns"] / 10000 for r in observed if r.get("side") == side}
                 for side in ("game", "picture")}
        allowed = [0, *groups["page"], *groups["animation"], 511]
        order = {marker:i for i, marker in enumerate(allowed)}
        for side, frames in sides.items():
            timeline = [r["marker"] for r in observed if r.get("side") == side]
            if not set(timeline) <= order.keys() or timeline != sorted(set(timeline), key=order.get) or timeline[-1] != 511:
                raise AssertionError(f"Unexpected marker or time order on {side}")
            if any(b < a for a,b in zip(frames.values(), list(frames.values())[1:])):
                raise AssertionError("Compositor timestamps moved backwards")
        report["phases"] = {}
        for name, ids in groups.items():
            common = [m for m in ids if m in sides["game"] and m in sides["picture"]]
            displayed = [m for m in ids if m in sides["picture"] and m in drawn]
            if len(displayed) < 2 or len(common) < 2:
                raise AssertionError("Too few paired frames to characterize presentation")
            report["phases"][name] = dict(requested=len(ids), drawn=sum(m in drawn for m in ids),
                composed_source=sum(m in sides["game"] for m in ids), composed_picture=len(displayed),
                game_to_picture=summary([sides["picture"][m] - sides["game"][m] for m in common]),
                draw_to_picture=summary([sides["picture"][m] - drawn[m] for m in displayed]),
                picture_intervals=summary([sides["picture"][b] - sides["picture"][a] for a,b in zip(displayed,displayed[1:])]))
    finally:
        if watcher and watcher.poll() is None:
            watcher.terminate()
            watcher.wait(timeout=4)
        try:
            if game and game.is_running():
                if source:
                    close_window(game, source)
                else:
                    game.terminate()
                    game.wait(4)
        finally:
            if ui.is_running():
                close_window(ui, home)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--size", choices=("640x480", "1280x720", "1920x1080"), default="1280x720")
    args = parser.parse_args()
    set_thread_dpi(-4)
    root = Path(tempfile.mkdtemp(prefix="registered-frame-times-", dir=PROJECT_ROOT / "work/fixtures"))
    data = {"status":"failed"}
    print(root, flush=True)
    try:
        exercise(root, *map(int, args.size.split("x")), data)
        data["status"] = "pass"
    except Exception as error:
        data["error"] = f"{type(error).__name__}: {error}"
        print(data["error"], flush=True)
    (root / "result.json").write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    raise SystemExit(int(data["status"] != "pass"))
