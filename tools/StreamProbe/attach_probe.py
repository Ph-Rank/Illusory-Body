"""Exercise exact-path launch attachment with two original fixture processes."""

import argparse
import ctypes as C
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

from run_fixture import (
    CONTROL_CLASS, CREATE_NO_WINDOW, PROJECT_ROOT, SCALER_CLASS, TITLE, WM_HOTKEY, WM_KEYDOWN, artifact,
    close_ours, find_window, foreground_window, get_property, post_message, ready_event, visible_scaler,
    wait_for, window_pid,
)

VK_F6 = 0x75
WINDOWED_HOTKEY_ID = 201


def launch_fixture(image, work, log, x, handoff=False, activate=True, zero_owner=False, timing_marker=False, duration=None):
    command = [str(image), "--x", str(x), "--y", "210", "--log", str(log)]
    if handoff:
        command.append("--handoff")
    if not activate:
        command.append("--no-activate")
    if zero_owner:
        command.append("--zero-owner")
    if timing_marker:
        command.append("--timing-marker")
    if duration is not None:
        command.extend(("--duration", str(duration)))
    process = subprocess.Popen(command, cwd=work, creationflags=CREATE_NO_WINDOW)
    try:
        event = wait_for(lambda: ready_event(log, process.pid), "fixture ready")
        if activate:
            wait_for(lambda: foreground_window() == event["hwnd"], "fixture foreground")
        return process, event
    except BaseException:
        close_ours(None, process)
        raise


def capture_probe(probe, window, scaler, exact_fixture, work):
    sample = subprocess.run([str(probe), str(window), str(scaler), str(exact_fixture)], cwd=work,
                            capture_output=True, timeout=12, check=True)
    return json.loads(sample.stdout)


def signed_property(window, name):
    return C.c_ssize_t(get_property(window, f"Magpie.{name}") or 0).value


def saved_crop(window):
    rectangle = [signed_property(window, f"Src{edge}") for edge in ("Left", "Top", "Right", "Bottom")]
    size = [rectangle[2] - rectangle[0], rectangle[3] - rectangle[1]]
    if size != [600, 450]:
        raise RuntimeError(f"Expected the saved 75% source crop, got {size}")
    return rectangle


def recreate(event, previous_windows, process, log, activate=True):
    previous_windows.append(event["hwnd"])
    if not post_message(event["hwnd"], WM_KEYDOWN, VK_F6, 0):
        raise C.WinError(C.get_last_error())
    replacement = wait_for(lambda: ready_event(log, process.pid, previous_windows), "same-process replacement")
    wait_for(lambda: window_pid(event["hwnd"]) == 0, "original window destroyed")
    if activate:
        wait_for(lambda: foreground_window() == replacement["hwnd"], "replacement foreground")
    return replacement


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler", required=True)
    parser.add_argument("--fixture", default=PROJECT_ROOT / "work/fixtures/bin/VnEngineFixture.exe")
    parser.add_argument("--capture-probe", default=PROJECT_ROOT / "artifacts/stream-probe/OutputCapture.exe")
    parser.add_argument("--expect-replacement", action="store_true")
    args = parser.parse_args()
    candidate = artifact(args.scaler, "VnUpscaler.exe")
    fixture = artifact(args.fixture, "VnEngineFixture.exe")
    probe = artifact(args.capture_probe, "OutputCapture.exe")
    root = Path(tempfile.mkdtemp(prefix="attach-check-", dir=PROJECT_ROOT / "work"))
    print(root, flush=True)
    control = scaler = exact = decoy = None
    exact_event = decoy_event = None
    report = {"status": "failed", "candidate": str(candidate),
              "sha256": hashlib.sha256(candidate.read_bytes()).hexdigest()}
    try:
        if find_window(CONTROL_CLASS, None):
            raise RuntimeError("The native host is already running")
        runtime = root / "candidate"
        runtime.mkdir()
        shutil.copytree(candidate.parent / "effects", runtime / "effects")
        scaler_image = Path(shutil.copyfile(candidate, runtime / candidate.name))
        (runtime / "config").mkdir()
        profile_file = runtime / "config/vn-profiles.json"
        profile = {"version": 1, "games": [{
            "executable": str(fixture), "effect": 3, "capture": 1, "windowed": True, "streaming": True,
            "maxEffectRate": 12, "captureBounds": [0.125, 0.125, 0.875, 0.875],
        }]}
        profile_file.write_text(json.dumps(profile), encoding="utf-8")
        profile_sha = hashlib.sha256(profile_file.read_bytes()).hexdigest()
        decoy_path = Path(shutil.copyfile(fixture, root / fixture.name))
        decoy, decoy_event = launch_fixture(decoy_path, root, root / "decoy.jsonl", 500)
        command = [str(scaler_image), "--attach", str(fixture).swapcase(), "--wait-seconds", "15", "--wgc"]
        scaler = subprocess.Popen(command, cwd=root, creationflags=CREATE_NO_WINDOW)

        def own_control():
            window = find_window(CONTROL_CLASS, None)
            return window if window_pid(window) == scaler.pid else None

        control = wait_for(own_control, "hidden attach control")
        time.sleep(0.8)  # Give the foreground decoy several attach polls.
        if foreground_window() != decoy_event["hwnd"] or find_window(SCALER_CLASS, TITLE):
            raise RuntimeError("Same-name decoy was not a clean, foreground negative control")
        report["same_name_different_path_ignored"] = True

        exact_log = root / "exact.jsonl"
        exact, exact_event = launch_fixture(fixture, root, exact_log, 1100, handoff=args.expect_replacement)
        output = wait_for(lambda: visible_scaler(exact_event["hwnd"], scaler.pid), "attached exact output", 15)
        report["pids"] = {"native": scaler.pid, "decoy": decoy.pid, "attached": exact.pid}
        report["saved_profile_source"] = saved_crop(output)
        report["wgc"] = capture_probe(probe, output, scaler_image, fixture, root)

        if args.expect_replacement:
            previous_windows = []
            exact_event = recreate(exact_event, previous_windows, exact, exact_log)
            output = wait_for(lambda: visible_scaler(exact_event["hwnd"], scaler.pid), "followed replacement output", 15)
            report["replacement"] = {"old": previous_windows[-1], "new": exact_event["hwnd"],
                                     "pid": exact_event["pid"], "crop": saved_crop(output),
                                     "wgc": capture_probe(probe, output, scaler_image, fixture, root)}

            if not post_message(control, WM_HOTKEY, WINDOWED_HOTKEY_ID, 0):
                raise C.WinError(C.get_last_error())
            wait_for(lambda: not find_window(SCALER_CLASS, TITLE), "manual stop")
            exact_event = recreate(exact_event, previous_windows, exact, exact_log)
            time.sleep(1.0)
            if find_window(SCALER_CLASS, TITLE) or scaler.poll() is not None:
                raise RuntimeError("An automatic window replacement restarted or exited a manually paused helper")
            if not post_message(control, WM_HOTKEY, WINDOWED_HOTKEY_ID, 0):
                raise C.WinError(C.get_last_error())
            output = wait_for(lambda: visible_scaler(exact_event["hwnd"], scaler.pid), "manual restart", 15)
            report["manual_restart_after_second_replacement"] = {"new": exact_event["hwnd"],
                                                                  "pid": exact_event["pid"],
                                                                  "crop": saved_crop(output)}

        close_ours(exact_event["hwnd"], exact)
        if scaler.wait(timeout=8) != 0 or decoy.poll() is not None:
            raise RuntimeError("The native helper did not exit with its exact game process")
        report["auto_exit_with_target"] = True
        logfile = runtime / "logs/vn-upscaler.log"
        evidence = logfile.read_text(encoding="utf-8")
        if "GraphicsCaptureFrameSource 初始化完成" not in evidence or "GDIFrameSource 初始化完成" in evidence:
            raise RuntimeError("Explicit WGC did not override the saved GDI backend")
        if args.expect_replacement and evidence.count("Followed a replacement window owned by PID") != 1:
            raise RuntimeError("Expected exactly one automatic follow, with a separate manual restart")
        if hashlib.sha256(profile_file.read_bytes()).hexdigest() != profile_sha:
            raise RuntimeError("CLI overrides accidentally changed the saved profile file")
        report["wgc_override_saved_gdi_without_saving"] = True

        timeout = subprocess.run([str(scaler_image), "--attach", str(fixture), "--wait-seconds", "1"],
                                 cwd=root, creationflags=CREATE_NO_WINDOW, timeout=5, check=False)
        if timeout.returncode != 5 or find_window(SCALER_CLASS, TITLE):
            raise RuntimeError("Expected a timeout with no eligible game in the foreground")
        report["exact_title_timeout_code"] = timeout.returncode
        report["status"] = "pass"
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        report["error"] = str(error)
    finally:
        close_ours(control, scaler)
        close_ours(exact_event["hwnd"] if exact_event else None, exact)
        close_ours(decoy_event["hwnd"] if decoy_event else None, decoy)
        saved = (json.dumps(report, indent=2) + "\n")
        (root / "result.json").write_text(saved, encoding="utf-8")
        print(saved, end="")
    return int(report["status"] != "pass")


if __name__ == "__main__":
    sys.exit(main())
