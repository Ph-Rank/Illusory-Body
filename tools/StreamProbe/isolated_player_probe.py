"""Exercise the OS-registered WinUI player on an original game that remembers its placement."""
import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import time
import uuid

import psutil

from player_permissions import check_permissions
from run_fixture import (CLOSE, CONTROL_CLASS, PROJECT_ROOT, SCALER_CLASS, TITLE, artifact, bind, find_window,
                         foreground_window, get_property, is_visible, output_geometry, post_message, ready_event,
                         set_thread_dpi, wait_for, window_pid)
from uu_aligned_probe import above, bounds, get_style, pixel_client, rows


FAMILY = "VNUpscaler.Player_mr0h90p6xb9sy"
get_dlg = bind("GetDlgItem", W.HWND, W.HWND, C.c_int)
send = bind("SendMessageTimeoutW", W.LPARAM, W.HWND, W.UINT, W.WPARAM, W.LPARAM,
            W.UINT, W.UINT, C.POINTER(C.c_size_t))
set_foreground = bind("SetForegroundWindow", W.BOOL, W.HWND)
from_point = bind("WindowFromPoint", W.HWND, W.POINT)
parent = bind("GetAncestor", W.HWND, W.HWND, W.UINT)
enum_type = C.WINFUNCTYPE(W.BOOL, W.HWND, W.LPARAM)
enum_windows = bind("EnumWindows", W.BOOL, enum_type, W.LPARAM)
get_class = bind("GetClassNameW", C.c_int, W.HWND, W.LPWSTR, C.c_int)


def message(hwnd, mid, wp=0, lp=0):
    result = C.c_size_t()
    if not send(hwnd, mid, wp, lp, 2, 2500, C.byref(result)):
        raise C.WinError(C.get_last_error())
    return C.c_ssize_t(result.value).value


def main_window(pid):
    matches = []
    @enum_type
    def inspect(window, _):
        if window_pid(window) == pid and is_visible(window):
            kind = C.create_unicode_buffer(256)
            get_class(window, kind, len(kind))
            if kind.value == "WinUIDesktopWin32WindowClass":
                matches.append(window)
        return True
    enum_windows(inspect, 0)
    return matches[0] if len(matches) == 1 else None


def registered_location():
    command = "(Get-AppxPackage -Name VNUpscaler.Player).InstallLocation"
    result = subprocess.check_output(["powershell.exe", "-NoProfile", "-Command", command],
                                     encoding="utf-8", errors="strict").strip()
    if not result:
        raise ValueError("Register the verified player on this computer first.")
    return Path(result).resolve(strict=True)


def matching_ui(runtime):
    image = runtime / "ui/VnUpscaler.WinUI.exe"
    for entry in psutil.process_iter(["name", "exe"]):
        if entry.info["name"] == image.name and entry.info["exe"] and Path(entry.info["exe"]) == image:
            return entry
    return None


def start_player(runtime, shortcut=None):
    if matching_ui(runtime):
        raise ValueError("An existing player is open; the test only closes a player it launches.")
    os.startfile(str(shortcut) if shortcut else "shell:AppsFolder\\" + FAMILY + "!Player")
    ui = wait_for(lambda: matching_ui(runtime), "registered player", 18)
    try:
        hwnd = wait_for(lambda: main_window(ui.pid), "WinUI home window", 15)
        def host():
            panel = find_window(CONTROL_CLASS, None)
            child = next((p for p in ui.children() if p.pid == window_pid(panel)
                          and Path(p.exe()) == runtime / "VnUpscaler.exe"), None)
            if child and get_dlg(panel, 104):
                return child, panel
        engine, panel = wait_for(host, "isolated renderer connected to WinUI", 18)
        return ui, hwnd, engine, panel
    except Exception:
        hwnd = main_window(ui.pid)
        if hwnd:
            close_window(ui, hwnd)
        elif ui.is_running() and Path(ui.exe()) == runtime / "ui/VnUpscaler.WinUI.exe":
            # This invocation established there was no prior player. A stalled
            # activation may have a process and no HWND to close.
            ui.terminate()
            ui.wait(timeout=5)
        raise


def close_window(proc, hwnd):
    if proc.is_running() and window_pid(hwnd) == proc.pid:
        if not post_message(hwnd, CLOSE, 0, 0):
            raise C.WinError(C.get_last_error())
        proc.wait(timeout=8)


def presentation(worker, source, views, visible=True):
    hwnd = find_window(SCALER_CLASS, TITLE)
    if (hwnd and window_pid(hwnd) == worker.pid and get_property(hwnd, "VN.PresentationReady") == source and
            get_property(hwnd, "VN.PlayerView") in views and (not visible or is_visible(hwnd))):
        return hwnd


def inspect_pointer_view(output, source, expected_content=None):
    view = get_property(output, "VN.PlayerView")
    original = list(pixel_client(source))
    content = list(expected_content) if expected_content is not None else original
    dest = output_geometry(output)
    if view == 3:
        if dest != content or not get_style(output, -20) & 0x20:
            raise AssertionError(f"The native picture {dest} does not pass clicks through at its original content bounds {content}")
    elif view == 4:
        left, top, right, bottom = bounds(source)
        if not (dest[0] >= right or dest[2] <= left or dest[1] >= bottom or dest[3] <= top):
            raise AssertionError("The companion picture covers the source game")
        if (dest[2] - dest[0]) * 3 + 2 < (content[2] - content[0]) * 4:
            raise AssertionError("The adjacent picture offers too little enlargement")
    else:
        raise AssertionError(f"Unexpected pointer view {view}")
    return {"view": view, "picture": dest, "input": original, "content": content}


def inspect_projected_view(output, source, content=None):
    if not get_property(output, "VN.ProjectedInput") or get_property(output, "VN.PresentationReady") != source:
        raise AssertionError("The input check requires the enlarged interactive picture")
    input_rect = list(pixel_client(source))
    content = list(content) if content is not None else input_rect
    picture = output_geometry(output)
    if picture[2] - picture[0] <= content[2] - content[0]:
        raise AssertionError("The fixture is not actually enlarged")
    return {"view": get_property(output, "VN.PlayerView"), "picture": picture, "input": input_rect, "content": content}


def click_reading_picture(worker, source, output, scene, evidence, expected_content=None):
    left, top, right, bottom = output_geometry(output)
    center_x = (left + right) // 2
    if get_property(output, "VN.ProjectedInput"):
        point = W.POINT(center_x, top + 2)
        if foreground_window() != source or presentation(worker, source, (1, 2)) != output:
            raise RuntimeError("The verified player and fixture changed before opening the toolbar")
        if from_point(point) == output:
            scene["set_cursor"](point.x, point.y)
        def native_button():
            bar = find_window("VN_Upscaler_PlayerToolbar", None)
            if not bar or not is_visible(bar) or window_pid(bar) != worker.pid:
                return None
            button = get_dlg(bar, 3)
            if not button or not is_visible(button) or window_pid(button) != worker.pid:
                return None
            x0, y0, x1, y1 = bounds(button)
            pos = W.POINT((x0 + x1) // 2, (y0 + y1) // 2)
            return (button, pos) if from_point(pos) == button else None
        handle, at = wait_for(native_button, "visible native-input toolbar button", 2)
        scene["physical_mouse_sequence"](at, source, handle, ((2, 0), (4, 0)))
        pointer = wait_for(lambda: presentation(worker, source, (3, 4)), "explicit native input view", 5)
        evidence["native_entry"] = "player toolbar"
        evidence["pointer"] = inspect_pointer_view(pointer, source, expected_content)
        return pointer
    point = W.POINT(center_x, (top + bottom) // 2)
    renderer = scene["find_window_child"](output, None, scene["RENDERER_CLASS"], None)
    hit = from_point(point)
    evidence["reading_click"] = {
        "point": [point.x, point.y], "source": source, "window": output, "hit": hit,
        "foreground": foreground_window(), "above_source": above(output, source),
        "topmost": [bool(get_style(hwnd, -20) & 8) for hwnd in (output, source)],
    }
    if not hit or hit not in (output, renderer) or presentation(worker, source, (1, 2)) != output:
        raise AssertionError("The registered reading picture does not receive a hit at its visible centre")
    scene["physical_mouse_sequence"](point, source, hit, ((2, 0), (4, 0)))
    pointer = wait_for(lambda: presentation(worker, source, (3, 4)), "native mouse input after one click", 8)
    evidence["pointer"] = inspect_pointer_view(pointer, source, expected_content)
    return pointer


def focus_fixture(game, source):
    fixture_image = Path(game.exe()).resolve()
    if (not game.is_running() or window_pid(source) != game.pid or
            not any(fixture_image.is_relative_to(PROJECT_ROOT / folder) for folder in ("work", "artifacts"))):
        raise RuntimeError("Only the disposable game's top-level window may be captured")
    if foreground_window() != source:
        set_foreground(source)
        time.sleep(0.09)
    if foreground_window() != source:
        # Some desktops allow activation only as the result of a user's click.
        # Only hit-testable caption pixels of this exact original fixture are eligible.
        frame, client = bounds(source), pixel_client(source)
        scene = runpy.run_path(str(PROJECT_ROOT / "tools/fixtures/test-capture.py"))
        y = (frame[1] + client[1]) // 2
        for fraction in (0.3, 0.6, 0.15):
            x = round(client[0] + (client[2] - client[0]) * fraction)
            point = W.POINT(x, y)
            packed = x & 65535 | (y & 65535) << 16
            if from_point(point) == source and message(source, 0x84, 0, packed) == 2:
                scene["physical_mouse_sequence"](point, source, None, ((2, 0), (4, 0)), activate_caption=True)
                break
    if foreground_window() != source:
        raise RuntimeError("The fixture did not receive foreground focus; no capture was requested")


def invoke_player_button(ui, home, action="start"):
    subprocess.run(["powershell.exe", "-NoProfile", "-File", str(Path(__file__).with_name("Invoke-PlayerStart.ps1")),
                    "-PlayerProcess", str(ui.pid), "-HomeWindow", str(home), "-Action", action], check=True, timeout=8,
                   creationflags=subprocess.CREATE_NO_WINDOW)


def start_foreground_fixture(ui, home, panel, game, source, *, until_unpresented=None):
    focus_fixture(game, source)
    invoke_player_button(ui, home)
    # The player reads the current foreground window at the deadline. Cancel if another
    # app takes focus during this test instead of capturing an unrelated surface.
    started = time.monotonic()
    until = started + (7 if until_unpresented else 3.35)
    while time.monotonic() < until:
        active = foreground_window()
        if active and window_pid(active) == ui.pid and time.monotonic() - started < 1.5:
            # The WinUI input site can become active briefly while XAML
            # completes Start. Let its normal minimize finish first.
            if time.monotonic() - started < .4:
                time.sleep(.015)
                continue
            try:
                focus_fixture(game, source)
            except RuntimeError:
                active = foreground_window()
                if active and window_pid(active) == ui.pid and time.monotonic() - started < 1.5:
                    continue
                message(panel, 0x111, 102)
                raise
        active = foreground_window()
        if active != source or window_pid(source) != game.pid:
            kind = C.create_unicode_buffer(128)
            if active:
                C.windll.user32.GetClassNameW(W.HWND(active), kind, len(kind))
            owner = window_pid(active) if active else 0
            message(panel, 0x111, 102)
            raise RuntimeError(f"Foreground changed during the test countdown (game {source}, UI {home}, "
                               f"actual window {active}, class {kind.value}, owner {owner})")
        if until_unpresented:
            candidate = find_window(SCALER_CLASS, TITLE)
            if candidate and window_pid(candidate) == until_unpresented.pid:
                if get_property(candidate, "VN.PresentationReady"):
                    raise AssertionError("Missed the interval before the first presented frame")
                return candidate
        time.sleep(0.004 if until_unpresented else 0.025)
    if until_unpresented:
        raise RuntimeError("No renderer window appeared during startup")


def exercise(case, root, runtime, fixture, sampler, report, with_permissions):
    case_dir = root / case
    case_dir.mkdir()
    log, placement = case_dir / "events.jsonl", case_dir / "placement.txt"
    title = "VN Test " + uuid.uuid4().hex[:12]
    params = [str(fixture), "--x", "160", "--y", "165", "--width", "640", "--height", "480",
              "--remember-window", str(placement), "--log", str(log), "--duration", "90", "--profile-caption", title]
    ui = game = None
    source = home = 0
    proof = {"case": case}
    report["cases"].append(proof)

    def launch_game():
        game = psutil.Popen(params, cwd=case_dir)
        try:
            source = wait_for(lambda: ready_event(log, game.pid), "self-authored game window")["hwnd"]
        except Exception:
            game.terminate()
            raise
        return game, source

    def geometry(hwnd):
        return {"outer": list(bounds(hwnd)), "client": list(pixel_client(hwnd))}

    try:
        ui, home, engine, panel = start_player(runtime)
        game, source = launch_game()
        if with_permissions:
            local = Path(os.environ["LOCALAPPDATA"])
            report["access"] = check_permissions(ui.pid, runtime, root, local / "Packages" / FAMILY / "LocalState",
                                                 local / "VNUpscaler", game)
            if report["access"]["status"] != "pass":
                raise AssertionError("Player token access, fixture contents or volume formats differed from the expected controls")
        proof["initial"] = geometry(source)
        original = placement.read_bytes()
        game_pid = game.pid
        pre_frame = None
        if case == 'player-first':
            # This case closes the player with the game alive. Exercise the
            # other foreground entry with our own WinUI out of the way.
            bind('ShowWindowAsync', W.BOOL, W.HWND, C.c_int)(home, 6)
            wait_for(lambda: bind('IsIconic', W.BOOL, W.HWND)(home), 'test player minimized', 2)
            focus_fixture(game, source)
            message(panel, 0x0312, 201, (0x79 << 16) | 5)
            proof['entry'] = 'registered renderer windowed-hotkey handler on the foreground game'
        else:
            pre_frame = start_foreground_fixture(ui, home, panel, game, source,
                                                until_unpresented=engine if case == "close-during-start" else None)
            proof["entry"] = "registered WinUI Start button and foreground countdown"

        def output(aligned=False, visible=True):
            return presentation(engine, source, (3, 4) if aligned else (1, 2), visible)
        if case == "close-during-start":
            proof["during"] = geometry(source)
            if not pre_frame or get_property(pre_frame, "VN.PresentationReady"):
                raise AssertionError("Game closure must be initiated before the first frame is presented")
            proof["before_first_frame"] = {"worker_window": pre_frame, "presentation_ready": False}
            close_window(game, source)
            game = None
        else:
            screen = wait_for(lambda: output(visible=False), "presented game frame", 16)
            if case in ("game-first", "pointer"):
                try:
                    screen = wait_for(output, "visible enlarged game frame", 8)
                except RuntimeError:
                    proof["focus"] = {"foreground": foreground_window(), "game": source, "home": home,
                                      "ready": bool(get_property(screen, "VN.PresentationReady")), "visible": bool(is_visible(screen))}
                    raise
            proof["visible"] = bool(is_visible(screen))
            proof["output"] = output_geometry(screen)
            if proof["output"][2] - proof["output"][0] <= 640:
                raise AssertionError("the displayed game image did not enlarge")
            if sampler and case in ("game-first", "pointer"):
                sample = subprocess.run([str(sampler), str(screen), str(runtime / "VnUpscaler.exe"), str(fixture)],
                                        cwd=case_dir, capture_output=True, text=True, timeout=8,
                                        creationflags=subprocess.CREATE_NO_WINDOW)
                if sample.returncode:
                    raise RuntimeError(sample.stderr.strip())
                proof["capture"] = json.loads(sample.stdout)
                if proof["capture"]["colored"] < 20:
                    raise AssertionError("the enlarged output is missing the game's color pattern")
            if case == "pointer":
                # This release handles a click on its own reading view by showing the real game controls.
                message(screen, 0x201, 1, 0x400040)
                message(screen, 0x202, 0, 0x400040)
                overlay = wait_for(lambda: output(True), "aligned view after closing the reading view", 18)
                rect = proof["initial"]["client"]
                game_hits = []
                for part in (0.25, 0.5, 0.75):
                    point = W.POINT(round(rect[0]+(rect[2]-rect[0])*part), round(rect[1]+(rect[3]-rect[1])*part))
                    hit = from_point(point)
                    game_hits.append(window_pid(hit) == game.pid and (hit == source or parent(hit, 2) == source))
                proof["pointer"] = {**inspect_pointer_view(overlay, source), "native_hit_tests": game_hits}
                if proof["pointer"]["input"] != rect or not all(game_hits):
                    raise AssertionError("native game coordinates are not preserved")
            proof["during"] = geometry(source)
        if case in ("player-first", "engine-killed"):
            if case == "engine-killed":
                engine.kill()
                engine.wait(8)
            close_window(ui, home)
            ui = None
            proof["after_player_exit"] = geometry(source)
        if game:
            close_window(game, source)
            game = None
        if ui:
            close_window(ui, home)
            ui = None
        wait_for(lambda: not engine.is_running(), "render process exit")
        proof["saved"] = placement.read_text().strip()
        if placement.read_bytes() != original:
            raise AssertionError("the game persisted a different placement")
        log_first, log = log, case_dir / "reopened.jsonl"
        params[params.index("--log") + 1] = str(log)
        game, source = launch_game()
        proof["reopened"] = geometry(source)
        if any(proof.get(key, proof["initial"]) != proof["initial"] for key in ("during", "reopened", "after_player_exit")):
            raise AssertionError("the original game's window changed")
        events = [r for r in rows(log_first, game_pid) if r["event"] in ("size", "move", "ready")]
        ready = next(i for i, r in enumerate(events) if r["event"] == "ready")
        if any((r["width"], r["height"]) != (640,480) for r in events[ready:]):
            raise AssertionError("the game received a temporary resize after startup")
        proof["status"] = "pass"
    finally:
        if game:
            close_window(game, source)
        if ui:
            close_window(ui, home)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fixture", type=Path, required=True)
    parser.add_argument("--sampler", type=Path)
    parser.add_argument("--expected-sha256")
    parser.add_argument("--case", choices=("game-first", "player-first", "engine-killed", "close-during-start", "pointer"),
                        action="append")
    args = parser.parse_args()
    runtime = registered_location()
    fixture = artifact(args.fixture, "VnEngineFixture.exe")
    sampler = artifact(args.sampler, "OutputCapture.exe") if args.sampler else None
    root = Path(tempfile.mkdtemp(prefix="isolated-player-", dir=PROJECT_ROOT / "work"))
    print(root, flush=True)
    report = {"status":"failed","runtime":str(runtime),"cases":[]}
    try:
        set_thread_dpi(-4)
        binary = runtime / "VnUpscaler.exe"
        report["sha256"] = hashlib.sha256(binary.read_bytes()).hexdigest()
        if args.expected_sha256 and report["sha256"] != args.expected_sha256:
            raise ValueError("registered executable differs from the release")
        target = root / "unused.json"
        raw = subprocess.run([str(binary), "--list-gpus", str(target)], cwd=root, timeout=6)
        raw_ui = subprocess.run([str(runtime/"ui/VnUpscaler.WinUI.exe")], cwd=root, timeout=12)
        report["direct_launch"] = {"engine": raw.returncode, "ui": raw_ui.returncode}
        if raw.returncode != 5 or raw_ui.returncode != 5 or target.exists():
            raise AssertionError("direct unisolated launch did not fail closed")
        for i, case in enumerate(args.case or ["game-first","player-first","engine-killed","close-during-start","pointer"]):
            exercise(case, root, runtime, fixture, sampler, report, i == 0)
        report["status"] = "pass"
    except Exception as exc:
        report["error"] = f"{type(exc).__name__}: {exc}"
        print(report["error"], file=sys.stderr)
    (root/"result.json").write_text(json.dumps(report, indent=2)+"\n", encoding="utf-8")
    return int(report["status"] != "pass")


if __name__ == "__main__":
    sys.exit(main())
