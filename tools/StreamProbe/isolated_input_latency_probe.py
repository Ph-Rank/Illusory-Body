"""Measure authored game input delivery relative to the physical press and release."""

import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
from itertools import groupby
import json
from pathlib import Path
import statistics
import tempfile
import time

import psutil

from fixture_input import absolute_game_pointer, key_state, mouse_transition, picture_point, point_on_picture
from isolated_player_probe import close_window, focus_fixture, presentation, registered_location, start_foreground_fixture, start_player
from run_fixture import PROJECT_ROOT, foreground_window, get_property, output_geometry, ready_event, set_thread_dpi, wait_for
from uu_aligned_probe import native_cursor, pixel_client, rows


def qpc_reader(name):
    read = getattr(C.windll.kernel32, name)
    read.argtypes = [C.POINTER(C.c_int64)]
    read.restype = W.BOOL

    def value():
        ticks = C.c_int64()
        if not read(C.byref(ticks)):
            raise RuntimeError(f"Windows did not return {name}")
        return ticks.value

    return value


now = qpc_reader("QueryPerformanceCounter")


def median_timings(samples):
    values = {}
    for action, group in groupby(sorted(samples, key=lambda sample: sample["action"]),
                                 key=lambda sample: sample["action"]):
        group = list(group)
        values[action] = {
            field: round(statistics.median(sample[field] for sample in group), 3)
            for field in ("from_press_ms", "down_relative_to_release_ms", "up_relative_to_release_ms")
            if field in group[0]
        }
    return values


def exercise(fixture, work, report):
    runtime = registered_location()
    report["player_sha256"] = hashlib.sha256((runtime / "VnUpscaler.exe").read_bytes()).hexdigest()
    report["fixture_sha256"] = hashlib.sha256(fixture.read_bytes()).hexdigest()
    frequency = qpc_reader("QueryPerformanceFrequency")()
    ui, home, worker, panel = start_player(runtime)
    game = None
    source = 0
    touched = set()
    old_pointer = tuple(native_cursor())

    def elapsed(event, sent):
        return round(1000 * (event["qpc_event"] - sent) / frequency, 3)

    try:
        trace = work / "events.jsonl"
        game = psutil.Popen([str(fixture), "--x", "750", "--y", "570", "--width", "600", "--height", "380",
                             "--nvl", "--poll-cursor", "--capture-drag", "--input-timestamps", "--log", str(trace),
                             "--profile-caption", "VN input timing fixture"], cwd=work)
        source = wait_for(lambda: ready_event(trace, game.pid), "owned timing fixture")["hwnd"]
        focus_fixture(game, source)
        bounds = pixel_client(source)
        size = (bounds[2] - bounds[0], bounds[3] - bounds[1])
        for view in ("original", "enlarged"):
            output = None
            picture = bounds
            if view == "enlarged":
                start_foreground_fixture(ui, home, panel, game, source)
                output = wait_for(lambda: presentation(worker, source, (1,)), "verified windowed picture")
                if not get_property(output, "VN.ProjectedInput"):
                    raise RuntimeError("The picture did not enable projected interaction")
                picture = output_geometry(output)

            samples = report["views"].setdefault(view, [])
            actions = [(mode, point) for _ in range(4) for mode, point in
                       (("settled-click", (152, 115)), ("move-and-click", (420, 172)), ("wheel", (281, 254)))]
            for mode, logical in actions:
                if foreground_window() != source or key_state(1) < 0:
                    raise RuntimeError("Another action took ownership of the desktop")
                screen = picture_point(logical, size, picture)
                mapped = (bounds[0] + logical[0], bounds[1] + logical[1])
                touched.update((screen, mapped))
                if mode == "settled-click":
                    if output:
                        point_on_picture(source, output, screen)
                    else:
                        absolute_game_pointer(source, *screen)
                base = len(rows(trace, game.pid))
                press_at = now()
                if mode == "wheel":
                    absolute_game_pointer(source, *screen, surface=output, flags=0x0800, data=120)
                    names = ("wheel",)
                    release_at = press_at
                else:
                    absolute_game_pointer(source, *screen, surface=output, flags=2)
                    try:
                        time.sleep(.045)
                    finally:
                        release_at = now()
                        if foreground_window() == source:
                            mouse_transition(4)
                    names = ("left-down", "left-up")

                def completed():
                    received = [row for row in rows(trace, game.pid)[base:] if row["event"] in names]
                    return received if len(received) >= len(names) else None

                received = wait_for(completed, f"{view} {mode} delivery", 1.4)
                point = [received[0]["x"], received[0]["y"]]
                record = {"action": mode, "expected": logical, "received": point,
                          "from_press_ms": elapsed(received[0], press_at)}
                if len(names) == 2:
                    record.update(down_relative_to_release_ms=elapsed(received[0], release_at),
                                  up_relative_to_release_ms=elapsed(received[1], release_at))
                samples.append(record)
                expected = list(logical) * 2
                positions_match = all([row["x"], row["y"], row["polled_x"], row["polled_y"]] == expected
                                      for row in received)
                if tuple(row["event"] for row in received) != names or not positions_match:
                    raise AssertionError("The measured input reached a different location or phase")
                if output:
                    wait_for(lambda: tuple(native_cursor()) == screen, "visible point restored", .65)
                time.sleep(.075)

        report["medians_ms"] = {view: median_timings(samples) for view, samples in report["views"].items()}
    finally:
        if source and foreground_window() == source and tuple(native_cursor()) in touched:
            if key_state(1) < 0:
                mouse_transition(4)
            C.windll.user32.SetCursorPos(*old_pointer)
        if game and game.is_running():
            if source:
                close_window(game, source)
            else:
                game.terminate()
        if ui.is_running():
            close_window(ui, home)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fixture", type=Path, required=True)
    fixture = parser.parse_args().fixture.resolve(strict=True)
    if not fixture.is_relative_to(PROJECT_ROOT / "work") or fixture.name != "VnEngineFixture.exe":
        parser.error("Expected the authored timing fixture under project work")
    set_thread_dpi(-4)
    folder = Path(tempfile.mkdtemp(prefix="registered-input-timing-", dir=PROJECT_ROOT / "work/fixtures"))
    evidence = {"status": "failed", "views": {}}
    try:
        exercise(fixture, folder, evidence)
        evidence["status"] = "pass"
    except Exception as exc:
        evidence["error"] = f"{type(exc).__name__}: {exc}"
    (folder / "result.json").write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")
    print(folder, evidence.get("error", evidence["status"]), flush=True)
    raise SystemExit(evidence["status"] != "pass")
