"""Record an original detached GPU source using only the pinned portable OBS modules."""

import argparse
from contextlib import ExitStack
import ctypes.wintypes as W
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from verify_native_scaler import manifest_metadata, preview_windows, windows
from verify_shared_source import OBS_SHA256, SOURCE_ID, open_module, require

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "StreamProbe"))
from attach_probe import launch_fixture
from obs_record import ENCODERS, Obs, P, S, U, encode_local, get_awareness, get_thread_dpi, set_process_dpi


def exact_adapter(reader, metadata, root):
    details = subprocess.run([str(reader), "--adapters"], cwd=root, capture_output=True, timeout=5, check=True)
    adapters = json.loads(details.stdout)["adapters"]
    matches = [item for item in adapters if (item["low_luid"], item["high_luid"]) == metadata["luid"]]
    require(len(matches) == 1 and not matches[0]["software"], "Need one matching hardware DXGI adapter")
    return matches[0]


def record(obs, module, manifest, root, adapter, meta, encoder, report, encoder_module=None):
    config = root / "obs-config"
    config.mkdir()
    dims = obs.start(config, meta["width"], meta["height"], adapter["index"])
    report["encoded_dimensions"] = dims
    report["source_dimensions"] = (meta["width"], meta["height"])
    open_module(obs, module, root)
    with ExitStack() as cleanup:
        data = obs.data(cleanup, {"manifest_path": manifest})
        source = obs.call("obs_source_create", P, (S, S, P, P), SOURCE_ID, b"owned detached texture", data, None)
        require(source, "OBS could not create the VN shared texture source")
        cleanup.callback(obs.call, "obs_source_release", None, (P,), source)
        obs.call("obs_set_output_source", None, (U, P), 0, source)
        cleanup.callback(obs.call, "obs_set_output_source", None, (U, P), 0, None)

        def matching_dimensions():
            size = (obs.call("obs_source_get_width", U, (P,), source),
                    obs.call("obs_source_get_height", U, (P,), source))
            return size == report["source_dimensions"]

        windows.wait_for(matching_dimensions, "OBS sharing from the selected graphics device")
        encode_local(obs, cleanup, root / f"{encoder}.mp4", report, encoder, frame_target=45,
                     encoder_module=encoder_module)


def decode(path, expected, codec):
    import av
    import numpy as np

    frames = colored = 0
    digests = set()
    last_pts = None
    with av.open(str(path)) as video:
        stream = video.streams.video[0]
        decoder = stream.codec_context.codec
        require(decoder.canonical_name == codec, f"The short recording used {decoder.canonical_name}, expected {codec}")
        require((stream.width, stream.height) == expected, "The decoded clip has an unexpected frame size")
        for frame in video.decode(stream):
            if last_pts is not None:
                require(frame.pts > last_pts, "The recording has non-monotonic presentation timestamps")
            last_pts = frame.pts
            rgb = frame.to_ndarray(format="rgb24")
            points = rgb[::max(1, stream.height // 16), ::max(1, stream.width // 16)]
            if np.count_nonzero(np.ptp(points.astype(np.int16), axis=2) > 12) >= 20:
                colored += 1
                digests.add(hashlib.sha256(points.tobytes()).hexdigest())
            frames += 1
    require(frames >= 40 and colored >= 36 and len(digests) >= 5,
            "The decoded video does not contain enough changing original source pictures")
    with path.open("rb") as file:
        digest = hashlib.file_digest(file, "sha256").hexdigest()
    return {"codec": codec, "decoder": decoder.name, "frames": frames, "colored": colored,
            "distinct_sampled_pictures": len(digests),
            "pyav": av.__version__, "sha256": digest}


def run(args, root, report):
    candidate = windows.artifact(args.scaler, "VnUpscaler.exe")
    fixture_image = windows.artifact(args.fixture, "VnEngineFixture.exe")
    reader = windows.artifact(args.inventory, "SharedTextureCheck.exe")
    module = windows.artifact(args.module, "vn-shared-texture-lab.dll")
    runtime = Path(args.obs_runtime).resolve(strict=True)
    require(runtime.drive.casefold() == "e:", "OBS must be staged on E")
    with (runtime / "bin/64bit/obs.dll").open("rb") as core:
        require(hashlib.file_digest(core, "sha256").hexdigest() == OBS_SHA256, "Unexpected portable OBS core")
    module_name, _, codec = ENCODERS[args.encoder]
    encoder_module = windows.artifact(args.encoder_module, "obs-nvenc.dll") if args.encoder_module else None
    if encoder_module:
        receipt = json.loads((encoder_module.parent / "build.json").read_text(encoding="utf-8"))
        require(receipt["core_sha256"] == OBS_SHA256 and receipt["dll_sha256"] == hashlib.sha256(encoder_module.read_bytes()).hexdigest(),
                "The isolated encoder module disagrees with its build receipt")
    binary = encoder_module or runtime / "core" / module_name / (module_name + ".dll")
    with binary.open("rb") as hardware:
        report["encoder_module_sha256"] = hashlib.file_digest(hardware, "sha256").hexdigest()
    report["scaler_sha256"] = hashlib.sha256(candidate.read_bytes()).hexdigest()
    report["module_sha256"] = hashlib.sha256(module.read_bytes()).hexdigest()
    if not set_process_dpi(W.HANDLE(-4)):
        require(get_awareness(get_thread_dpi()) == 2, "the OBS lab needs physical pixel coordinates")
    require(not windows.find_window(windows.CONTROL_CLASS, None), "The native scaler is already running")
    foreground = windows.foreground_window()
    require(foreground, "Need a separate foreground window to observe nonactivation")
    source = event = native = controller = obs = None
    manifest = root / "encoder.vns"
    try:
        app = root / "candidate"
        app.mkdir()
        shutil.copytree(candidate.parent / "effects", app / "effects")
        image = Path(shutil.copyfile(candidate, app / candidate.name))
        source, event = launch_fixture(fixture_image, root, root / "original.jsonl", 260, activate=False, duration=30)
        gpu = ("--gpu-luid", args.gpu_luid) if args.gpu_luid else ("--gpu", "high-performance")
        native = subprocess.Popen([str(image), "--window", str(event["hwnd"]), "--wgc", "--lanczos",
                                   "--render-only", "1600x1080", "--share-texture", str(manifest), *gpu],
                                  cwd=app, creationflags=windows.CREATE_NO_WINDOW)

        def own_controller():
            found = windows.find_window(windows.CONTROL_CLASS, None)
            return found if found and windows.window_pid(found) == native.pid else None

        controller = windows.wait_for(own_controller, "detached scaler control")
        metadata = windows.wait_for(lambda: manifest_metadata(manifest), "exact scaler shared texture", 16)
        require(metadata["producer_pid"] == native.pid, "Manifest PID is not the owned native scaler")
        adapter = exact_adapter(reader, metadata, root)
        require(adapter["vendor"] == 0x10DE, "The study holds NVIDIA adapter constant for both encoders")
        if args.gpu_luid:
            require(tuple(map(int, args.gpu_luid.split(","))) == metadata["luid"],
                    "The scaler published on a different adapter than requested")
        report["adapter"] = adapter
        require(windows.post_message(event["hwnd"], windows.WM_KEYDOWN, 0x71, 0), "could not animate the original test scene")
        obs = Obs(runtime)
        record(obs, module, manifest, root, adapter, metadata, args.encoder, report, encoder_module)
        require(not preview_windows(native.pid) and windows.foreground_window() == foreground,
                "The encode path displayed an interactive scaler or changed foreground")
    finally:
        if obs is not None:
            obs.release()
        windows.close_ours(controller, native)
        windows.close_ours(event["hwnd"] if event else None, source)
    require(not manifest.exists(), "The shared texture manifest remained after the owned scaler exited")
    report["decoded"] = decode(Path(report["file"]), report["encoded_dimensions"], codec)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for flag in ("scaler", "fixture", "inventory", "module", "obs-runtime"):
        parser.add_argument(f"--{flag}", required=True)
    parser.add_argument("--encoder", choices=tuple(ENCODERS), required=True)
    parser.add_argument("--gpu-luid", help="exact runtime DXGI adapter LUID as decimal low,high")
    parser.add_argument("--encoder-module", help="only for a built E-drive NVENC texture module and its build receipt")
    args = parser.parse_args()
    if args.encoder_module and not args.encoder.endswith("-texture"):
        parser.error("Isolated encoder modules are accepted only with a texture encoder")
    root = Path(tempfile.mkdtemp(prefix=f"detached-encode-{args.encoder}-", dir=windows.PROJECT_ROOT / "work"))
    print(root, flush=True)
    report = {"status": "failed", "encoder": args.encoder, "file_scope": "local MP4"}
    try:
        run(args, root, report)
        report["status"] = "pass"
    except (OSError, RuntimeError, ValueError, ImportError, KeyError, subprocess.SubprocessError) as error:
        report["error"] = str(error)
    finally:
        (root / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(json.dumps({"status": report["status"], "error": report.get("error")}))
    return int(report["status"] != "pass")


if __name__ == "__main__":
    raise SystemExit(main())
