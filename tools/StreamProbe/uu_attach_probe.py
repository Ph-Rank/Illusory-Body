"""Exercise same-coordinate launcher attachment without using the interactive desktop."""

import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
from pathlib import Path
import tempfile
import time
import uuid

from gui_publication_probe import Process, close_desktop, create_desktop, current_thread, get_desktop, input_desktop, set_desktop
from hybrid_probe import candidate_copy
from run_fixture import (
    CONTROL_CLASS, PROJECT_ROOT, SCALER_CLASS, artifact, find_window, foreground_window, get_property, is_visible,
    post_message, ready_event, set_thread_dpi, wait_for, window_pid,
)
from uu_aligned_probe import bounds, get_window, pixel_client, scenario


TITLE = "VN Engine Fixture [GDI]"
CLASS = "VNUpscalerOriginalFixture"


def main_case(candidate, fixture, desktop, root, report, wrong_title):
    scene = second_scene = app = first = second = replacement = None
    try:
        def start_scene(path, x, can_recreate):
            arguments = ["--x", x, "--y", 168, "--no-activate", "--log", path]
            if can_recreate:
                arguments.append("--handoff")
            return Process(fixture, arguments, desktop, root)

        first_log = root / "first.jsonl"
        scene = start_scene(first_log, 126, True)
        first = wait_for(lambda: ready_event(first_log, scene.pid), "first owned candidate")["hwnd"]
        if not wrong_title:
            second_log = root / "second.jsonl"
            second_scene = start_scene(second_log, 1200, False)
            second = wait_for(lambda: ready_event(second_log, second_scene.pid), "second owned candidate")["hwnd"]
        deadline = 2 if wrong_title else 14
        app = Process(candidate, ("--attach", fixture, "--attach-title", "No description matches this title" if wrong_title else TITLE,
                                  "--attach-class", CLASS, "--wait-seconds", deadline, "--uu-remote", "--gdi", "--lanczos"),
                      desktop, candidate.parent)
        if wrong_title:
            result = wait_for(lambda: app.poll(), "title filter timeout", 8)
            if result != 5 or find_window(SCALER_CLASS, None):
                raise AssertionError("the invalid title did not abstain from background attachment")
            report["unmatched_title_exit_code"] = result
            return

        # Two matching background windows cannot be chosen while neither has foreground.
        time.sleep(0.9)
        if app.poll() is not None or foreground_window() or find_window(SCALER_CLASS, None):
            raise AssertionError("the launcher picked a background window while two were equally eligible")
        report["ambiguous_background_candidates_waited"] = True
        report["competing_fixture_exit_code"] = second_scene.close(second)
        second_scene = None

        def exact_overlay(hwnd):
            overlay = find_window(SCALER_CLASS, "VN Upscaler")
            return (overlay if overlay and window_pid(overlay) == app.pid and is_visible(overlay)
                    and get_window(overlay, 4) == hwnd and get_property(overlay, "Magpie.SrcHWND") == hwnd
                    and bounds(overlay) == pixel_client(hwnd) else None)

        wait_for(lambda: exact_overlay(first), "only remaining background scene", 15)
        report["stages"] = []
        scenario(scene, first, app, first_log, report, "initial-background-attachment", False)
        if not post_message(first, 0x0100, 0x75, 0):  # Original fixture F6 recreates its own window.
            raise C.WinError(C.get_last_error())
        replacement = wait_for(lambda: ready_event(first_log, scene.pid, (first,)), "same process's replacement window", 8)["hwnd"]
        if replacement == first or window_pid(replacement) != scene.pid or foreground_window():
            raise AssertionError("the replacement was not passive or did not belong to the exact original process")
        wait_for(lambda: exact_overlay(replacement), "same process's replacement enhanced in background", 15)
        scenario(scene, replacement, app, first_log, report, "background-source-replacement", False)
        report["bound_process_id"] = scene.pid
        report["source_exit_code"] = scene.close(replacement)
        scene = None

        wait_for(lambda: app.poll() is not None, "attached scaler exits with the exact game process", 8)
        if app.poll() != 0 or find_window(SCALER_CLASS, None):
            raise AssertionError("the launcher did not release its scaler after the game exited")
        report["exit_with_exact_process"] = True
    finally:
        if app:
            report["app_exit_code"] = app.close(find_window(CONTROL_CLASS, None))
        if scene:
            report["source_exit_code"] = scene.close(replacement or first)
        if second_scene:
            report["competing_fixture_exit_code"] = second_scene.close(second)


def run(candidate, fixture, root, report):
    before = input_desktop()
    prior_thread = get_desktop(current_thread())
    name = "VN_Launcher_" + uuid.uuid4().hex
    private = create_desktop(name, None, None, 0, 0x01ff, None)
    if not private:
        raise C.WinError(C.get_last_error())
    try:
        if not set_desktop(private) or not set_thread_dpi(W.HANDLE(-4)):
            raise C.WinError(C.get_last_error())
        positive, negative = root / "unique", root / "mismatch"
        positive.mkdir()
        negative.mkdir()
        report["follow"] = {}
        report["invalid_filter"] = {}
        main_case(candidate_copy(candidate, positive / "candidate"), fixture, name, positive, report["follow"], False)
        main_case(candidate_copy(candidate, negative / "candidate"), fixture, name, negative, report["invalid_filter"], True)
    finally:
        report["interactive_desktop_preserved"] = bool(set_desktop(prior_thread)) and input_desktop() == before
        close_desktop(private)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler", required=True)
    parser.add_argument("--fixture", required=True)
    args = parser.parse_args()
    candidate = artifact(args.scaler, "VnUpscaler.exe")
    fixture = artifact(args.fixture, "VnEngineFixture.exe")
    root = Path(tempfile.mkdtemp(prefix="native-uu-attach-", dir=PROJECT_ROOT / "work"))
    report = {"status": "failed", "sha256": hashlib.sha256(candidate.read_bytes()).hexdigest()}
    print(root, flush=True)
    try:
        run(candidate, fixture, root, report)
        follow, invalid = report["follow"], report["invalid_filter"]
        if follow["source_exit_code"] or follow["competing_fixture_exit_code"] or follow["app_exit_code"] or \
                invalid["source_exit_code"] or invalid["app_exit_code"] != 5 or not report["interactive_desktop_preserved"]:
            raise AssertionError("test process cleanup or exact title rejection failed")
        report["status"] = "pass"
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        (root / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
