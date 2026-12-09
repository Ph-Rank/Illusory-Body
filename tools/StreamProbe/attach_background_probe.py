"""Exercise exact-path attachment and same-process replacement without taking focus."""

import argparse
import ctypes as C
import ctypes.wintypes as W
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

from attach_probe import WINDOWED_HOTKEY_ID, launch_fixture, recreate
from run_fixture import (
    CONTROL_CLASS, CREATE_NO_WINDOW, PROJECT_ROOT, WM_HOTKEY, WM_KEYDOWN, artifact, bind, close_ours,
    find_window, foreground_window, get_window_rect, is_visible, manifest_metadata, post_message, wait_for,
    window_pid,
)


get_window = bind("GetWindow", W.HWND, W.HWND, W.UINT)


def active_frame(reader, manifest, producer):
    frame = json.loads(subprocess.run([str(reader), "--read-manifest", str(manifest)], cwd=manifest.parent,
                                      capture_output=True, timeout=12, check=True).stdout)
    if (frame["producer_pid"], frame["width"], frame["height"]) != (producer, 1080, 1080) or frame["color_samples"] < 20:
        raise RuntimeError("The saved nonproportional source crop did not produce the expected exact square content")
    return frame


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler", required=True)
    parser.add_argument("--fixture", required=True)
    parser.add_argument("--reader", required=True)
    parser.add_argument("--zero-owner", action="store_true", help="Use the original visible zero-size legacy owner")
    args = parser.parse_args()
    candidate = artifact(args.scaler, "VnUpscaler.exe")
    fixture = artifact(args.fixture, "VnEngineFixture.exe")
    reader = artifact(args.reader, "SharedTextureCheck.exe")
    root = Path(tempfile.mkdtemp(prefix="background-attach-", dir=PROJECT_ROOT / "work"))
    print(root, flush=True)
    report = {"status": "failed", "sha256": hashlib.sha256(candidate.read_bytes()).hexdigest(),
              "candidate": str(candidate)}
    native = control = exact = exact_event = decoy = decoy_event = twin = twin_event = None
    try:
        if find_window(CONTROL_CLASS, None) or not (foreground := foreground_window()):
            raise RuntimeError("A separate foreground and free native single-instance slot are required")
        runtime = root / "candidate"
        runtime.mkdir()
        shutil.copytree(candidate.parent / "effects", runtime / "effects")
        scaler = Path(shutil.copyfile(candidate, runtime / candidate.name))
        (runtime / "config").mkdir()
        profile_file = runtime / "config/vn-profiles.json"
        saved_profile = json.dumps({"version": 1, "games": [{"executable": str(fixture), "effect": 3, "capture": 1,
                                    "captureBounds": [0.125, 0, 0.875, 1]}]}).encode("utf-8")
        profile_file.write_bytes(saved_profile)

        decoy_path = Path(shutil.copyfile(fixture, root / fixture.name))
        decoy, decoy_event = launch_fixture(decoy_path, root, root / "decoy.jsonl", 500, activate=False)
        manifest = root / "attachment.vns"
        capture = "--gdi" if args.zero_owner else "--wgc"
        command = [str(scaler), "--attach", str(fixture).swapcase(), "--wait-seconds", "8", capture,
                   "--render-only", "1600x1080", "--share-texture", str(manifest)]
        native = subprocess.Popen(command, cwd=root, creationflags=CREATE_NO_WINDOW)

        def owned_control():
            window = find_window(CONTROL_CLASS, None)
            return window if window and window_pid(window) == native.pid else None

        control = wait_for(owned_control, "hidden owned attach controller")
        time.sleep(0.85)
        if manifest_metadata(manifest) or is_visible(control) or foreground_window() != foreground:
            raise RuntimeError("The background helper attached to a same-name process or disturbed the foreground")
        report["same_name_different_path_ignored"] = True

        progress = root / "exact.jsonl"
        exact, exact_event = launch_fixture(fixture, root, progress, 1100, handoff=True, activate=False,
                                           zero_owner=args.zero_owner)
        if args.zero_owner:
            owner = get_window(exact_event["hwnd"], 4)  # GW_OWNER
            bounds = W.RECT()
            if not owner or not is_visible(owner) or window_pid(owner) != exact.pid or not get_window_rect(owner, C.byref(bounds)):
                raise RuntimeError("The legacy fixture did not expose an exact visible owner")
            if bounds.left != bounds.right or bounds.top != bounds.bottom:
                raise RuntimeError("The legacy fixture's owner was not zero-size")
            report["visible_zero_size_owner"] = owner
        time.sleep(2.0)  # Let the original fixture's typewriter settle.
        wait_for(lambda: manifest_metadata(manifest), "first detached exact source")
        first = report["old_frame"] = active_frame(reader, manifest, native.pid)
        previous = []
        exact_event = recreate(exact_event, previous, exact, progress, activate=False)
        old_id = first["generation"].encode("ascii").lower()
        wait_for(lambda: (visible := manifest_metadata(manifest).lower()) and old_id not in visible, "replacement texture generation")
        followed = report["replacement_frame"] = active_frame(reader, manifest, native.pid)
        report["replacement"] = {"from": previous[-1], "to": exact_event["hwnd"], "pid": exact_event["pid"]}
        if followed["generation"] == first["generation"] or exact_event["pid"] != exact.pid:
            raise RuntimeError("The replacement did not render a fresh generation for the exact original PID")
        if not post_message(exact_event["hwnd"], WM_KEYDOWN, 0x70, 0):
            raise C.WinError(C.get_last_error())
        update = report["replacement_update"] = active_frame(reader, manifest, native.pid)
        if update["generation"] != followed["generation"] or update["frame_rgb_hash"] == followed["frame_rgb_hash"]:
            raise RuntimeError("The replacement did not deliver the change made to its own live scene")

        if not post_message(control, WM_HOTKEY, WINDOWED_HOTKEY_ID, 0):
            raise C.WinError(C.get_last_error())
        wait_for(lambda: manifest.exists() and not manifest_metadata(manifest), "manual stop")
        exact_event = recreate(exact_event, previous, exact, progress, activate=False)
        time.sleep(0.85)
        if manifest_metadata(manifest) or native.poll() is not None:
            raise RuntimeError("A manual pause allowed an unsolicited reattachment")
        if not post_message(control, WM_HOTKEY, WINDOWED_HOTKEY_ID, 0):
            raise C.WinError(C.get_last_error())
        wait_for(lambda: manifest_metadata(manifest), "manual resume to exact background process")
        report["manual_resume"] = active_frame(reader, manifest, native.pid)

        close_ours(exact_event["hwnd"], exact)
        if native.wait(timeout=8) != 0 or manifest.exists() or decoy.poll() is not None:
            raise RuntimeError("Closing the exact game did not clean up its export while leaving the decoy alone")
        logfile = (runtime / "logs/vn-upscaler.log").read_text(encoding="utf-8")
        selected = "GDIFrameSource 初始化完成" if args.zero_owner else "GraphicsCaptureFrameSource 初始化完成"
        forbidden = "GraphicsCaptureFrameSource 初始化完成" if args.zero_owner else "GDIFrameSource 初始化完成"
        if (logfile.count("Followed a replacement window owned by PID") != 1 or selected not in logfile
                or forbidden in logfile or profile_file.read_bytes() != saved_profile):
            raise RuntimeError("Unexpected attachment count or silent changes to the saved settings")
        report["attached_process_cleanup"] = True

        exact, exact_event = launch_fixture(fixture, root, root / "ambiguous-a.jsonl", 700, activate=False)
        twin, twin_event = launch_fixture(fixture, root, root / "ambiguous-b.jsonl", 1200, activate=False)
        wait_index = command.index("--wait-seconds") + 1
        command[wait_index] = "1"
        unclear = subprocess.run(command, cwd=root, creationflags=CREATE_NO_WINDOW, timeout=6)
        if unclear.returncode != 5 or manifest.exists() or foreground_window() != foreground:
            raise RuntimeError("Two eligible copies did not produce a clean timeout with unchanged foreground")
        report["ambiguous_exact_copies_exit_code"] = unclear.returncode
        report["status"] = "pass"
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        report["error"] = str(error)
        if isinstance(error, subprocess.CalledProcessError) and error.stderr:
            report["stderr"] = error.stderr.decode("utf-8", errors="replace")
    finally:
        close_ours(control, native)
        for event, process in ((exact_event, exact), (twin_event, twin), (decoy_event, decoy)):
            close_ours(event["hwnd"] if event else None, process)
        (root / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(json.dumps({"status": report["status"], "error": report.get("error")}))
    return int(report["status"] != "pass")


if __name__ == "__main__":
    raise SystemExit(main())
