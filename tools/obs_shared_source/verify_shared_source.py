"""Exercise the lab OBS source against our scoped, patterned D3D11 producer."""

import argparse
from contextlib import ExitStack
import ctypes as C
import ctypes.wintypes as W
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import threading
import time

# Reuse the project's exact libobs ABI bindings and lifetime helpers.
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "StreamProbe"))
from obs_record import Obs, P, S, U, VideoInfo, encode_local, utf8, wait_for
import stream_probe as window_api


WIDTH = 800
HEIGHT = 600
SOURCE_ID = b"vn_upscaler_shared_texture_test"
OBS_SHA256 = "4aa1efd403d8c61a54c2e72d04c9b94dad9d53f0d96cd5d6e61b2fc218b67f0f"
POINTS = (
    (0, 0), (1, 0), (0, 1), (25, 15), (159, 120), (400, 299),
    (501, 376), (799, 599), (799, 0), (0, 599), (400, 590), (794, 300),
)

kernel = C.WinDLL("kernel32", use_last_error=True)
open_file = window_api.bind(
    kernel, "CreateFileW", W.HANDLE, W.LPCWSTR, W.DWORD, W.DWORD,
    W.LPVOID, W.DWORD, W.DWORD, W.HANDLE,
)
read_file = window_api.bind(kernel, "ReadFile", W.BOOL, W.HANDLE, W.LPVOID, W.DWORD, C.POINTER(W.DWORD), W.LPVOID)
INVALID_HANDLE_VALUE = W.HANDLE(-1).value


class VideoData(C.Structure):
    _fields_ = (("data", P * 8), ("linesize", U * 8), ("timestamp", C.c_uint64))


class ModulePath(C.Structure):
    _fields_ = (("binary", S), ("data", S))


class ModuleInfo(C.Structure):
    _fields_ = (("path_info", ModulePath), ("type", C.c_int), ("name", S))


class ModuleFailures(C.Structure):
    _fields_ = (("failed_modules", P), ("count", C.c_size_t))


RawVideoCallback = C.CFUNCTYPE(None, P, C.POINTER(VideoData))


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def read_manifest_bytes(path):
    # Read through delete sharing while the producer retains its own handle.
    handle = open_file(str(path), 0x80000000, 7, None, 3, 0x80, None)
    if handle == INVALID_HANDLE_VALUE:
        return None
    try:
        payload = C.create_string_buffer(512)
        count = W.DWORD()
        if read_file(handle, payload, len(payload), C.byref(count), None) and 0 < count.value < len(payload):
            raw = payload.raw[:count.value]
            if raw.endswith(b"\n") and raw.count(b"\n") == 5 and raw.startswith(b"vn-shared-texture 1\n"):
                return raw
        return None
    finally:
        window_api.close_handle(handle)


class PixelProbe:
    def __init__(self):
        self.guard = threading.Lock()
        self.frames = 0
        self.matches = 0
        self.sequence = []
        self.blank_run = 0
        self.bad_nonblank = 0
        self.nonopaque_nonblank = 0
        self.last_nonblank = None
        self.callback = RawVideoCallback(self.video)

    def video(self, _, pointer):
        frame = pointer.contents
        if not frame.data[0] or frame.linesize[0] < WIDTH * 4:
            return
        colors = []
        opaque = True
        for x, y in POINTS:
            ptr = frame.data[0] + frame.linesize[0] * y + x * 4
            bgra = C.string_at(ptr, 4)
            colors.append(int.from_bytes(bgra[:3][::-1], "little"))
            opaque = opaque and bgra[3] == 255
        seed = colors[0]
        black = all(color == 0 for color in colors)
        known_seed = seed == 0x125f3a or (
            seed > 0x36e579 and (seed - 0x36e579) % 3271 == 0
        )
        exact = known_seed and all(
            color == ((x * 19349663 ^ y * 83492791 ^ seed) & 0xFFFFFF)
            for (x, y), color in zip(POINTS, colors)
        )
        with self.guard:
            self.frames += 1
            if black:
                self.blank_run += 1
            else:
                self.blank_run = 0
                self.last_nonblank = colors[:4]
                if not opaque:
                    self.nonopaque_nonblank += 1
                if exact:
                    self.matches += 1
                    if not self.sequence or self.sequence[-1] != seed:
                        self.sequence.append(seed)
                else:
                    self.bad_nonblank += 1

    def snapshot(self):
        with self.guard:
            return {
                "frames": self.frames,
                "bit_exact_frames": self.matches,
                "distinct_fixture_patterns": len(set(self.sequence)),
                "pattern_seeds": self.sequence[:20],
                "blank_run": self.blank_run,
                "invalid_nonblack_frames": self.bad_nonblank,
                "nonopaque_nonblack_frames": self.nonopaque_nonblank,
                "last_nonblack_rgb24": self.last_nonblank,
            }


def start_libobs(obs, work, adapter, width=WIDTH, height=HEIGHT):
    version = obs.call("obs_get_version_string", S, ())
    require(version and version.decode().startswith("33.0.3"), "expected OBS Studio 33.0.3")
    require(
        obs.call("obs_startup", C.c_bool, (S, S, P), b"en-US", utf8(work / "obs-config"), None),
        "obs_startup failed",
    )
    obs.initialized = True
    obs.call("obs_add_data_path", None, (S,), utf8(obs.runtime / "data/libobs"))
    # VIDEO_FORMAT_BGRA, sRGB, full range, unit scale. No codec runs here.
    video = VideoInfo(b"libobs-d3d11", 30, 1, width, height, width, height, 7, adapter, False, 3, 2, 1)
    result = obs.call("obs_reset_video", C.c_int, (C.POINTER(VideoInfo),), C.byref(video))
    require(result == 0, f"obs_reset_video error {result}")
    return version.decode()


def open_module(obs, module_path, work):
    module = P()
    data = work / "module-data"
    data.mkdir()
    status = obs.call("obs_open_module", C.c_int, (C.POINTER(P), S, S),
                      C.byref(module), utf8(module_path), utf8(data))
    require(status == 0 and module.value, f"opening the lab module failed: {status}")
    require(obs.call("obs_init_module", C.c_bool, (P,), module), "initializing the lab module failed")


def open_portable_module(obs, module_path):
    plugins = obs.runtime / "plugins"
    module_dir = plugins / "vn-shared-texture-lab"
    require(module_path == module_dir / "vn-shared-texture-lab.dll", "unexpected portable module path")
    require(list(plugins.iterdir()) == [module_dir], "portable discovery uses the isolated lab plugin directory")
    # Exactly the two Windows frontend portable search strings at OBS 33.0.3.
    info = ModuleInfo(ModulePath(b"../../plugins/%module%", b"../../plugins/%module%/data"), 2, None)
    failures = ModuleFailures()
    obs.call("obs_load_plugins", None, (C.POINTER(ModuleInfo), C.POINTER(ModuleFailures)),
             C.byref(info), C.byref(failures))
    try:
        require(failures.count == 0, f"portable plugin loader reported {failures.count} failure(s)")
        require(obs.call("obs_get_module", P, (S,), b"vn-shared-texture-lab"), "portable module was not discovered")
    finally:
        obs.call("obs_module_failure_info_free", None, (C.POINTER(ModuleFailures),), C.byref(failures))


def run(obs, module, producer, work, args, report):
    adapter, zero_alpha, record = args.adapter, args.zero_alpha, args.record
    if record:
        (work / "obs-config").mkdir()
        report["encoded_dimensions"] = obs.start(work / "obs-config", WIDTH, HEIGHT, adapter)
        report["obs_version"] = obs.call("obs_get_version_string", S, ()).decode()
    else:
        report["obs_version"] = start_libobs(obs, work, adapter)
    if args.portable_layout:
        open_portable_module(obs, module)
        report["module_loader"] = "relative OBS portable plugin discovery"
    else:
        open_module(obs, module, work)
        report["module_loader"] = "exact direct path"
    report["modules"] = ["vn-shared-texture-lab"]
    manifest = work / "texture-manifest.txt"
    fixture_mode = "--fixture-export-zero-alpha" if zero_alpha else "--fixture-export"
    report["fixture_alpha"] = 0 if zero_alpha else 255
    with ExitStack() as cleanup:
        with (work / "producer.log").open("wb") as log:
            fixture = subprocess.Popen(
                [str(producer), fixture_mode, str(manifest)],
                cwd=work, stdout=log, stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW,
            )

        def stop_fixture():
            if fixture.poll() is None:
                fixture.terminate()
            fixture.wait(timeout=5)

        cleanup.callback(stop_fixture)
        published = wait_for(lambda: read_manifest_bytes(manifest), 5, "producer manifest")
        configured = manifest
        if args.exercise_expiry:
            configured = work / "test-copy.vns"
            configured.write_bytes(published)
        data = obs.data(cleanup, {"manifest_path": configured})
        source = obs.call("obs_source_create", P, (S, S, P, P), SOURCE_ID, b"native shared fixture", data, None)
        require(source, "creating lab OBS input source failed")
        cleanup.callback(obs.call, "obs_source_release", None, (P,), source)
        obs.call("obs_set_output_source", None, (U, P), 0, source)
        cleanup.callback(obs.call, "obs_set_output_source", None, (U, P), 0, None)

        def dimensions():
            return (obs.call("obs_source_get_width", U, (P,), source),
                    obs.call("obs_source_get_height", U, (P,), source))

        wait_for(lambda: dimensions() == (WIDTH, HEIGHT), 5, "lab source dimensions")
        report["connected_dimensions"] = dimensions()
        if record:
            encode_local(obs, cleanup, work / "shared-obs.mp4", report)
            return

        pixels = PixelProbe()
        obs.call("obs_add_raw_video_callback", None, (P, RawVideoCallback, P), None, pixels.callback, None)
        cleanup.callback(obs.call, "obs_remove_raw_video_callback", None,
                         (RawVideoCallback, P), pixels.callback, None)
        try:
            if args.expect_no_share:
                wait_for(lambda: pixels.snapshot()["frames"] >= 10, 6, "ten OBS frames on the other adapter")
                result = pixels.snapshot()
                require(result["blank_run"] == result["frames"], "OBS drew pixels on the wrong adapter")
                report["adapter_mismatch_rejected"] = True
                return
            wait_for(lambda: pixels.snapshot()["distinct_fixture_patterns"] >= 4, 6, "four bit-exact OBS frames")
            report["before_exit"] = pixels.snapshot()
            require(report["before_exit"]["invalid_nonblack_frames"] == 0, "OBS output has invalid nonblack data")
            require(report["before_exit"]["nonopaque_nonblack_frames"] == 0, "OBS draw did not output opaque pixels")
            if args.exercise_expiry:
                configured.write_bytes(b"")
                start = time.monotonic()
                wait_for(lambda: dimensions() == (0, 0), 2, "expired copied manifest")
                wait_for(lambda: pixels.snapshot()["blank_run"] >= 3, 2, "blank frame while producer still runs")
                require(fixture.poll() is None, "producer stopped before copied manifest expired")
                report["stale_manifest_clear_ms"] = round((time.monotonic() - start) * 1000)
                previous = pixels.snapshot()["distinct_fixture_patterns"]
                configured.write_bytes(published)
                wait_for(lambda: pixels.snapshot()["distinct_fixture_patterns"] > previous, 3, "reconnected producer frames")
                report["recovered_after_manifest_restore"] = True
            stop_fixture()
            start = time.monotonic()
            wait_for(lambda: dimensions() == (0, 0), 2, "source dimensions to clear")
            wait_for(lambda: pixels.snapshot()["blank_run"] >= 3, 2, "OBS pixels to clear")
            report["after_exit"] = pixels.snapshot()
            report["clear_observed_ms"] = round((time.monotonic() - start) * 1000)
            report["producer_manifest_removed"] = not manifest.exists()
            require(report["producer_manifest_removed"], "delete-on-close producer manifest remains")
        finally:
            report.setdefault("pixel_probe", pixels.snapshot())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--obs-runtime", type=Path, required=True)
    parser.add_argument("--module", type=Path, required=True)
    parser.add_argument("--producer", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--adapter", type=int, default=0)
    parser.add_argument("--zero-alpha", action="store_true")
    parser.add_argument("--portable-layout", action="store_true", help="use the OBS portable plugin discovery path")
    output = parser.add_mutually_exclusive_group()
    output.add_argument("--record", action="store_true", help="write a local H.264 MP4 instead of reading raw pixels")
    output.add_argument("--expect-no-share", action="store_true", help="verify blank output on a different adapter")
    output.add_argument("--exercise-expiry", action="store_true", help="empty and restore a test-owned manifest copy")
    args = parser.parse_args()
    args.obs_runtime = args.obs_runtime.resolve(strict=True)
    args.module = args.module.resolve(strict=True)
    args.producer = args.producer.resolve(strict=True)
    args.work = args.work.resolve()
    for path in (args.obs_runtime, args.module, args.producer, args.work):
        require(path.drive.casefold() == "e:", "fixture artifacts and runtime must be on E:")
    require(args.module.name == "vn-shared-texture-lab.dll", "expected the project lab module")
    require(args.producer.name == "SharedTextureCheck.exe", "expected the project shared texture fixture")
    with (args.obs_runtime / "bin/64bit/obs.dll").open("rb") as runtime:
        require(hashlib.file_digest(runtime, "sha256").hexdigest() == OBS_SHA256, "unexpected libobs DLL")
    args.work.mkdir(parents=True, exist_ok=False)

    mode = "local H.264 recording" if args.record else "raw pixel pipeline"
    report = {"status": "fail", "test": f"OBS shared input {mode}", "network_started": False}
    obs = Obs(args.obs_runtime)
    try:
        run(obs, args.module, args.producer, args.work, args, report)
        report["status"] = "pass"
    except Exception as error:
        report["error"] = str(error)
    finally:
        obs.release()
        (args.work / "result.json").write_text(json.dumps(report, indent=2), encoding="utf-8")
        print(json.dumps(report, indent=2))
    return report["status"] != "pass"


if __name__ == "__main__":
    sys.exit(main())
