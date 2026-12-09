"""Check the registered start button, natural window handoff, cancel and foreground switching."""
import argparse
import ctypes as C
from ctypes import wintypes as W
import json
from pathlib import Path
import subprocess
import tempfile
import time
import uuid

import psutil

from fixture_input import key_state, mouse_transition, point_window, window_ancestor
from isolated_player_probe import (close_window, focus_fixture, invoke_player_button, message, presentation,
                                   registered_location, start_player)
from run_fixture import (PROJECT_ROOT, SCALER_CLASS, TITLE, artifact, bind, find_window, foreground_window,
                         get_property, is_visible, physical_cursor, ready_event, set_thread_dpi, wait_for, window_pid)
from uu_aligned_probe import bounds, pixel_client


is_minimized = bind("IsIconic", W.BOOL, W.HWND)
move_cursor = bind("SetPhysicalCursorPos", W.BOOL, C.c_int, C.c_int)


def click_home_start(ui, home, game):
    raw = subprocess.check_output(["powershell.exe", "-NoProfile", "-File", str(Path(__file__).with_name("Invoke-PlayerStart.ps1")),
                                   "-PlayerProcess", str(ui.pid), "-HomeWindow", str(home), "-Action", "point"],
                                  timeout=7, creationflags=subprocess.CREATE_NO_WINDOW)
    at = json.loads(raw)
    point = W.POINT(at["x"], at["y"])
    def ready():
        hit = point_window(point)
        return (hit and window_pid(hit) == ui.pid and window_ancestor(hit, 2) == home and
                foreground_window() in (game, home) and not any(key_state(k) < 0 for k in (1, 2, 4, 16, 17, 18)))
    def cursor():
        value = W.POINT()
        if not physical_cursor(C.byref(value)):
            raise C.WinError(C.get_last_error())
        return value.x, value.y
    previous = cursor()
    if not ready() or not move_cursor(point.x, point.y):
        raise RuntimeError("The physical Start button is not reachable in the registered player")
    try:
        if cursor() != (point.x, point.y) or not ready():
            raise RuntimeError("The Start button moved or is covered")
        mouse_transition(2)
        mouse_transition(4)
    finally:
        if cursor() == (point.x, point.y):
            move_cursor(*previous)
    return [point.x, point.y]


def run(root, executable, result):
    runtime = registered_location()
    games = []
    ui = home = None
    try:
        ui, home, engine, panel = start_player(runtime)
        for label, x in (("A", 120), ("B", 1460)):
            events = root / f"{label}.jsonl"
            title = "VN Foreground " + label + " " + uuid.uuid4().hex[:8]
            game = psutil.Popen([str(executable), "--profile-caption", title, "--x", str(x), "--y", "175",
                                 "--width", "480", "--height", "360", "--duration", "55", "--log", str(events)],
                                cwd=root)
            games.append((game, 0))
            hwnd = wait_for(lambda: ready_event(events, game.pid), "disposable window " + label, 8)["hwnd"]
            games[-1] = game, hwnd
        (first, a), (second, b) = games
        result["before"] = [list(bounds(a)), list(bounds(b))]

        stage = "initial-start"

        def guard():
            active = foreground_window()
            # XAML can activate an owned UI window when UI Automation invokes
            # Cancel. This phase verifies that cancellation never starts capture.
            if stage == "after cancellation" and active and window_pid(active) == ui.pid:
                return
            if active not in (a, b, home):
                message(panel, 0x111, 102)
                kind = ("no foreground" if not active else "registered UI" if window_pid(active) == ui.pid
                        else "registered engine" if window_pid(active) == engine.pid else "outside fixture")
                raise RuntimeError(f"Unexpected focus during {stage}: {kind}")

        def current():
            hwnd = find_window(SCALER_CLASS, TITLE)
            return hwnd if hwnd and window_pid(hwnd) == engine.pid else 0

        # Only arrange the two windows before the user-facing action. Once Start
        # is invoked the player and the OS must reveal the game without our help.
        focus_fixture(first, a)
        result["physical_start_button"] = click_home_start(ui, home, a)
        def handed_off():
            guard()
            return is_minimized(home) and foreground_window() == a
        wait_for(handed_off, "Start revealing the underlying game", 1.5)
        def first_picture():
            guard()
            return presentation(engine, a, (1,))
        initial = wait_for(first_picture, "underlying game presented after the countdown", 8)
        result["start_revealed_game"] = get_property(initial, "VN.PresentationReady") == a
        message(panel, 0x111, 102)
        wait_for(lambda: not is_minimized(home) and not current(), "home returning after stop", 5)
        result["game_retained_focus_after_stop"] = foreground_window() == a
        if not result["game_retained_focus_after_stop"]:
            raise AssertionError("Restoring the home window took focus away from the game")

        stage = "arming cancellation"
        focus_fixture(first, a)
        invoke_player_button(ui, home)
        guard()
        if foreground_window() != a:
            focus_fixture(first, a)
        time.sleep(0.3)
        guard()
        stage = "after cancellation"
        invoke_player_button(ui, home, "cancel")
        cancelled_at = time.monotonic()
        while time.monotonic() - cancelled_at < 3.1:
            guard()
            if current():
                raise AssertionError("A cancelled countdown created a renderer window")
            time.sleep(0.025)
        result["cancelled_before_capture"] = True

        stage = "arming switch"
        focus_fixture(first, a)
        invoke_player_button(ui, home)
        guard()
        if foreground_window() != a:
            focus_fixture(first, a)
        started = time.monotonic()
        switched = False
        while time.monotonic() - started < 6:
            guard()
            if not switched and time.monotonic() - started >= 1.6:
                stage = "switching games"
                focus_fixture(second, b)
                switched = True
                result["switched_at_seconds"] = round(time.monotonic() - started, 3)
            canvas = current()
            if canvas:
                target = get_property(canvas, "VN.PresentationReady")
                if target and target != b:
                    raise AssertionError("The renderer presented the game that lost the foreground")
                if target == b and is_visible(canvas):
                    break
            time.sleep(0.012)
        else:
            raise RuntimeError("The game foreground at the deadline was not presented")
        if not switched or foreground_window() != b:
            raise AssertionError("The second game did not retain focus")
        result.update(first=a, second=b, presented=get_property(canvas, "VN.PresentationReady"),
                      client=list(pixel_client(b)))

        focus_fixture(first, a)
        wait_for(lambda: not is_visible(canvas), "cover removed on focus loss", 2)
        result["other_game_takes_focus"] = foreground_window() == a
        focus_fixture(second, b)
        restored = wait_for(lambda: presentation(engine, b, (1,)), "picture returning with the game", 3)
        result["returned_to_same_session"] = restored == canvas
        if not result["other_game_takes_focus"] or not result["returned_to_same_session"]:
            raise AssertionError("Focus changes broke the running session")
        result["after"] = [list(bounds(a)), list(bounds(b))]
        if result["before"] != result["after"]:
            raise AssertionError("A foreground transition changed an original game frame")
    finally:
        if ui and home and ui.is_running():
            close_window(ui, home)
        for process, hwnd in reversed(games):
            if hwnd and process.is_running():
                close_window(process, hwnd)
            elif process.is_running():
                process.terminate()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fixture", type=Path, default=PROJECT_ROOT / "work/fixtures/bin/VnEngineFixture.exe")
    args = parser.parse_args()
    set_thread_dpi(-4)
    root = Path(tempfile.mkdtemp(prefix="foreground-switch-", dir=PROJECT_ROOT / "work/fixtures"))
    result = {"status": "failed"}
    print(root, flush=True)
    try:
        run(root, artifact(args.fixture, "VnEngineFixture.exe"), result)
        result["status"] = "pass"
    except Exception as error:
        result["error"] = f"{type(error).__name__}: {error}"
        print(result["error"], flush=True)
    (root / "result.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    raise SystemExit(int(result["status"] != "pass"))
