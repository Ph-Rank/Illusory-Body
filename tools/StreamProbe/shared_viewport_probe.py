"""Check viewport descriptors against the actual WGC texture and exact owned source."""

import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import time

from attach_probe import launch_fixture
from detached_probe import cursor_position
from hybrid_probe import candidate_copy
from run_fixture import (
    CONTROL_CLASS, CREATE_NO_WINDOW, PROJECT_ROOT, artifact, close_ours, find_window, foreground_window,
    get_window_rect, manifest_metadata, reserved_metadata, set_thread_dpi, set_window_pos, wait_for, window_pid,
)


def command(image, *args, timeout=12):
    return subprocess.run([str(image), *map(str, args)], cwd=image.parent, creationflags=CREATE_NO_WINDOW,
                          capture_output=True, timeout=timeout)


def viewport_read(reader, texture, path):
    if not manifest_metadata(texture) or not reserved_metadata(path):
        return None
    step = command(reader, "--read-viewport", texture, path)
    return json.loads(step.stdout) if step.returncode == 0 else None


def require_shape(view, source, source_pid, scaler, client, crop, output):
    keys = ("source", "source_pid", "producer_pid", "client", "source_crop", "output")
    if tuple(view[key] for key in keys) != (source, source_pid, scaler.pid, client, crop, output):
        raise RuntimeError(f"Unexpected texture-bound geometry: {view}")


def create_scaler(image, source, root, label, capture):
    texture = root / f"{label}.vns"
    viewport = root / f"{label}.vnv"
    flags = ("--window", str(source), capture, "--lanczos", "--crop", "0.125,0.1,0.875,0.9",
             "--render-only", "1600x1080", "--share-texture", str(texture), "--share-viewport", str(viewport))
    process = subprocess.Popen([str(image), *flags], cwd=image.parent, creationflags=CREATE_NO_WINDOW)
    try:
        control = wait_for(lambda: find_window(CONTROL_CLASS, None), "exact native control")
        if process.pid != window_pid(control):
            raise RuntimeError("another scaler owns the visible control")
        wait_for(lambda: manifest_metadata(texture), "actual external picture", 21)
        return process, control, texture, viewport
    except BaseException:
        close_ours(None, process)
        raise


def prove_crop(reader, image, fixture, root, report):
    source_process = scaler = source = control = None
    before_focus = foreground_window()
    before_cursor = cursor_position()
    try:
        source_process, window = launch_fixture(fixture, root, root / "source.jsonl", 260, activate=False)
        source = window["hwnd"]
        time.sleep(2.2)
        scaler, control, texture, viewport = create_scaler(image, source, root, "wgc", "--wgc")
        first = wait_for(lambda: viewport_read(reader, texture, viewport), "first WGC viewport")
        require_shape(first, source, source_process.pid, scaler, [800, 600], [100, 60, 700, 540], [1350, 1080])
        original_bytes = reserved_metadata(viewport)
        first_frame = command(reader, "--read-manifest", texture)
        if first_frame.returncode or json.loads(first_frame.stdout)["generation"] != first["generation"]:
            raise RuntimeError("the initial geometry does not match a readable shared image")
        stale = root / "stale-first.vnv"
        stale.write_bytes(original_bytes)

        rectangle = W.RECT()
        if window_pid(source) != source_process.pid or not get_window_rect(source, C.byref(rectangle)):
            raise C.WinError(C.get_last_error())
        width = rectangle.right - rectangle.left - 160
        height = rectangle.bottom - rectangle.top - 200
        if not set_window_pos(source, None, 0, 0, width, height, 0x16):
            raise C.WinError(C.get_last_error())

        def new_generation():
            current = viewport_read(reader, texture, viewport)
            return current if current and current["generation"] != first["generation"] else None

        resized = wait_for(new_generation, "same original source with a new generation", 14)
        require_shape(resized, source, source_process.pid, scaler, [640, 400], [80, 40, 560, 360], [1600, 1067])
        resized_frame = command(reader, "--read-manifest", texture)
        if resized_frame.returncode or json.loads(resized_frame.stdout)["generation"] != resized["generation"]:
            raise RuntimeError("the resized geometry does not match a readable shared image")
        if command(reader, "--read-viewport", texture, stale).returncode == 0:
            raise RuntimeError("a prior valid geometry was accepted for a newer texture")
        malformed = root / "malformed.vnv"
        malformed.write_bytes(reserved_metadata(viewport) + b"0\n")
        if command(reader, "--read-viewport", texture, malformed).returncode == 0:
            raise RuntimeError("the parser accepted undeclared metadata")
        close_ours(source, source_process)
        if scaler.wait(timeout=8) or texture.exists() or viewport.exists():
            raise RuntimeError("the exact source did not reap the original texture and geometry")
        report.update(wgc_first=first, wgc_resized=resized, stale_generation_refused=True, malformed_refused=True)
    finally:
        close_ours(control if scaler and window_pid(control) == scaler.pid else None, scaler)
        close_ours(source, source_process)
    if foreground_window() != before_focus or cursor_position() != before_cursor:
        raise RuntimeError("the passive capture altered the foreground or pointer")


def prove_nonwgc(reader, image, fixture, root, report):
    source_process = scaler = source = control = None
    try:
        source_process, window = launch_fixture(fixture, root, root / "legacy.jsonl", 260, activate=False)
        source = window["hwnd"]
        scaler, control, texture, viewport = create_scaler(image, source, root, "legacy", "--gdi")
        frame = command(reader, "--read-manifest", texture)
        if frame.returncode or viewport.stat().st_size != 0 or command(
                reader, "--read-viewport", texture, viewport).returncode == 0:
            raise RuntimeError("non-WGC capture must render without supplying an inferred route")
        report["gdi_video_only"] = tuple(json.loads(frame.stdout)[key] for key in ("width", "height"))
        close_ours(source, source_process)
        if scaler.wait(timeout=8) or viewport.exists() or texture.exists():
            raise RuntimeError("legacy video-only lifecycle left stale metadata")
    finally:
        close_ours(control if scaler and window_pid(control) == scaler.pid else None, scaler)
        close_ours(source, source_process)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("scaler", "fixture", "reader"):
        parser.add_argument(f"--{name}", required=True)
    args = parser.parse_args()
    candidate = artifact(args.scaler, "VnUpscaler.exe")
    fixture = artifact(args.fixture, "VnEngineFixture.exe")
    reader = artifact(args.reader, "SharedTextureCheck.exe")
    root = Path(tempfile.mkdtemp(prefix="native-shared-viewport-", dir=PROJECT_ROOT / "work"))
    print(root, flush=True)
    report = {"status": "fail", "candidate": str(candidate), "sha256": hashlib.sha256(candidate.read_bytes()).hexdigest()}
    try:
        if find_window(CONTROL_CLASS, None) or not set_thread_dpi(W.HANDLE(-4)):
            raise RuntimeError("need a free native host slot and consistent physical coordinate reads")
        image = candidate_copy(candidate, root / "candidate")
        illegal = root / "illegal.vnv"
        if command(image, "--share-viewport", illegal).returncode != 2 or illegal.exists():
            raise RuntimeError("a geometry export without a directed detached texture was accepted")
        report["missing_texture_refused"] = True
        prove_crop(reader, image, fixture, root, report)
        prove_nonwgc(reader, image, fixture, root, report)
        report["status"] = "pass"
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        report["error"] = str(error)
    finally:
        (root / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(report["status"], report.get("error", ""))
    return int(report["status"] != "pass")


if __name__ == "__main__":
    raise SystemExit(main())
