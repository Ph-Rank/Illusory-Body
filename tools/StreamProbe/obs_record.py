"""Record the verified VN fixture preview with portable OBS modules."""

import argparse
from contextlib import ExitStack
import ctypes as C
import ctypes.wintypes as W
from pathlib import Path
import json
import os
import time

import stream_probe as probe


P = C.c_void_p
S = C.c_char_p
U = C.c_uint32
set_process_dpi = probe.bind(probe.user32, "SetProcessDpiAwarenessContext", W.BOOL, W.HANDLE)
get_thread_dpi = probe.bind(probe.user32, "GetThreadDpiAwarenessContext", W.HANDLE)
get_awareness = probe.bind(probe.user32, "GetAwarenessFromDpiAwarenessContext", C.c_int, W.HANDLE)


class VideoInfo(C.Structure):
    # libobs public obs_video_info ABI, verified for OBS Studio 33.0.3.
    _fields_ = (
        ("graphics_module", S), ("fps_num", U), ("fps_den", U),
        ("base_width", U), ("base_height", U), ("output_width", U), ("output_height", U),
        ("format", C.c_int), ("adapter", U), ("gpu_conversion", C.c_bool),
        ("colorspace", C.c_int), ("range", C.c_int), ("scale_type", C.c_int),
    )


class AudioInfo(C.Structure):
    _fields_ = (("rate", U), ("speakers", C.c_int))


class Obs:
    def __init__(self, runtime):
        self.runtime = runtime
        self.bin = runtime / "bin/64bit"
        # Change DLL search location only for this dedicated test subprocess.
        self.dll_directory = os.add_dll_directory(str(self.bin))
        os.chdir(self.bin)
        self.library = C.CDLL(str(self.bin / "obs.dll"))
        self.initialized = False

    def call(self, name, result, types, *args):
        method = getattr(self.library, name)
        method.restype = result
        method.argtypes = types
        return method(*args)

    def start(self, config, width, height, adapter=0):
        version = self.call("obs_get_version_string", S, ())
        probe.require(version and version.decode().startswith("33.0.3"), f"unexpected OBS runtime {version!r}")
        success = self.call("obs_startup", C.c_bool, (S, S, P), b"en-US", utf8(config), None)
        probe.require(success, "obs_startup failed")
        self.initialized = True
        data = self.runtime / "data/libobs"
        self.call("obs_add_data_path", None, (S,), utf8(data))
        output_width = min(1280, width // 2 * 2)
        output_height = ((output_width * height // width) // 2) * 2
        # NV12, Rec. 709, partial range, bicubic output downscale.
        value = VideoInfo(b"libobs-d3d11", 15, 1, width, height, output_width, output_height, 2, adapter, True, 2, 1, 2)
        status = self.call("obs_reset_video", C.c_int, (C.POINTER(VideoInfo),), C.byref(value))
        probe.require(status == 0, f"obs_reset_video error {status}")
        # No audio input modules are loaded. The muxer receives a silent audio
        # mix from the initialized track rather than a desktop or microphone.
        audio = AudioInfo(48000, 2)
        probe.require(
            self.call("obs_reset_audio", C.c_bool, (C.POINTER(AudioInfo),), C.byref(audio)),
            "initialize silent audio mixer",
        )
        return output_width, output_height

    def module(self, name, binary=None):
        folder = self.runtime / "core" / name
        if binary is None:
            binary = folder / f"{name}.dll"
        module = P()
        status = self.call(
            "obs_open_module", C.c_int, (C.POINTER(P), S, S),
            C.byref(module), utf8(binary), utf8(folder / "data"),
        )
        probe.require(status == 0 and module.value, f"could not open OBS module {name}, status {status}")
        probe.require(self.call("obs_init_module", C.c_bool, (P,), module), f"could not initialize {name}")

    def data(self, stack, values):
        result = self.call("obs_data_create", P, ())
        probe.require(result is not None, "obs_data_create failed")
        stack.callback(self.call, "obs_data_release", None, (P,), result)
        for key, value in values.items():
            if isinstance(value, bool):
                self.call("obs_data_set_bool", None, (P, S, C.c_bool), result, utf8(key), value)
            elif isinstance(value, int):
                self.call("obs_data_set_int", None, (P, S, C.c_int64), result, utf8(key), value)
            else:
                self.call("obs_data_set_string", None, (P, S, S), result, utf8(key), utf8(value))
        return result

    def release(self):
        if self.initialized:
            self.call("obs_shutdown", None, ())
        self.dll_directory.close()


def utf8(value):
    return str(value).encode("utf-8")


def wait_for(predicate, seconds, label):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        value = predicate()
        if value:
            return value
        time.sleep(0.05)
    raise RuntimeError(f"timed out waiting for {label}")


def record(obs, scaler, work, file, report):
    left, top, right, bottom = probe.client_bounds(scaler)
    width, height = right - left, bottom - top
    out_width, out_height = obs.start(work / "obs-config", width, height)
    # No streaming or discovery modules are opened by this harness.
    obs.module("win-capture")
    report["modules"] = ["win-capture"]
    with ExitStack() as stack:
        settings = obs.data(stack, {
            "window": f"{probe.SCALING_TITLE}:{probe.SCALING_CLASS}:VnUpscaler.exe",
            "priority": 1, "method": 2, "cursor": False, "client_area": True,
        })
        source = obs.call("obs_source_create", P, (S, S, P, P), b"window_capture", b"original fixture preview", settings, None)
        probe.require(source, "create OBS Windows Graphics Capture source")
        stack.callback(obs.call, "obs_source_release", None, (P,), source)
        obs.call("obs_set_output_source", None, (U, P), 0, source)
        stack.callback(obs.call, "obs_set_output_source", None, (U, P), 0, None)

        def populated_source():
            w = obs.call("obs_source_get_width", U, (P,), source)
            h = obs.call("obs_source_get_height", U, (P,), source)
            return (w, h) if w and h else None

        captured = wait_for(populated_source, 6, "OBS WGC source dimensions")
        report["captured_window_dimensions"] = captured
        probe.require(abs(captured[0] - width) <= 8 and abs(captured[1] - height) <= 8,
                      f"unexpected OBS capture size {captured} for client dimensions {(width, height)}")
        report["encoded_dimensions"] = (out_width, out_height)
        report["cursor_captured"] = False
        encode_local(obs, stack, file, report)


ENCODERS = {
    "x264": ("obs-x264", b"obs_x264", "h264"),
    "nvenc-h264": ("obs-nvenc", b"obs_nvenc_h264_soft", "h264"),
    "nvenc-h264-texture": ("obs-nvenc", b"obs_nvenc_h264_tex", "h264"),
    "nvenc-h265": ("obs-nvenc", b"obs_nvenc_hevc_soft", "hevc"),
    "nvenc-h265-texture": ("obs-nvenc", b"obs_nvenc_hevc_tex", "hevc"),
    "nvenc-av1": ("obs-nvenc", b"obs_nvenc_av1_soft", "av1"),
    "nvenc-av1-texture": ("obs-nvenc", b"obs_nvenc_av1_tex", "av1"),
}


class EncoderRegion(C.Structure):
    _fields_ = (("top", U), ("bottom", U), ("left", U), ("right", U), ("priority", C.c_float))


def encode_local(obs, stack, file, report, encoder="x264", frame_target=30, overrides=None, region=None,
                 encoder_module=None):
    module, encoder_id, codec = ENCODERS[encoder]
    if encoder == "x264":
        settings = {"bitrate": 2800, "preset": "ultrafast", "keyint_sec": 1}
    else:
        settings = {"rate_control": "CBR", "bitrate": 2800, "preset": "p1", "tune": "ull", "keyint_sec": 1,
                    "bf": 0, "lookahead": False, "adaptive_quantization": False, "multipass": "disabled"}
    settings.update(overrides or {})
    modules = (module, "obs-ffmpeg", "obs-outputs")
    for name in modules:
        obs.module(name, encoder_module if name == module else None)
    report.setdefault("modules", []).extend(modules)
    video_options = obs.data(stack, settings)
    video_encoder = obs.call("obs_video_encoder_create", P, (S, S, P, P), encoder_id, b"probe video", video_options, None)
    probe.require(video_encoder, f"create OBS {codec} encoder")
    stack.callback(obs.call, "obs_encoder_release", None, (P,), video_encoder)
    report["requested_encoder"] = encoder_id.decode("ascii")
    obs.call("obs_encoder_set_video", None, (P, P), video_encoder, obs.call("obs_get_video", P, ()))
    if region is not None:
        left, top, right, bottom, priority = region
        edges = EncoderRegion(top, bottom, left, right, priority)
        present = obs.call("obs_encoder_add_roi", C.c_bool, (P, C.POINTER(EncoderRegion)), video_encoder, C.byref(edges))
        probe.require(present, "The encoder rejected the dialogue rectangle")
        report["roi_ltrb_priority"] = region
    report["encoder_settings"] = settings

    audio_options = obs.data(stack, {"bitrate": 64})
    audio_encoder = obs.call(
        "obs_audio_encoder_create", P, (S, S, P, C.c_size_t, P),
        b"ffmpeg_aac", b"silent probe audio", audio_options, 0, None,
    )
    probe.require(audio_encoder, "create OBS AAC encoder for silent mix")
    stack.callback(obs.call, "obs_encoder_release", None, (P,), audio_encoder)
    obs.call("obs_encoder_set_audio", None, (P, P), audio_encoder, obs.call("obs_get_audio", P, ()))

    output_options = obs.data(stack, {"path": file, "allow_overwrite": False, "split_file": False})
    output = obs.call("obs_output_create", P, (S, S, P, P), b"mp4_output", b"bounded local recording", output_options, None)
    probe.require(output, "create OBS Hybrid MP4 output")
    stack.callback(obs.call, "obs_output_release", None, (P,), output)
    obs.call("obs_output_set_video_encoder", None, (P, P), output, video_encoder)
    obs.call("obs_output_set_audio_encoder", None, (P, P, C.c_size_t), output, audio_encoder, 0)

    def active():
        return obs.call("obs_output_active", C.c_bool, (P,), output)

    def total_frames():
        return obs.call("obs_output_get_total_frames", C.c_int, (P,), output)

    started = obs.call("obs_output_start", C.c_bool, (P,), output)
    probe.require(started, "OBS output could not start")
    try:
        wait_for(lambda: total_frames() >= frame_target, 10, f"at least {frame_target} recorded frames")
    finally:
        obs.call("obs_output_stop", None, (P,), output)
        wait_for(lambda: not active(), 4, "OBS recording finalization")
    report["encoded_frames"] = total_frames()
    # libobs returns orig_info.id even if its NVENC module internally reroutes a texture encoder.
    report["registered_encoder_id"] = obs.call("obs_encoder_get_id", S, (P,), video_encoder).decode("ascii")

    probe.require(file.exists() and file.stat().st_size >= 2000, "OBS produced no playable-sized MP4")
    report["file"] = str(file)
    report["bytes"] = file.stat().st_size


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", required=True)
    parser.add_argument("--scaler-exe", required=True)
    parser.add_argument("--fixture-exe", required=True)
    parser.add_argument("--report", required=True)
    args = parser.parse_args()
    output = probe.drive_e_path(args.report, existing=False)
    report = {"status": "failed", "test": "portable libobs WGC recording, local file only"}
    obs = None
    with output.open("x", encoding="utf-8") as stream:
        try:
            # OBS creates its own graphics thread, so a process-wide
            # per-monitor context is required to avoid half-size WGC at 200%.
            if not set_process_dpi(W.HANDLE(-4)):
                probe.require(get_awareness(get_thread_dpi()) == 2,
                              "OBS subprocess could not enter per-monitor DPI mode")
            scaler = probe.locate_scaler(probe.drive_e_path(args.scaler_exe, existing=True))
            fixture_path = probe.drive_e_path(args.fixture_exe, existing=True)
            fixture = probe.get_property(scaler, "Magpie.SrcHWND")
            probe.require(
                fixture and probe.window_string(probe.get_class, fixture) == probe.FIXTURE_CLASS
                and probe.window_image(fixture).samefile(fixture_path)
                and probe.window_string(probe.get_title, fixture) in probe.FIXTURE_TITLES,
                "scaler must show the exact original fixture",
            )
            recording = output.with_name("fixture-obs.mp4")
            probe.require(not recording.exists(), "recording already exists")
            runtime = probe.drive_e_path(args.runtime, existing=True)
            (output.parent / "obs-config").mkdir(exist_ok=False)
            obs = Obs(runtime)
            record(obs, scaler, output.parent, recording, report)
            report["status"] = "pass"
        except (RuntimeError, OSError, AttributeError, ValueError) as error:
            report["error"] = str(error)
        finally:
            stream.write(json.dumps(report, ensure_ascii=False, indent=2) + "\n")
            stream.flush()
            if obs:
                obs.release()
    return 0 if report["status"] == "pass" else 1


if __name__ == "__main__":
    raise SystemExit(main())
