"""Validate OBS's shared source against only the project’s original scaler fixture."""

import argparse
from contextlib import ExitStack
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import threading

from verify_shared_source import Obs, P, S, U, OBS_SHA256, SOURCE_ID, RawVideoCallback
from verify_shared_source import open_module, open_portable_module, read_manifest_bytes, require, start_libobs, wait_for

import run_fixture as windows
import stream_probe as window_identity


EXPECTED_SCALER = "0681baf2f5f974f3b802f4394e2caf6c7c517709e0374b3f4d976f4081ccac69"
EXPECTED_DETACHED = {
    "4be6cffa8ba660d108e85bd0d6ae23e3cb63ab7f8278eb4358fdd71b376ce2bc": True,
    "d9b803ac4af2c20ce5590d2b822cb1406cf269aadfb4f565e5eebe03ae8e20f8": True,
    "833a7cdad2fc5429744ace43091693a6e51cc96ce099d4d456ba4baccfc23504": False,
}
DETACHED_CANVAS = (1600, 1080)
DETACHED_CONTENT = (1440, 1080)
ENUM_CHILDREN = windows.bind("EnumChildWindows", W.BOOL, W.HWND, window_identity.ENUM_PROC, W.LPARAM)


def preview_windows(pid):
    classes = {window_identity.SCALING_CLASS, window_identity.RENDERER_CLASS}
    found = []

    @window_identity.ENUM_PROC
    def check(hwnd, _):
        if windows.window_pid(hwnd) == pid:
            classname = window_identity.window_string(window_identity.get_class, hwnd)
            if classname in classes:
                found.append((int(hwnd), classname, bool(windows.is_visible(hwnd))))
        return True

    @window_identity.ENUM_PROC
    def top(hwnd, _):
        if windows.window_pid(hwnd) == pid:
            check(hwnd, 0)
            ENUM_CHILDREN(hwnd, check, 0)
        return True

    window_identity.win_check(window_identity.enum_windows(top, 0), "EnumWindows")
    return found


def manifest_metadata(file):
    raw = read_manifest_bytes(file)
    if not raw:
        return None
    rows = raw.decode("ascii").splitlines()
    width, height, pixel_format = map(int, rows[2].split())
    low, high = map(int, rows[3].split())
    return {
        "width": width, "height": height, "format": pixel_format,
        "luid": (low, high), "producer_pid": int(rows[4]),
    }


class Samples:
    def __init__(self, width, height):
        self.geometry = (width, height)
        self.lock = threading.Lock()
        self.frames = 0
        self.minimum_color = 196
        self.blank_streak = 0
        self.invalid_opaque = 0
        self.hashes = set()
        self.callback = RawVideoCallback(self.receive)

    def receive(self, _, pointer):
        frame = pointer.contents
        width, height = self.geometry
        if not frame.data[0] or frame.linesize[0] < width * 4:
            return
        colors = bytearray()
        colored = 0
        lit = False
        translucent = False
        for y in range(1, 15):
            for x in range(1, 15):
                offset = (y * height // 15) * frame.linesize[0] + (x * width // 15) * 4
                bgra = C.string_at(frame.data[0] + offset, 4)
                rgb = bgra[:3]
                colors.extend(rgb)
                lit = lit or max(rgb) > 8
                colored += max(rgb) > 24 and max(rgb) - min(rgb) > 15
                translucent = translucent or bgra[3] != 255
        with self.lock:
            self.blank_streak = 0 if lit else self.blank_streak + 1
            if colored >= 40:
                self.frames += 1
                self.minimum_color = min(self.minimum_color, colored)
                self.invalid_opaque += translucent
                self.hashes.add(hashlib.sha256(colors).hexdigest())

    def stats(self):
        with self.lock:
            return {
                "colored_frames": self.frames, "minimum_color_samples": self.minimum_color,
                "distinct_sampled_pictures": len(self.hashes), "nonopaque_frames": self.invalid_opaque,
                "consecutive_black_frames": self.blank_streak,
            }


def capture(obs, module, manifest, work, adapter, metadata, report, detached, portable_layout):
    width, height = metadata["width"], metadata["height"]
    report["obs_version"] = start_libobs(obs, work, adapter, width, height)
    if portable_layout:
        open_portable_module(obs, module)
        report["module_loader"] = "relative OBS portable plugin discovery"
    else:
        open_module(obs, module, work)
        report["module_loader"] = "exact direct path"
    with ExitStack() as cleanup:
        data = obs.data(cleanup, {"manifest_path": manifest})
        source = obs.call("obs_source_create", P, (S, S, P, P), SOURCE_ID, b"original native scaler fixture", data, None)
        require(source, "could not create the OBS shared source")
        cleanup.callback(obs.call, "obs_source_release", None, (P,), source)
        obs.call("obs_set_output_source", None, (U, P), 0, source)
        cleanup.callback(obs.call, "obs_set_output_source", None, (U, P), 0, None)
        samples = Samples(width, height)
        obs.call("obs_add_raw_video_callback", None, (P, RawVideoCallback, P), None, samples.callback, None)
        cleanup.callback(obs.call, "obs_remove_raw_video_callback", None,
                         (RawVideoCallback, P), samples.callback, None)
        try:
            wait_for(lambda: samples.stats()["distinct_sampled_pictures"] >= 3, 5,
                     "three different images from the native scaler")
        finally:
            report["obs_samples"] = samples.stats()
        require(report["obs_samples"]["nonopaque_frames"] == 0, "OBS emitted nonopaque colored pixels")
        if detached is not None:
            fixture, fixture_hwnd, scaler, previous_foreground = detached
            report["preview_windows_during_capture"] = preview_windows(scaler.pid)
            require(not report["preview_windows_during_capture"], "detached scaler constructed a preview window")
            report["foreground_preserved"] = windows.foreground_window() == previous_foreground
            require(report["foreground_preserved"], "foreground changed during the scoped detached capture")
            windows.close_ours(fixture_hwnd, fixture)
            wait_for(lambda: not read_manifest_bytes(manifest), 4, "detached source manifest to clear")
            wait_for(lambda: samples.stats()["consecutive_black_frames"] >= 3, 4, "OBS to clear stale frames")
            report["manifest_cleared_on_source_close"] = True
            report["manifest_reserved_until_scaler_exits"] = manifest.exists()
            report["obs_black_frames_after_source_close"] = samples.stats()["consecutive_black_frames"]


def run(obs, args, report):
    work = args.work
    require(not windows.find_window(windows.CONTROL_CLASS, None), "a VN Upscaler instance is already running")
    fixture = scaler = fixture_hwnd = None
    manifest = work / "capture.vns"
    try:
        logfile = work / "fixture.jsonl"
        fixture_args = [str(args.fixture), "--renderer", "gdi", "--width", "800", "--height", "600",
                        "--log", str(logfile)]
        if not args.foreground_required:
            fixture_args += ["--duration", "60"]
        fixture = subprocess.Popen(fixture_args, cwd=work, creationflags=subprocess.CREATE_NO_WINDOW)
        ready = windows.wait_for(lambda: windows.ready_event(logfile, fixture.pid), "original fixture")
        fixture_hwnd = ready["hwnd"]
        require(window_identity.window_image(fixture_hwnd).samefile(args.fixture), "unexpected fixture window")
        if args.foreground_required:
            windows.wait_for(lambda: windows.foreground_window() == fixture_hwnd, "fixture foreground")
        require(windows.post_message(fixture_hwnd, windows.WM_KEYDOWN, 0x71, 1), "could not animate the fixture")
        previous_foreground = windows.foreground_window()

        scaler_args = [str(args.scaler), "--window", str(fixture_hwnd), "--lanczos",
                       "--hidden", "--share-texture", str(manifest)]
        if args.detached:
            scaler_args += ["--render-only", "1600x1080"]
        else:
            scaler_args.append("--stream")
        if args.capture == "gdi":
            scaler_args.append("--gdi")
        elif args.detached:
            scaler_args.append("--wgc")
        scaler = subprocess.Popen(scaler_args, cwd=work, creationflags=subprocess.CREATE_NO_WINDOW)
        if not args.detached:
            output = windows.wait_for(lambda: windows.visible_scaler(fixture_hwnd, scaler.pid), "scaler output", 20)
        metadata = windows.wait_for(lambda: manifest_metadata(manifest), "live shared texture manifest", 20)
        require(metadata["producer_pid"] == scaler.pid, "texture manifest belongs to an unexpected process")
        report["metadata"] = metadata
        detached = None
        if args.detached:
            require((metadata["width"], metadata["height"]) == DETACHED_CONTENT,
                    "detached manifest does not match the fixture's 4:3 content")
            report["canvas_size"] = DETACHED_CANVAS
            report["preview_windows_at_publication"] = preview_windows(scaler.pid)
            require(not report["preview_windows_at_publication"], "detached scaler constructed a preview window")
            report["source_started_in_foreground"] = previous_foreground == fixture_hwnd
            detached = (fixture, fixture_hwnd, scaler, previous_foreground)
        else:
            left, top, right, bottom = windows.output_geometry(output)
            require((metadata["width"], metadata["height"]) == (right - left, bottom - top),
                    "manifest does not match native scaler content dimensions")
            report["content_rect"] = (left, top, right, bottom)
        capture(obs, args.module, manifest, work, args.adapter, metadata, report, detached, args.portable_layout)
    finally:
        windows.close_ours(windows.find_window(windows.CONTROL_CLASS, None), scaler)
        windows.close_ours(fixture_hwnd, fixture)
        report["manifest_removed"] = not manifest.exists()
    require(report["manifest_removed"], "producer did not delete its manifest")


def sha256(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--obs-runtime", required=True, type=Path)
    parser.add_argument("--module", required=True, type=Path)
    parser.add_argument("--scaler", required=True, type=Path)
    parser.add_argument("--fixture", required=True, type=Path)
    parser.add_argument("--work", required=True, type=Path)
    parser.add_argument("--capture", choices=("wgc", "gdi"), default="wgc")
    parser.add_argument("--detached", action="store_true", help="verify the exact pinned 1600x1080 render-only candidate")
    parser.add_argument("--portable-layout", action="store_true", help="verify the OBS portable module discovery path")
    parser.add_argument("--adapter", type=int, default=0)
    args = parser.parse_args()
    args.obs_runtime = args.obs_runtime.resolve(strict=True)
    args.module = windows.artifact(args.module, "vn-shared-texture-lab.dll")
    args.scaler = windows.artifact(args.scaler, "VnUpscaler.exe")
    args.fixture = windows.artifact(args.fixture, "VnEngineFixture.exe")
    args.work = args.work.resolve()
    require(args.obs_runtime.drive.casefold() == "e:" and args.work.drive.casefold() == "e:", "E-drive paths required")
    require(sha256(args.obs_runtime / "bin/64bit/obs.dll") == OBS_SHA256, "unexpected OBS runtime")
    expected = EXPECTED_DETACHED if args.detached else {EXPECTED_SCALER}
    digest = sha256(args.scaler)
    require(digest in expected, "unexpected native test candidate")
    args.foreground_required = EXPECTED_DETACHED[digest] if args.detached else True
    args.work.mkdir(parents=True, exist_ok=False)
    result = {"status": "fail", "network_started": False, "obs_capture": "named D3D11 output",
              "scaler_capture": args.capture, "scaler_sha256": digest, "render_only": args.detached}
    obs = Obs(args.obs_runtime)
    try:
        run(obs, args, result)
        result["status"] = "pass"
    except Exception as error:
        result["error"] = str(error)
    finally:
        obs.release()
        (args.work / "result.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
        print(json.dumps(result, indent=2))
    return result["status"] != "pass"


if __name__ == "__main__":
    sys.exit(main())
