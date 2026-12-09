"""Launch, replay against, and close only the project's original test windows."""

import argparse
import ctypes as C
import ctypes.wintypes as W
import json
import msvcrt
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time


PROJECT_ROOT = Path(__file__).resolve().parents[2]
POINTER_PROBE = Path(__file__).with_name("stream_probe.py")
SNAPSHOT_PROBE = Path(__file__).with_name("snapshot_probe.py")
OBS_PROBE = Path(__file__).with_name("obs_record.py")
CLOSE = 0x0010
CREATE_NO_WINDOW = 0x08000000
SCALER_CLASS = "VN_Upscaler_Scaling"
CONTROL_CLASS = "VN_Upscaler_Control"
TITLE = "VN Upscaler"
WM_HOTKEY = 0x0312
WM_KEYDOWN = 0x0100
COMPARISON_HOTKEY_ID = 203

user32 = C.WinDLL("user32", use_last_error=True)
create_file = C.WinDLL("kernel32", use_last_error=True).CreateFileW
create_file.argtypes = (W.LPCWSTR, W.DWORD, W.DWORD, C.c_void_p, W.DWORD, W.DWORD, W.HANDLE)
create_file.restype = W.HANDLE


def bind(name, result, *arguments):
    entry = getattr(user32, name)
    entry.restype = result
    entry.argtypes = list(arguments)
    return entry


find_window = bind("FindWindowW", W.HWND, W.LPCWSTR, W.LPCWSTR)
foreground_window = bind("GetForegroundWindow", W.HWND)
is_visible = bind("IsWindowVisible", W.BOOL, W.HWND)
get_property = bind("GetPropW", W.HANDLE, W.HWND, W.LPCWSTR)
get_pid = bind("GetWindowThreadProcessId", W.DWORD, W.HWND, C.POINTER(W.DWORD))
post_message = bind("PostMessageW", W.BOOL, W.HWND, W.UINT, W.WPARAM, W.LPARAM)
physical_cursor = bind("GetPhysicalCursorPos", W.BOOL, C.POINTER(W.POINT))
set_thread_dpi = bind("SetThreadDpiAwarenessContext", W.HANDLE, W.HANDLE)
get_window_rect = bind("GetWindowRect", W.BOOL, W.HWND, C.POINTER(W.RECT))
set_window_pos = bind("SetWindowPos", W.BOOL, W.HWND, W.HWND, C.c_int, C.c_int, C.c_int, C.c_int, W.UINT)


def wait_for(predicate, label, seconds=6):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        result = predicate()
        if result:
            return result
        time.sleep(0.06)
    raise RuntimeError(f"timeout waiting for {label}")


def ready_event(logfile, pid, ignore_windows=()):
    if logfile.is_file():
        for raw in logfile.read_bytes().splitlines():
            try:
                row = json.loads(raw)
            except ValueError:
                continue  # Writer may still be appending the final line.
            if row["event"] == "ready" and row["pid"] == pid and row["hwnd"] not in ignore_windows:
                return row
    return None


def window_pid(hwnd):
    pid = W.DWORD()
    if hwnd:
        get_pid(hwnd, C.byref(pid))
    return pid.value


def visible_scaler(source, pid):
    hwnd = find_window(SCALER_CLASS, TITLE)
    if (
        hwnd and window_pid(hwnd) == pid and is_visible(hwnd)
        and get_property(hwnd, "Magpie.SrcHWND") == source
    ):
        return hwnd
    return None


def close_ours(hwnd, process):
    if process is None or process.poll() is not None:
        return
    if hwnd and window_pid(hwnd) == process.pid:
        post_message(hwnd, CLOSE, 0, 0)
    try:
        process.wait(timeout=3)
    except subprocess.TimeoutExpired:
        process.terminate()
        process.wait(timeout=3)


def artifact(raw, executable):
    path = Path(raw).resolve(strict=True)
    if path.drive.casefold() != "e:" or path.name.casefold() != executable.casefold() or not path.is_file():
        raise ValueError(f"Expected exact {executable} on E: {path}")
    if not path.is_relative_to(PROJECT_ROOT):
        raise ValueError(f"Test binaries must be inside this project: {path}")
    return path


def output_geometry(hwnd):
    return [C.c_ssize_t(get_property(hwnd, f"Magpie.Dest{side}") or 0).value
            for side in ("Left", "Top", "Right", "Bottom")]


def reserved_metadata(manifest):
    # The producer owns a delete-on-close file. Windows readers must share DELETE and WRITE.
    handle = create_file(str(manifest), 0x80000000, 7, None, 3, 0x80, None)
    if handle == C.c_void_p(-1).value:
        error = C.get_last_error()
        if error in (2, 3, 303):
            return b""
        raise C.WinError(error)
    with os.fdopen(msvcrt.open_osfhandle(handle, os.O_RDONLY | os.O_BINARY), "rb") as file:
        return file.read(512)


def manifest_metadata(manifest):
    contents = reserved_metadata(manifest)
    return contents if contents.startswith(b"vn-shared-texture 1\n") and contents.count(b"\n") == 5 else b""


def shared_frame(reader, manifest, hwnd, pid, sample_region=None, expected_black=False):
    command = [str(reader), "--read-manifest", str(manifest)]
    if sample_region:
        command.extend(sample_region.split(","))
    read = subprocess.run(command, cwd=manifest.parent, capture_output=True,
                          encoding="utf-8", errors="replace", timeout=12)
    if read.returncode:
        raise RuntimeError(f"Native shared frame read failed: {read.stderr}")
    image = json.loads(read.stdout)
    left, top, right, bottom = output_geometry(hwnd)
    if image["producer_pid"] != pid or image["width"] != right - left or image["height"] != bottom - top:
        raise RuntimeError("Shared content did not match the exact owner's displayed game geometry")
    if expected_black is True and image["nonblack_samples"]:
        raise RuntimeError("Expected the exact original fixture's sampled RGB to stay black")
    if expected_black is False and image["color_samples"] < 20:
        raise RuntimeError("The shared texture is missing the original fixture colors")
    return image


def verify_pending_frame(reader, manifest, hwnd, pid, source, capture_arguments):
    def preview_hash():
        result = subprocess.run(capture_arguments, cwd=manifest.parent, capture_output=True, check=True,
                                encoding="utf-8", errors="replace", timeout=10)
        return json.loads(result.stdout)["frame_rgb_hash"]

    def toggle():
        if not post_message(source, WM_KEYDOWN, 0x70, 1):
            raise RuntimeError("Could not switch the original fixture text while the consumer was disconnected")

    preview_a = preview_hash()
    toggle()
    preview_b = wait_for(lambda: value if (value := preview_hash()) != preview_a else None,
                         "the second static window frame before any texture read")
    first = shared_frame(reader, manifest, hwnd, pid)  # Oldest occupied mailbox slot.
    newest = shared_frame(reader, manifest, hwnd, pid)  # Pending frame, woken by the first reader.
    if first["generation"] != newest["generation"] or first["frame_rgb_hash"] == newest["frame_rgb_hash"]:
        raise RuntimeError("The second frame did not refresh the existing texture after a late reader")

    toggle()
    wait_for(lambda: preview_hash() == preview_a, "the original static window frame")
    restored = shared_frame(reader, manifest, hwnd, pid)
    if restored["generation"] != first["generation"] or restored["frame_rgb_hash"] != first["frame_rgb_hash"]:
        raise RuntimeError("The source's static frame did not restore the original shared RGB")
    return {"first": first, "newest": newest, "restored": restored, "wgc_rgb_hashes": [preview_a, preview_b]}


def verify_shared_resize(reader, manifest, hwnd, pid, previous):
    if not set_thread_dpi(W.HANDLE(-4)):
        raise RuntimeError("Could not use physical desktop geometry for the native resize test")
    current = W.RECT()
    if not get_window_rect(hwnd, C.byref(current)):
        raise RuntimeError("Could not inspect the scoped preview window")
    previous_rect = output_geometry(hwnd)
    width = (current.right - current.left) * 4 // 5
    height = (current.bottom - current.top) * 4 // 5
    flags = 0x0002 | 0x0004 | 0x0010  # SWP_NOMOVE, SWP_NOZORDER, SWP_NOACTIVATE
    if not set_window_pos(hwnd, None, 0, 0, width, height, flags):
        raise RuntimeError("Could not resize the scoped preview window")
    wait_for(lambda: output_geometry(hwnd) != previous_rect, "the resized destination geometry")
    resized = shared_frame(reader, manifest, hwnd, pid)
    old_size = (previous["width"], previous["height"])
    if resized["generation"] == previous["generation"] or (resized["width"], resized["height"]) == old_size:
        raise RuntimeError("The shared texture did not publish a new generation at the resized dimensions")
    return {"before_rect": previous_rect, "after_rect": output_geometry(hwnd), "frame": resized}


def compare_preview(capture_path, scaler_path, fixture_path, outdir, hwnd, control, source):
    reports = []
    output = outdir / "comparison.json"
    arguments = [str(capture_path), str(hwnd), str(scaler_path), str(fixture_path)]
    geometry = ("SrcLeft", "SrcTop", "SrcRight", "SrcBottom", "DestLeft", "DestTop", "DestRight", "DestBottom")

    def capture(phase, accept):
        def probe():
            run = subprocess.run(arguments, cwd=outdir, capture_output=True, encoding="utf-8",
                                 errors="replace", timeout=10, check=False)
            report = {"phase": phase, "returncode": run.returncode}
            reports.append(report)
            try:
                sample = json.loads(run.stdout)
                report["frame"] = sample
                if run.returncode == 0 and sample["status"] == "pass" and accept(sample["frame_rgb_hash"]):
                    return sample["frame_rgb_hash"]
            except (ValueError, KeyError):
                report.update(stdout=run.stdout, stderr=run.stderr)
            return None

        return wait_for(probe, phase)

    def toggle():
        if not post_message(control, WM_HOTKEY, COMPARISON_HOTKEY_ID, (0x77 << 16) | 5):
            raise RuntimeError("Could not direct the comparison hotkey message to the candidate")

    def location():
        point = W.POINT()
        if not physical_cursor(C.byref(point)):
            raise OSError("Could not sample the physical cursor")
        return [point.x, point.y]

    original = [get_property(hwnd, f"Magpie.{part}") for part in geometry]
    initial_cursor = location()
    summary = {"status": "failed", "samples": reports, "properties": original, "cursor": initial_cursor}
    try:
        first = capture("enhanced frame", lambda _: True)
        capture("enhanced frame unchanged", lambda value: value == first)
        toggle()
        linear = capture("bilinear changes RGB", lambda value: value != first)
        capture("bilinear frame unchanged", lambda value: value == linear)
        toggle()
        capture("returned to the exact enhanced RGB", lambda value: value == first)
        toggle()
        capture("returned to the exact bilinear RGB", lambda value: value == linear)
        if not post_message(source, WM_KEYDOWN, 0x70, 1):
            raise RuntimeError("Could not switch the fixture's original text layout")
        capture("new source frame during bilinear view", lambda value: value not in {first, linear})
        if original != [get_property(hwnd, f"Magpie.{part}") for part in geometry] or initial_cursor != location():
            raise RuntimeError("Comparison changed pointer location or mapped geometry")
        summary["status"] = "pass"
    finally:
        output.write_text(json.dumps(summary, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler", required=True, help="Exact E: project candidate VnUpscaler.exe")
    parser.add_argument("--fixture", default=PROJECT_ROOT / "work/fixtures/bin/VnEngineFixture.exe")
    parser.add_argument("--capture-probe", default=PROJECT_ROOT / "artifacts/stream-probe/OutputCapture.exe")
    parser.add_argument("--renderer", default="gdi", choices=("gdi", "d3d9", "d3d11"))
    parser.add_argument("--capture", default="wgc", choices=("wgc", "gdi"))
    parser.add_argument("--effect", default="lanczos",
                        choices=("lanczos", "stock", "bitmap-dialogue", "artcnn", "ravu-lite"))
    parser.add_argument("--sample-region", help="Use the exact normalized region for the shared RGB comparison")
    parser.add_argument("--settle-source", type=int, choices=range(1, 11), metavar="1–10",
                        help="Let the original fixture typewriter finish before starting capture")
    parser.add_argument("--blank-first", action="store_true",
                        help="Hold the original fixture black past the first-frame deadline")
    parser.add_argument("--gpu", choices=("auto", "min-power", "high-performance"))
    parser.add_argument("--max-fps", type=int, metavar="0–1000")
    parser.add_argument("--animate-for-rate", type=int, choices=range(1, 16), metavar="1–15",
                        help="Animate the original background for this many seconds and log backend metrics")
    parser.add_argument("--legacy-dpi", action="store_true")
    parser.add_argument("--poll-cursor", action="store_true", help="Demonstrate cursor polling divergence")
    parser.add_argument("--windowed", action="store_true")
    parser.add_argument("--fixture-position", nargs=2, type=int, metavar=("X", "Y"))
    parser.add_argument("--start-timeout", type=int, default=20)
    parser.add_argument("--route-only", action="store_true", help="Permit synthetic cases masked by other windows")
    parser.add_argument("--require-bars", action="store_true")
    parser.add_argument("--obs-runtime", help="Optional verified OBS Studio 33.0.3 portable folder on E:")
    parser.add_argument("--picker", action="store_true",
                        help="Also exercise the source snapshot and selection dialog")
    parser.add_argument("--suggest-crop", action="store_true",
                        help="Use the original letterboxed fixture and verify the crop picker B key")
    parser.add_argument("--comparison", action="store_true",
                        help="Check the bilinear comparison and exact return to the enhanced view")
    parser.add_argument("--shared-texture", action="store_true",
                        help="Read an exact native renderer frame through local D3D11 sharing")
    parser.add_argument("--shared-refresh", action="store_true",
                        help="Catch up to a stopped source after the independent consumer drains an old frame")
    parser.add_argument("--shared-resize", action="store_true",
                        help="Verify the scoped windowed output rotates the shared texture generation on resize")
    parser.add_argument("--shared-reader", default=PROJECT_ROOT / "artifacts/stream-probe/SharedTextureCheck.exe")
    parser.add_argument("--os-wheel", action="store_true",
                        help="Opt in to one Windows wheel event on the exact prepared fixture")
    args = parser.parse_args()
    if args.shared_resize and not args.windowed:
        parser.error("--shared-resize requires --windowed")
    if (args.shared_resize or args.shared_refresh or args.sample_region or args.blank_first) and not args.shared_texture:
        parser.error("shared refresh, resize, black-frame and region checks require --shared-texture")
    if args.sample_region and len(args.sample_region.split(",")) != 4:
        parser.error("--sample-region expects four comma-separated normalized edges")
    if args.shared_refresh and (args.animate_for_rate or args.blank_first):
        parser.error("shared refresh requires a static visible source")
    return args


def main():
    args = arguments()
    scaler_path = artifact(args.scaler, "VnUpscaler.exe")
    fixture_path = artifact(args.fixture, "VnEngineFixture.exe")
    capture_path = artifact(args.capture_probe, "OutputCapture.exe")
    outdir = PROJECT_ROOT / "work" / f"stream-check-{time.strftime('%Y%m%d-%H%M%S')}-{os.getpid()}"
    outdir.mkdir()
    print(outdir, flush=True)
    logfile = outdir / "fixture.jsonl"
    manifest = outdir / "capture.vns"
    fixture = scaler = fixture_hwnd = None
    summary = {"status": "failed", "fixture": str(fixture_path), "scaler": str(scaler_path), "effect": args.effect}
    try:
        if find_window(CONTROL_CLASS, None):
            raise RuntimeError("close the already running VN Upscaler instance before a fixture replay")
        fixture_args = [
            str(fixture_path), "--renderer", args.renderer, "--width", "800", "--height", "600",
            "--log", str(logfile), "--log-move",
        ]
        if args.legacy_dpi:
            fixture_args.append("--legacy-dpi")
        if args.poll_cursor:
            fixture_args.append("--poll-cursor")
        if args.suggest_crop:
            fixture_args.append("--letterboxed")
        if args.blank_first:
            fixture_args.append("--blank-start")
        if args.fixture_position:
            x, y = args.fixture_position
            fixture_args += ["--x", str(x), "--y", str(y)]
        fixture = subprocess.Popen(fixture_args, cwd=outdir, creationflags=CREATE_NO_WINDOW)
        event = wait_for(lambda: ready_event(logfile, fixture.pid), "original fixture ready")
        fixture_hwnd = event["hwnd"]
        wait_for(lambda: foreground_window() == fixture_hwnd, "fixture foreground ownership")
        if args.settle_source:
            time.sleep(args.settle_source)
            if foreground_window() != fixture_hwnd:
                raise RuntimeError("Original fixture lost foreground before starting the capture")
        if args.animate_for_rate and not post_message(fixture_hwnd, WM_KEYDOWN, 0x71, 1):
            raise RuntimeError("Could not animate the original fixture")
        scaler_args = [str(scaler_path), "--window", str(fixture_hwnd), "--stream", "--hidden"]
        if args.effect != "stock":
            scaler_args.append(f"--{args.effect}")
        if args.effect == "bitmap-dialogue" and args.sample_region:
            scaler_args.extend(("--dialogue-rect", args.sample_region))
        if args.capture == "gdi":
            scaler_args.append("--gdi")
        if args.windowed:
            scaler_args.append("--windowed")
        if args.gpu:
            scaler_args.extend(("--gpu", args.gpu))
        if args.max_fps is not None:
            scaler_args.extend(("--max-fps", str(args.max_fps)))
        if args.shared_texture:
            scaler_args.extend(("--share-texture", str(manifest)))
        if args.comparison or args.animate_for_rate or args.shared_refresh or args.shared_resize:
            scaler_args.append("--measure")
        scaler = subprocess.Popen(scaler_args, cwd=outdir, creationflags=CREATE_NO_WINDOW)
        hwnd = wait_for(
            lambda: visible_scaler(fixture_hwnd, scaler.pid),
            "visible streaming output with rendered frame", args.start_timeout,
        )
        if args.animate_for_rate:
            time.sleep(args.animate_for_rate)
            if not post_message(fixture_hwnd, WM_KEYDOWN, 0x71, 1):
                raise RuntimeError("Could not pause the original fixture animation")
            summary.update(animate_for_rate=args.animate_for_rate, requested_max_fps=args.max_fps)
        if args.shared_texture:
            reader = artifact(args.shared_reader, "SharedTextureCheck.exe")
            if args.shared_refresh:
                capture_arguments = [str(capture_path), str(hwnd), str(scaler_path), str(fixture_path)]
                refresh = verify_pending_frame(reader, manifest, hwnd, scaler.pid, fixture_hwnd, capture_arguments)
                summary["shared_refresh"] = refresh
                image = refresh["restored"]
            else:
                if args.blank_first:
                    summary["black_frame"] = shared_frame(reader, manifest, hwnd, scaler.pid, expected_black=True)
                    time.sleep(8.5)  # Cross the test subject's 8 second capture grace period.
                    if visible_scaler(fixture_hwnd, scaler.pid) != hwnd:
                        raise RuntimeError("The valid black capture was interrupted before reveal")
                    if not post_message(fixture_hwnd, WM_KEYDOWN, 0x74, 1):
                        raise RuntimeError("Could not reveal the original fixture")
                    def revealed():
                        frame = shared_frame(reader, manifest, hwnd, scaler.pid, args.sample_region, expected_black=None)
                        return frame if frame["color_samples"] >= 20 else None

                    image = wait_for(revealed, "color after the initial black frame")
                else:
                    image = shared_frame(reader, manifest, hwnd, scaler.pid, args.sample_region)
            summary["shared_texture"] = image
        probe_args = [
            sys.executable, "-B", str(POINTER_PROBE), "--scaler-exe", str(scaler_path),
            "--fixture-exe", str(fixture_path), "--fixture-log", str(logfile),
            "--output", str(outdir / "pointer.json"), "--replay",
        ]
        if args.require_bars:
            probe_args.append("--require-bars")
        if args.poll_cursor:
            probe_args.append("--expect-poll-divergence")
        if args.os_wheel:
            probe_args.append("--os-wheel")
        if args.route_only:
            probe_args.append("--route-only")
        with (outdir / "replay-stdout.txt").open("wb") as out:
            pointer = subprocess.run(probe_args, cwd=outdir, stdout=out, stderr=subprocess.STDOUT, timeout=30)
        with (outdir / "output-capture.json").open("wb") as out:
            capture = subprocess.run(
                [str(capture_path), str(hwnd), str(scaler_path), str(fixture_path)],
                cwd=outdir, stdout=out, stderr=subprocess.STDOUT, timeout=12,
            )
        pointer_status = json.loads((outdir / "pointer.json").read_text(encoding="utf-8"))["status"]
        summary.update(pointer=pointer_status, wgc_output=capture.returncode)
        summary["status"] = (
            pointer_status if not pointer.returncode and not capture.returncode else "failed"
        )
        if args.obs_runtime:
            obs_path = Path(args.obs_runtime).resolve(strict=True)
            if obs_path.drive.casefold() != "e:" or not obs_path.is_relative_to(PROJECT_ROOT):
                raise ValueError("OBS test runtime must be inside the project on E:")
            with (outdir / "obs-record.log").open("wb") as out:
                obs = subprocess.run(
                    [
                        sys.executable, "-B", str(OBS_PROBE), "--scaler-exe", str(scaler_path),
                        "--fixture-exe", str(fixture_path), "--runtime", str(obs_path),
                        "--report", str(outdir / "obs-record.json"),
                    ],
                    cwd=outdir, stdout=out, stderr=subprocess.STDOUT, timeout=25,
                )
            summary["obs_recording"] = obs.returncode
            if obs.returncode:
                summary["status"] = "failed"
        if args.picker or args.suggest_crop:
            picker_arguments = [
                sys.executable, "-B", str(SNAPSHOT_PROBE), "--scaler-exe", str(scaler_path),
                "--fixture-exe", str(fixture_path), "--output", str(outdir / "picker.json"),
            ]
            if args.suggest_crop:
                picker_arguments.append("--suggest-crop")
            with (outdir / "picker-stdout.txt").open("wb") as out:
                picker = subprocess.run(
                    picker_arguments,
                    cwd=outdir, stdout=out, stderr=subprocess.STDOUT, timeout=18,
                )
            summary["picker"] = picker.returncode
            if picker.returncode:
                summary["status"] = "failed"
        if args.comparison:
            summary["status"], prior = "failed", summary["status"]
            control = find_window(CONTROL_CLASS, None)
            if not control or window_pid(control) != scaler.pid:
                raise RuntimeError("Comparison control HWND does not belong to this candidate")
            compare_preview(capture_path, scaler_path, fixture_path, outdir, hwnd, control, fixture_hwnd)
            summary.update(comparison="pass", status=prior)
        if args.shared_resize:
            summary["shared_resize"] = verify_shared_resize(reader, manifest, hwnd, scaler.pid, image)
    except (RuntimeError, OSError, ValueError, subprocess.SubprocessError) as error:
        summary["status"] = "failed"
        summary["error"] = str(error)
    finally:
        close_ours(find_window(CONTROL_CLASS, None), scaler)
        close_ours(fixture_hwnd, fixture)
        if args.shared_texture:
            summary["manifest_removed_on_exit"] = not manifest.exists()
            if not summary["manifest_removed_on_exit"]:
                summary["status"] = "failed"
        host_log = scaler_path.parent / "logs" / "vn-upscaler.log"
        if scaler and host_log.is_file():
            shutil.copyfile(host_log, outdir / "host.log")
        text = json.dumps(summary, ensure_ascii=False, indent=2)
        (outdir / "result.json").write_text(text + "\n", encoding="utf-8")
        print(text)
    return 1 if summary["status"] == "failed" else 0


if __name__ == "__main__":
    sys.exit(main())
