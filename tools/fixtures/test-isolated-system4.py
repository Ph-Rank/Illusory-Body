"""Exercise the registered player's reading and pointer views against an original System 4 map."""
import argparse
from ctypes import wintypes as W
import json
from pathlib import Path
import re
import runpy
import subprocess
import sys
import tempfile
import time

from PIL import Image
import psutil

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/StreamProbe"))
from fixture_input import (absolute_game_pointer, input_surface_at, mouse_transition, picture_point,
                           point_on_picture, press_game_key, projected_mouse_sequence)
from isolated_player_probe import (click_reading_picture, close_window, presentation, registered_location,
                                   inspect_projected_view, start_foreground_fixture, start_player)
from run_fixture import bind, foreground_window, output_geometry, set_thread_dpi, wait_for
from uu_aligned_probe import bounds, pixel_client

scene = runpy.run_path(str(Path(__file__).with_name("test-capture.py")))
CHART_TITLE = "VN Engine Fixture [xsystem4] - XSystem4"
RECORD = re.compile(r"VN_CHART ([a-z]+)(?: (-?\d+) (-?\d+) (-?\d+))?")
get_property = bind("GetPropW", W.HANDLE, W.HWND, W.LPCWSTR)


def operate_map(source, points, down, up, output=None):
    """Use actual device transitions separated by game ticks for polling engines."""
    if any(scene["get_key_state"](vk) < 0 for vk in (1, 2, 4)):
        raise RuntimeError("A physical mouse button is already held")
    before = scene["cursor_position"]()
    last = None

    def move(position):
        nonlocal last
        if output:
            absolute_game_pointer(source, *position, surface=output)
            last = position
            time.sleep(0.075)
            if not input_surface_at(source, output, *position):
                raise RuntimeError("The verified map picture changed during the drag")
            return
        point = W.POINT(*position)
        if foreground_window() != source or scene["get_root_window"](scene["from_point"](point), 2) != source:
            raise RuntimeError("Test pointer would leave the original map")
        if not scene["set_cursor"](*position):
            raise RuntimeError("Cannot reach the requested map square")
        last = position
        time.sleep(0.075)
        if foreground_window() != source or scene["cursor_position"]() != position:
            raise RuntimeError("Desktop focus or the test pointer changed during the gesture")

    try:
        if output:
            point_on_picture(source, output, points[0])
        else:
            move(points[0])
        mouse_transition(down)
        try:
            time.sleep(0.075)
            for point in points[1:]:
                move(point)
        finally:
            mouse_transition(up)
        time.sleep(0.075)
    finally:
        if not output and last and scene["cursor_position"]() == last:
            scene["set_cursor"](*before)


def read_chart(path):
    with path.open("r", encoding="utf-8", errors="replace") as log:
        return [(kind, *(int(v) for v in coords if v)) for kind, *coords in RECORD.findall(log.read())]


def verify(root, report, projected=False):
    runtime = registered_location()
    game = ui = None
    source = home = 0
    events = None
    try:
        ui, home, worker, panel = start_player(runtime)
        info = json.loads(subprocess.check_output(
            [sys.executable, "-B", str(Path(__file__).with_name("run-xsystem4.py")), "--duration", "65"],
            cwd=ROOT, timeout=12))
        game = psutil.Process(info["pid"])
        executable = Path(info["executable"]).resolve(strict=True)
        if Path(game.exe()) != executable or not executable.is_relative_to(ROOT / "work/xsystem4-sdk"):
            raise RuntimeError("Unexpected System 4 process")
        report.update(scene=info["work"], runtime=str(runtime), game_pid=game.pid, engine_image=str(executable))
        events = Path(info["events"])
        source = scene["await_window"](game.pid, lambda w: w["class"] == "SDL_app" and w["visible"]
                                     and w["title"] == CHART_TITLE, 8)["hwnd"]
        wait_for(lambda: ("ready",) in read_chart(events), "initial System 4 map", 4)
        initial, outer = list(pixel_client(source)), list(bounds(source))
        report.update(initial_client=initial, initial_frame=outer, has_sdl_window_data=bool(get_property(source,"SDL_WindowData")))
        start_foreground_fixture(ui, home, panel, game, source)

        def sample(output, stage):
            folder = root / stage
            folder.mkdir()
            probe = ROOT / "artifacts/stream-probe/OutputCapture.exe"
            result = json.loads(subprocess.check_output([str(probe), str(output), str(runtime / "VnUpscaler.exe"),
                                str(executable), str(game.pid), "--save-fixture"], cwd=folder, timeout=8,
                                                       creationflags=subprocess.CREATE_NO_WINDOW))
            with Image.open(folder / "scene.bmp") as image:
                image.save(folder / "output.png")
            return result

        output = wait_for(lambda: presentation(worker, source, (1,)), "windowed map", 8)
        report["map"] = sample(output, "map")
        press_game_key(source, 32)
        wait_for(lambda: any(row[0] == "report" for row in read_chart(events)), "full-screen text layer", 2)
        time.sleep(0.12)
        report["logbook"] = sample(output, "logbook")
        if report["map"]["sample_hash"] == report["logbook"]["sample_hash"]:
            raise AssertionError("No visible difference between map and text layers")
        press_game_key(source, 32)
        wait_for(lambda: any(row[0] == "map" for row in read_chart(events)), "return to chart", 2)
        if projected:
            report["pointer"] = inspect_projected_view(output, source)
        else:
            click_reading_picture(worker, source, output, scene, report)
        if report["pointer"]["input"] != initial:
            raise AssertionError("Original map and physical input area differ")
        x, y, x1, y1 = initial
        size = x1 - x, y1 - y
        dest = output_geometry(output) if projected else initial
        surface = output if projected else None

        def position(cx, cy):
            native = round(cx * (size[0] - 1) / 799), round(cy * (size[1] - 1) / 599)
            return picture_point(native, size, dest)

        operate_map(source, [position(cx, cy) for cx, cy in ((135, 172), (309, 292), (485, 350), (657, 412))], 2, 4, surface)
        dropped = wait_for(lambda: next((r for r in read_chart(events) if r[0] == "drop"), None), "boat drop", 2)
        if abs(dropped[1] - 657) > 1 or abs(dropped[2] - 412) > 1 or dropped[3] != 11:
            raise AssertionError(f"Boat landed on the wrong square: {dropped}")
        token = wait_for(lambda: next((r for r in read_chart(events) if r[0] == "token"), None), "settled boat", 2)
        if token[3] != 11 or abs(token[1] - dropped[1]) > 1 or abs(token[2] - dropped[2]) > 1:
            raise AssertionError(f"The boat stayed at {token[1:3]} after release at {dropped[1:3]}")
        operate_map(source, [position(309, 292)], 2, 4, surface)
        choice = wait_for(lambda: next((r for r in read_chart(events) if r[0] == "choose"), None), "independent selection", 2)
        if choice[3] != 5:
            raise AssertionError(f"Clicked the wrong square: {choice}")
        previous = len(read_chart(events))
        operate_map(source, [position(482, 172)], 8, 16, surface)
        wait_for(lambda: any(r[0] == "report" for r in read_chart(events)[previous:]), "right-click logbook", 2)
        wait_for(lambda: any(r[0] == "rightrelease" for r in read_chart(events)[previous:]), "native right-button release", 2)
        previous = len(read_chart(events))
        if surface:
            projected_mouse_sequence(source, surface, position(482, 172), ((0x800, 120),))
        else:
            scene["physical_mouse_sequence"](W.POINT(*position(482, 172)), source, None, ((0x800, 120),))
        wait_for(lambda: any(r[0] == "map" for r in read_chart(events)[previous:]), "wheel back to the map", 2)
        report["game_events"] = read_chart(events)
        report["final_client"], report["final_frame"] = list(pixel_client(source)), list(bounds(source))
        if report["final_client"] != initial or report["final_frame"] != outer:
            raise AssertionError("The player's operation changed the original game geometry")
        press_game_key(source, 27)
        game.wait(timeout=4)
        wait_for(lambda: not presentation(worker, source, (3, 4)), "game exit dismisses output", 4)
        close_window(ui, home)
        wait_for(lambda: not worker.is_running(), "registered renderer exit", 4)
        report["status"] = "pass"
    finally:
        if events and events.is_file():
            report["game_events"] = read_chart(events)
        if game and game.is_running():
            if source:
                try:
                    close_window(game, source)
                except psutil.TimeoutExpired:
                    game.terminate()
            else:
                game.terminate()
        if ui and home and ui.is_running():
            close_window(ui, home)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--projected", action="store_true", help="Operate the map in the normal enlarged picture")
    args = parser.parse_args()
    set_thread_dpi(-4)
    run = Path(tempfile.mkdtemp(prefix="registered-system4-", dir=ROOT / "work/fixtures"))
    result = {"status": "failed", "engine": "xsystem4 1.0.0", "fixture": "original AIN6/SACT2 map",
              "projected_requested": args.projected}
    print(run, flush=True)
    try:
        verify(run, result, args.projected)
    except Exception as error:
        result["error"] = f"{type(error).__name__}: {error}"
        print(result["error"], file=sys.stderr)
    (run / "result.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    raise SystemExit(int(result["status"] != "pass"))
