"""Exercise an all-black opening, a single dim pixel, and a later fade in the registered player."""
from ctypes import wintypes as W
import json
from pathlib import Path
import subprocess
import tempfile
import uuid

import psutil

from fixture_input import press_game_key
from isolated_player_probe import close_window, from_point, presentation, registered_location, start_foreground_fixture, start_player
from run_fixture import PROJECT_ROOT, foreground_window, get_property, is_visible, ready_event, set_thread_dpi, wait_for
from uu_aligned_probe import pixel_client, rows


def exercise(root, result):
    runtime = registered_location()
    ui, home, worker, panel = start_player(runtime)
    fixture = PROJECT_ROOT / "work/fixtures/bin/VnEngineFixture.exe"
    sampler = PROJECT_ROOT / "artifacts/stream-probe/OutputCapture.exe"
    game = None
    source = 0
    try:
        trace = root / "game.jsonl"
        game = psutil.Popen([str(fixture), "--blank-start", "--profile-caption", "VN Opening " + uuid.uuid4().hex[:8],
                             "--width", "639", "--height", "477", "--log", str(trace)], cwd=root)
        source = wait_for(lambda: ready_event(trace, game.pid), "authored game", 8)["hwnd"]
        initial = list(pixel_client(source))
        def inspect_source(label):
            location = root / label
            location.mkdir()
            return json.loads(subprocess.check_output([str(sampler), "--inspect-opening", str(source), str(game.pid), str(fixture)],
                                                      cwd=location, timeout=8, creationflags=subprocess.CREATE_NO_WINDOW))

        result["source_black"] = inspect_source("black")
        output = start_foreground_fixture(ui, home, panel, game, source, until_unpresented=worker)
        try:
            wait_for(lambda: get_property(output, "VN.WaitingForPicture") == source, "first captured black frame", 9)
        except RuntimeError:
            result["observed_output"] = {"visible": bool(is_visible(output)), "ready": get_property(output, "VN.PresentationReady"),
                                         "waiting": get_property(output, "VN.WaitingForPicture")}
            raise
        centre = W.POINT((initial[0] + initial[2]) // 2, (initial[1] + initial[3]) // 2)
        result.update(hidden_while_black=not is_visible(output), source_hit=from_point(centre) == source,
                      foreground=foreground_window() == source, original_client=initial)
        if not all(result[key] for key in ("hidden_while_black", "source_hit", "foreground")) or get_property(output, "VN.PresentationReady"):
            raise AssertionError("The black capture covered the original game before a picture existed")

        def action(key, event):
            previous = len(rows(trace, game.pid))
            press_game_key(source, key)
            return wait_for(lambda: next((row for row in rows(trace, game.pid)[previous:] if row["event"] == event), None),
                            event, 2)["event"]

        def sample(*args):
            return json.loads(subprocess.check_output([str(sampler), str(output), str(runtime / "VnUpscaler.exe"),
                                                      str(fixture), *args], cwd=root, timeout=8,
                                                      creationflags=subprocess.CREATE_NO_WINDOW))

        result["single_dim_pixel"] = action(0x73, "dim-mark")
        if wait_for(lambda: presentation(worker, source, (1,)), "one dim pixel started the picture", 8) != output:
            raise AssertionError("The player started another session when the opening appeared")
        result["source_dim"] = inspect_source("dim")
        if get_property(output, "VN.WaitingForPicture"):
            raise AssertionError("The black-opening status remained after the first visible pixel")
        action(0x74, "blank-revealed")
        result["scene"] = sample()
        action(0x76, "fade-to-black")
        result["later_black"] = sample("--expect-black")
        if presentation(worker, source, (1,)) != output or get_property(output, "VN.WaitingForPicture"):
            raise AssertionError("An intentional fade interrupted the active presentation")
        action(0x74, "blank-revealed")
        result["scene_after_fade"] = sample()
        if initial != list(pixel_client(source)):
            raise AssertionError("The original game moved during its dark opening")
    finally:
        try:
            if game and game.is_running():
                if source:
                    close_window(game, source)
                else:
                    game.terminate()
        finally:
            if ui.is_running():
                close_window(ui, home)


if __name__ == "__main__":
    set_thread_dpi(-4)
    root = Path(tempfile.mkdtemp(prefix="registered-dark-opening-", dir=PROJECT_ROOT / "work/fixtures"))
    result = {"status": "failed"}
    print(root, flush=True)
    try:
        exercise(root, result)
        result["status"] = "pass"
    except Exception as exc:
        result["error"] = f"{type(exc).__name__}: {exc}"
        print(result["error"], flush=True)
    (root / "result.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    raise SystemExit(int(result["status"] != "pass"))
