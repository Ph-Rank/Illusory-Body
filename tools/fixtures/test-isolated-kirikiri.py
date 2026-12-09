"""Use the registered player's real Start button with a disposable KirikiriZ scene."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile

import psutil

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/StreamProbe"))
from isolated_player_probe import (click_reading_picture, close_window, presentation, registered_location,
                                   start_foreground_fixture, start_player)
from run_fixture import output_geometry, set_thread_dpi, wait_for
from uu_aligned_probe import bounds, pixel_client

scene = runpy.run_path(str(Path(__file__).with_name("test-capture.py")))


def exercise(root, shortcut, result):
    runtime = registered_location()
    native = runtime / "VnUpscaler.exe"
    result.update(runtime=str(runtime), sha256=hashlib.sha256(native.read_bytes()).hexdigest(),
                  ui_dll_sha256=hashlib.sha256((runtime / "ui/VnUpscaler.WinUI.dll").read_bytes()).hexdigest(),
                  launcher=str(shortcut))
    info = json.loads(subprocess.check_output([sys.executable, "-B", str(Path(__file__).with_name("run-kirikiri.py")),
                                               "--duration", "65"], cwd=ROOT))
    executable = Path(info["executable"]).resolve()
    game = psutil.Process(info["pid"])
    if not executable.is_relative_to(ROOT / "work/kirikiri-fixture") or Path(game.exe()) != executable:
        raise RuntimeError("unexpected scene executable")
    events = Path(info["events"])
    ui = None
    source = home = 0
    try:
        title = "VN Engine Fixture [KirikiriZ]"
        source = scene["await_window"](game.pid, lambda w: w["visible"] and w["class"] == "TVPMainWindow"
                                       and w["title"] == title, 15)["hwnd"]
        scene["fixture_ready"](events, "kirikiri")
        initial, frame = list(pixel_client(source)), list(bounds(source))
        result.update(initial_client=initial, initial_frame=frame, game_pid=game.pid, scene_executable=str(executable))
        ui, home, worker, panel = start_player(runtime, shortcut)
        start_foreground_fixture(ui, home, panel, game, source)
        output = wait_for(lambda: presentation(worker, source, (1,)), "foreground game presented after Start", 9)
        result["windowed"] = output_geometry(output)
        sampler = ROOT / "artifacts/stream-probe/OutputCapture.exe"
        sample = [str(sampler), str(output), str(native), str(executable), str(game.pid)]
        result["pixels"] = json.loads(subprocess.check_output(sample, cwd=root, timeout=15,
                                                              creationflags=subprocess.CREATE_NO_WINDOW))
        if result["pixels"]["colored"] < 20 or result["windowed"][2] - result["windowed"][0] <= initial[2] - initial[0]:
            raise AssertionError("missing or unscaled game imagery")
        aligned = click_reading_picture(worker, source, output, scene, result)
        live = list(pixel_client(source))
        result.update(client_during=live, frame_during=list(bounds(source)))
        if result["pointer"]["input"] != live or live != initial or list(bounds(source)) != frame:
            raise AssertionError("the native game footprint changed")
        targets = scene["target_points"](live, live, live)
        result["mouse"] = scene["replay_clicks"](aligned, source, events, "kirikiri", targets, True, None)
        if not all(row["expected_target"] == row["activated_target"] for row in result["mouse"]["probes"]):
            raise AssertionError("the game's recorded mouse targets differ from the points clicked")
        close_window(game, source)
        close_window(ui, home)
        wait_for(lambda: not worker.is_running(), "engine shutdown")
        result["exit_order"] = "game followed by player; no explicit Stop"
    finally:
        if source and game.is_running():
            close_window(game, source)
        if ui and home and ui.is_running():
            close_window(ui, home)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--shortcut", type=Path, default=ROOT / "artifacts/启动 VN Upscaler.lnk")
    args = parser.parse_args()
    shortcut = args.shortcut.resolve(strict=True)
    if not shortcut.is_relative_to(ROOT / "artifacts") or shortcut.suffix.lower() != ".lnk":
        parser.error("use the release shortcut under the E-drive artifacts directory")
    set_thread_dpi(-4)
    folder = Path(tempfile.mkdtemp(prefix="registered-kirikiri-", dir=ROOT / "work/fixtures"))
    print(folder, flush=True)
    report = {"status": "failed", "engine": "KirikiriZ 1.4.0r2", "fixture": "original 800x600 startup.tjs"}
    try:
        exercise(folder, shortcut, report)
        report["status"] = "pass"
    except Exception as exc:
        report["error"] = f"{type(exc).__name__}: {exc}"
        print(report["error"], file=sys.stderr)
    (folder / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    sys.exit(int(report["status"] != "pass"))
