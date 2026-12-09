"""Exercise detached GPU output with one original source and one owned foreground control."""

import argparse
import ctypes as C
import ctypes.wintypes as W
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time

from attach_probe import launch_fixture
from run_fixture import (
    CONTROL_CLASS, CREATE_NO_WINDOW, PROJECT_ROOT, SCALER_CLASS, WM_HOTKEY, WM_KEYDOWN,
    artifact, bind, close_ours, find_window, foreground_window, get_window_rect, is_visible, manifest_metadata,
    physical_cursor, post_message, set_thread_dpi, set_window_pos, wait_for, window_pid,
)


get_ex_style = bind("GetWindowLongPtrW", C.c_ssize_t, W.HWND, C.c_int)


def cursor_position():
    value = W.POINT()
    if not physical_cursor(C.byref(value)):
        raise OSError("Could not sample the physical cursor")
    return [value.x, value.y]

def interactive_scaler():
    handle = find_window(SCALER_CLASS, None)
    return handle if handle and is_visible(handle) else None


def read_texture(reader, manifest, pid, accept, size=(1440, 1080)):
    probe = subprocess.run([str(reader), "--read-manifest", str(manifest)], cwd=manifest.parent, capture_output=True,
                           encoding="utf-8", errors="replace", timeout=12, check=False)
    if probe.returncode:
        raise RuntimeError(f"Could not read the detached native texture: {probe.stderr.strip()}")
    image = json.loads(probe.stdout)
    if (image["producer_pid"], image["width"], image["height"]) != (pid, *size):
        raise RuntimeError(f"Unexpected detached texture identity: {image}")
    return image if image["color_samples"] >= 20 and accept(image) else None


def resized_generation(reader, manifest, process, source, prior, outer_size, image_size):
    if not set_window_pos(source, None, 0, 0, *outer_size, 0x16):  # No move, reorder or activation.
        raise C.WinError(C.get_last_error())
    old = prior["generation"].encode("ascii").lower()
    wait_for(lambda: (current := manifest_metadata(manifest).lower()) and old not in current,
             "new fitted texture generation")
    frame = read_texture(reader, manifest, process.pid, lambda _: True, image_size)
    if not frame or frame["generation"] == prior["generation"]:
        raise RuntimeError("Resizing the original window did not present a fresh fitted image")
    return frame


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler", required=True)
    parser.add_argument("--fixture", default=PROJECT_ROOT / "work/fixtures/bin/VnEngineFixture.exe")
    parser.add_argument("--reader", required=True)
    parser.add_argument("--verify-defer", action="store_true",
                        help="Pause the reader while the original WGC scene changes")
    parser.add_argument("--background-at-start", action="store_true",
                        help="Explicitly select an original window launched without taking focus")
    parser.add_argument("--verify-resize", action="store_true", help="Resize the original fixture to a new aspect and back")
    args = parser.parse_args()
    candidate = artifact(args.scaler, "VnUpscaler.exe")
    fixture = artifact(args.fixture, "VnEngineFixture.exe")
    reader = artifact(args.reader, "SharedTextureCheck.exe")
    root = Path(tempfile.mkdtemp(prefix="detached-check-", dir=PROJECT_ROOT / "work"))
    print(root, flush=True)
    control = native = source = background_control = None
    source_window = control_window = None
    manifest = root / "detached.vns"
    report = {"status": "failed", "candidate": str(candidate), "sha256": hashlib.sha256(candidate.read_bytes()).hexdigest()}
    try:
        if find_window(CONTROL_CLASS, None):
            raise RuntimeError("An existing native host owns the single-instance session")
        runtime = root / "candidate"
        runtime.mkdir()
        shutil.copytree(candidate.parent / "effects", runtime / "effects")
        scaler = Path(shutil.copyfile(candidate, runtime / candidate.name))
        if args.background_at_start:
            control_window = foreground_window()
            if not control_window:
                raise RuntimeError("A separate foreground window is needed to observe focus preservation")
        source, event = launch_fixture(fixture, root, root / "source.jsonl", 260, activate=not args.background_at_start)
        source_window = event["hwnd"]
        time.sleep(3)
        before = cursor_position()
        source_style = get_ex_style(source_window, -20)

        if args.background_at_start:
            rejected = subprocess.run([str(scaler), "--window", str(source_window), "--wgc"], cwd=root,
                                      creationflags=CREATE_NO_WINDOW, timeout=8, check=False)
            if rejected.returncode != 2 or foreground_window() != control_window:
                raise RuntimeError("An interactive CLI source must remain a foreground window")
            report["interactive_background_selection_rejected"] = True
            source_selection = ("--window", str(source_window))
        else:
            source_selection = ("--attach", str(fixture))
        flags = (*source_selection, "--wgc", "--lanczos", "--render-only", "1600x1080", "--share-texture",
                 str(manifest), "--measure")
        native = subprocess.Popen([str(scaler), *flags], cwd=root, creationflags=CREATE_NO_WINDOW)
        control = wait_for(lambda: find_window(CONTROL_CLASS, None), "owned native control")
        if window_pid(control) != native.pid or is_visible(control):
            raise RuntimeError("Detached control should be an exact hidden window")
        wait_for(lambda: manifest_metadata(manifest), "detached published texture metadata", 18)
        if args.verify_defer:
            if not post_message(source_window, WM_KEYDOWN, 0x71, 1):
                raise RuntimeError("Could not animate the original scene while the shared slot was unread")
            time.sleep(1.15)
            if not post_message(source_window, WM_KEYDOWN, 0x71, 1):
                raise RuntimeError("Could not pause the original scene before connecting the reader")
            time.sleep(0.15)
        first = read_texture(reader, manifest, native.pid, lambda _: True)
        if not first:
            raise RuntimeError("Initial detached frame had no fixture colors")
        report["first_texture"] = first
        expected_foreground = control_window if args.background_at_start else source_window
        report["first_foreground"] = {"actual": foreground_window(), "expected": expected_foreground}
        report["visible_scaler"] = interactive_scaler()
        if report["first_foreground"]["actual"] != expected_foreground or report["visible_scaler"]:
            raise RuntimeError("The detached exporter created an on-screen scaler or changed game focus")
        if args.verify_defer:
            caught_up = wait_for(
                lambda: read_texture(reader, manifest, native.pid,
                                     lambda f: f["frame_rgb_hash"] != first["frame_rgb_hash"]),
                "final stopped source after the first late texture read",
            )
            if first["generation"] != caught_up["generation"]:
                raise RuntimeError("Late texture refresh unexpectedly changed the shared generation")
            report["caught_up_texture"] = caught_up
            first = caught_up

        if not args.background_at_start:
            background_control, control_event = launch_fixture(fixture, root, root / "foreground-control.jsonl", 1100)
            control_window = control_event["hwnd"]
        if not post_message(source_window, WM_KEYDOWN, 0x70, 1):
            raise RuntimeError("Could not change the exact background fixture")
        second = wait_for(
            lambda: read_texture(reader, manifest, native.pid, lambda f: f["frame_rgb_hash"] != first["frame_rgb_hash"]),
            "different source picture while another app is foreground",
        )
        if second["generation"] != first["generation"] or foreground_window() != control_window:
            raise RuntimeError("Detached output interrupted foreground or replaced the stable texture")
        report["background_texture"] = second

        if not post_message(control, WM_HOTKEY, 203, (0x77 << 16) | 5):
            raise RuntimeError("Could not switch the scoped detached comparison")
        comparison = wait_for(
            lambda: read_texture(reader, manifest, native.pid, lambda f: f["frame_rgb_hash"] != second["frame_rgb_hash"]),
            "same-size detached bilinear comparison",
        )
        report["comparison_texture"] = comparison
        if (comparison["generation"] != second["generation"] or foreground_window() != control_window
                or cursor_position() != before or get_ex_style(source_window, -20) != source_style
                or interactive_scaler()):
            raise RuntimeError("Detached comparison affected the source style, foreground or system cursor")
        report["foreground_cursor_and_source_style_preserved"] = True

        if args.verify_resize:
            if not post_message(control, WM_HOTKEY, 203, (0x77 << 16) | 5):
                raise C.WinError(C.get_last_error())
            enhanced = wait_for(lambda: read_texture(reader, manifest, native.pid,
                                                     lambda f: f["frame_rgb_hash"] == second["frame_rgb_hash"]),
                                "restore the matching enhanced scene before resizing")
            outer = W.RECT()
            if not set_thread_dpi(W.HANDLE(-4)) or not get_window_rect(source_window, C.byref(outer)):
                raise C.WinError(C.get_last_error())
            full = (outer.right - outer.left, outer.bottom - outer.top)
            reduced = (full[0] + 720 - event["width"], full[1] + 480 - event["height"])
            reduced_frame = resized_generation(reader, manifest, native, source_window, enhanced, reduced, (1600, 1067))
            restored_frame = resized_generation(reader, manifest, native, source_window, reduced_frame, full, (1440, 1080))
            if restored_frame["frame_rgb_hash"] != enhanced["frame_rgb_hash"] or foreground_window() != control_window:
                raise RuntimeError("Restoring the owned source extent altered the stable scene or foreground")
            report["source_resize"] = {"reduced": reduced_frame, "restored": restored_frame}

        close_ours(source_window, source)
        if args.background_at_start:
            wait_for(lambda: manifest.exists() and manifest.stat().st_size == 0, "clear closed background texture")
            close_ours(control, native)
        if (native.wait(timeout=8) != 0 or manifest.exists()
                or (background_control is not None and background_control.poll() is not None)):
            raise RuntimeError("Detached session cleanup failed or affected an unrelated process")
        report["source_close_cleaned_manifest"] = True
        trace = (runtime / "logs/vn-upscaler.log").read_text(encoding="utf-8")
        if "Starting detached capture and effects" not in trace or "Presenter initialized" in trace:
            raise RuntimeError("Output used the interactive presenter")
        if args.verify_defer:
            match = re.search(r"captured=(\d+) attempts=(\d+).*detached_deferred=(\d+)", trace)
            if not match:
                raise RuntimeError("Native log has no detached scheduling totals")
            captured, attempts, deferred = map(int, match.groups())
            report["native_effect_scheduling"] = {"captured": captured, "attempts": attempts, "deferred": deferred}
            if deferred < 5 or attempts >= captured:
                raise RuntimeError("The stalled reader did not suppress enough detached effect dispatches")
        report["detached_backend_only"] = True
        report["status"] = "pass"
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        report["error"] = str(error)
    finally:
        close_ours(control, native)
        close_ours(source_window, source)
        close_ours(control_window, background_control)
        print(json.dumps(report, indent=2))
        (root / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return int(report["status"] != "pass")


if __name__ == "__main__":
    sys.exit(main())
