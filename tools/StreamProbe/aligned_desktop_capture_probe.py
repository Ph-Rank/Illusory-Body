"""Sample only three pixels occupied by the original passive fixture in DXGI Desktop Duplication."""

import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile

from hybrid_probe import candidate_copy
from run_fixture import (
    CONTROL_CLASS, CREATE_NO_WINDOW, PROJECT_ROOT, SCALER_CLASS, artifact, close_ours, find_window,
    foreground_window, is_visible, set_thread_dpi, wait_for, window_pid,
)
from uu_aligned_probe import bounds, get_window, native_cursor, pixel_client


SOURCE = PROJECT_ROOT / "artifacts" / "sunshine-source" / "VnSunshineSource.exe"
SOURCE_SHA = "7e265a3bf772bc40fc8c23b9a5a6883a0f4b588de4ee5a49fc32e431f9e4845d"


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def sample(watcher, hwnd, pid, marker, root):
    value = subprocess.run((str(watcher), "--sample-desktop-lab-marker", str(hwnd), str(pid), str(SOURCE), marker),
                           cwd=root, capture_output=True, text=True, timeout=8, creationflags=CREATE_NO_WINDOW)
    if value.returncode:
        raise RuntimeError(value.stderr.strip() or "the scoped desktop marker reader failed")
    result = json.loads(value.stdout)
    if result["marker"] != marker or result["matched_points"] != 3:
        raise AssertionError("the desktop sampler did not resolve the expected marker")
    return result


def start_source(folder, marker):
    (folder / "vn-sunshine-source.dat").touch(exist_ok=False)
    (folder / "source-color.txt").write_text(marker + "\n", encoding="ascii")
    trace = folder / "fixture.log"
    with trace.open("wb") as log:
        process = subprocess.Popen((str(SOURCE), "--half"), cwd=folder,
                                   stdout=log, stderr=subprocess.STDOUT, creationflags=CREATE_NO_WINDOW)

    def source_ready():
        match = re.search(rb"VN_SUNSHINE_SOURCE:ready:(\d+):(\d+)", trace.read_bytes())
        if match and int(match[2]) == process.pid:
            handle = int(match[1])
            if window_pid(handle) == process.pid and is_visible(handle):
                return handle
        return None

    try:
        return process, wait_for(source_ready, "exact passive source on the current display")
    except Exception:
        close_ours(None, process)
        raise


def run(candidate, watcher, root, report, use_cover):
    if not set_thread_dpi(W.HANDLE(-4)):
        raise C.WinError(C.get_last_error())
    if digest(SOURCE) != SOURCE_SHA:
        raise RuntimeError("the original passive desktop fixture has changed")

    shader = candidate.parent / "effects" / "Lanczos.hlsl"
    sound = shader.read_bytes()
    needle = b"return float4(color, 1);"
    if sound.count(needle) != 1:
        raise RuntimeError("the source-compatible color swizzle could not be staged")
    shader.write_bytes(sound.replace(needle, b"return float4(color.grb, 1);", 1))
    report["scoped_lanczos_marker_shader_sha256"] = digest(shader)

    initial_foreground, initial_cursor = foreground_window(), native_cursor()
    if find_window(SCALER_CLASS, None):
        raise RuntimeError("a scaling window already exists on the current desktop")
    fixture = scaler = hwnd = cover = cover_window = None
    try:
        fixture, hwnd = start_source(root, "R")
        report["source_client_physical"] = pixel_client(hwnd)
        report["desktop_original"] = sample(watcher, hwnd, fixture.pid, "R", root)

        if use_cover:
            cover_root = root / "sunshine-windows-host-cover"
            cover_root.mkdir()
            cover, cover_window = start_source(cover_root, "B")
            if pixel_client(cover_window) != tuple(report["source_client_physical"]):
                raise AssertionError("the second passive fixture must cover the same three pixels")
            report["desktop_unrelated_window_before_start"] = sample(watcher, cover_window, cover.pid, "B", cover_root)

        scaler = subprocess.Popen((str(candidate), "--hidden", "--window", str(hwnd), "--uu-remote", "--wgc", "--lanczos"),
                                  cwd=candidate.parent, creationflags=CREATE_NO_WINDOW)

        def visible_overlay():
            current = find_window(SCALER_CLASS, "VN Upscaler")
            return current if (current and is_visible(current) and window_pid(current) == scaler.pid
                               and get_window(current, 4) == hwnd and bounds(current) == pixel_client(hwnd)) else None

        wait_for(visible_overlay, "exact aligned WGC overlay", 14)
        if cover:
            report["desktop_unrelated_window_after_start"] = sample(watcher, cover_window, cover.pid, "B", cover_root)
            close_ours(cover_window, cover)
            report["cover_exit_code"] = cover.returncode
            cover = None
            if report["cover_exit_code"] != 0:
                raise RuntimeError("the passive covering fixture did not close normally")
        report["desktop_enhanced_first"] = sample(watcher, hwnd, fixture.pid, "G", root)
        # Change the existing original fixture so cached desktop frames cannot satisfy both phases.
        (root / "source-color.txt").write_text("G\n", encoding="ascii")
        report["desktop_enhanced_next_source_frame"] = sample(watcher, hwnd, fixture.pid, "R", root)

        close_ours(find_window(CONTROL_CLASS, None), scaler)
        report["scaler_exit_code"] = scaler.returncode
        scaler = None
        report["desktop_original_after_stop"] = sample(watcher, hwnd, fixture.pid, "G", root)
    finally:
        if cover:
            close_ours(cover_window, cover)
            report["cover_exit_code"] = cover.returncode
        if scaler:
            close_ours(find_window(CONTROL_CLASS, None), scaler)
            report["scaler_exit_code"] = scaler.returncode
        if fixture:
            close_ours(hwnd, fixture)
            report["source_exit_code"] = fixture.returncode
        report["foreground_preserved"] = foreground_window() == initial_foreground
        report["cursor_preserved_at_checkpoints"] = native_cursor() == initial_cursor


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler", required=True)
    parser.add_argument("--sampler", required=True)
    parser.add_argument("--occluder", action="store_true", help="use a second passive fixture at the same three desktop pixels")
    args = parser.parse_args()
    source = artifact(args.scaler, "VnUpscaler.exe")
    sampler = artifact(args.sampler, "OutputCapture.exe")
    root = Path(tempfile.mkdtemp(prefix="sunshine-windows-host-aligned-dda-", dir=PROJECT_ROOT / "work"))
    report = {"status": "failed", "capture": "DXGI Desktop Duplication on the original fixture monitor",
              "scaler_sha256": digest(source), "source_sha256": SOURCE_SHA, "sampler_sha256": digest(sampler)}
    print(root, flush=True)
    try:
        run(candidate_copy(source, root / "candidate"), sampler, root, report, args.occluder)
        if report["scaler_exit_code"] or report["source_exit_code"] or not report["foreground_preserved"]:
            raise RuntimeError("the scoped run changed foreground or its processes did not exit cleanly")
        report["status"] = "pass"
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        (root / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
