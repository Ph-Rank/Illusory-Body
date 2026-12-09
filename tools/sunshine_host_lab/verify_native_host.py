"""Use only disposable E-drive Sunshine and Moonlight profiles on Windows loopback."""

import argparse
import base64
from contextlib import ExitStack
import ctypes
from ctypes import wintypes
import http.client
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import socket
import ssl
import statistics
import subprocess
import sys
import time
import xml.etree.ElementTree as ET

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "receiver_moonlight"))
from guest_loopback import WORKSPACE, digest, windows_ip_endpoints
from host_bridge_game import ENDPOINT, STREAM, audit_client, foreground, launch_client, pointer_position, read_log, verify_scope
from host_loopback_sentinel import local_socket
from verify_portable import pe_import_names
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "StreamProbe"))
from run_fixture import manifest_metadata


HOST = "127.0.0.1"
TCP = (57884, 57889, 57890, 57910)
UDP = (57898, 57899, 57900)
LOGIN = "vn-probe"
HOST_BUILD_NAME = "sunshine.exe"
PORTABLE_ARCHIVE_SHA = "233008e46f4c0e501a586cbfd6c4fd4a4c0d414a0b5fc7f13c070eb92ec3824b"
KNOWN_DETACHED_SCALER = "833a7cdad2fc5429744ace43091693a6e51cc96ce099d4d456ba4baccfc23504"
KNOWN_EXPLICIT_GPU_SCALER = "8fab87795d273534d439cd3109c38b5a00698deff98835ca8555110fbf0408fb"
KNOWN_VIEWPORT_SCALER = "f69ed949b1a4a12cbb96fc6b6a169cc01426ef0892fa57ab8aef5037f33ed819"
VIDEO_CODEC_NAMES = {"h264": "H.264", "hevc": "HEVC", "av1": "AV1"}
MAIN8_SERVER_FLAGS = {"hevc": 0x100, "av1": 0x10000}


def scoped_executable(path, name, sha):
    path = path.resolve(strict=True)
    if path.name.casefold() != name.casefold() or not path.is_relative_to(WORKSPACE) or digest(path, "sha256") != sha:
        raise RuntimeError(f"unexpected E-drive {name} executable identity")
    return path


def stage_imports(build, profile):
    ucrt = WORKSPACE / "work" / "sunshine-windows-toolchain" / "alternate-base" / "msys64" / "ucrt64" / "bin"
    system = Path(os.environ.get("SYSTEMROOT", r"C:\Windows")) / "System32"
    pending = [build]
    imported = {}
    while pending:
        for name in sorted(pe_import_names(pending.pop())):
            if name in imported:
                continue
            if not re.fullmatch(r"[a-z0-9_.-]+\.dll", name):
                raise RuntimeError("host imports an invalid DLL name")
            options = (build.parent / name, ucrt / name, profile / name)
            origin = next((path for path in options if path.is_file()), None)
            if origin is not None:
                destination = profile / name
                if origin != destination:
                    shutil.copy2(origin, destination)
                imported[name] = {"origin": str(origin), "sha256": digest(destination, "sha256")}
                pending.append(destination)
            elif name.startswith(("api-ms-win-", "ext-ms-win-")) or (system / name).is_file():
                imported[name] = {"origin": "Windows system/API-set"}
            else:
                raise RuntimeError(f"native Sunshine runtime dependency could not be found: {name}")
    (profile / "runtime-imports.json").write_text(json.dumps(imported, indent=2) + "\n", encoding="utf-8")


def stage_host(folder, build, host_sha, *, direct=False, nvenc=False, codec="h264"):
    official = WORKSPACE / "work" / "sunshine-windows-official"
    if digest(official / "Sunshine-Windows-AMD64-lite.zip", "sha256") != PORTABLE_ARCHIVE_SHA:
        raise RuntimeError("official Sunshine runtime archive failed its published checksum")
    bundled = official / "runtime" / "Sunshine"
    profile = folder.parent / folder.name.replace("sunshine-windows-host-", "sunshine-host-profile-", 1)
    profile.mkdir()
    shutil.copytree(bundled / "assets", profile / "assets")
    shutil.copy2(bundled / "zlib1.dll", profile / "zlib1.dll")
    stage_imports(build, profile)
    exe = profile / "sunshine-vn-host-lab.exe"
    shutil.copy2(build, exe)
    if digest(exe, "sha256") != host_sha:
        raise RuntimeError("Sunshine lab staging changed the executable")
    (profile / "vn-sunshine-host-profile.dat").touch(exist_ok=False)
    config = profile / "config"
    config.mkdir()
    (config / "apps.json").write_text('{"env":{},"apps":[{"name":"VN Loopback Fixture"}]}\n', encoding="ascii")
    conf = config / "sunshine.conf"
    values = {
        "address_family": "ipv4",
        "bind_address": HOST,
        "port": 57889,
        "upnp": "disabled",
        "system_tray": "disabled",
        "origin_web_ui_allowed": "pc",
        "sunshine_name": "VN Windows Native Host",
        "capture": "vn_shared" if direct else "wgc",
        "encoder": "nvenc" if nvenc else "software",
        "hevc_mode": 2 if codec == "hevc" else 1,
        "av1_mode": 2 if codec == "av1" else 1,
        "dd_configuration_option": "disabled",
        "stream_audio": "disabled",
        "install_steam_audio_drivers": "disabled",
        "mouse": "disabled",
        "keyboard": "disabled",
        "controller": "disabled",
        "file_apps": (config / "apps.json").as_posix(),
        "file_state": (config / "state.json").as_posix(),
        "cert": (config / "host-cert.pem").as_posix(),
        "pkey": (config / "host-key.pem").as_posix(),
        "log_path": (config / "sunshine.log").as_posix(),
    }
    conf.write_text("".join(f"{name} = {value}\n" for name, value in values.items()), encoding="ascii")
    return profile, exe, conf


def launch_owned(executable, arguments, folder, output, env_changes=None):
    env = os.environ.copy()
    temp = folder / "temp"
    temp.mkdir(exist_ok=True)
    env["TEMP"] = env["TMP"] = str(temp)
    for key in tuple(env):
        if key.upper().startswith("VN_SUNSHINE_"):
            env.pop(key)
    env.update(env_changes or {})
    with output.open("wb") as log:
        return subprocess.Popen([str(executable), *map(str, arguments)], cwd=folder, env=env,
                                stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT,
                                creationflags=subprocess.CREATE_NO_WINDOW)


def wait_marker(process, file, pattern, seconds=6):
    deadline = time.monotonic() + seconds
    while process.poll() is None and time.monotonic() < deadline:
        match = re.search(pattern, read_log(file))
        if match:
            return match
        time.sleep(0.05)
    raise RuntimeError(f"{process.pid} did not emit its expected scoped marker in {file.name}")


def stop_window(process, window):
    if process.poll() is not None:
        return
    if window:
        user = ctypes.WinDLL("user32")
        user.GetWindowThreadProcessId.argtypes = (wintypes.HWND, ctypes.POINTER(wintypes.DWORD))
        user.PostMessageW.argtypes = (wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM)
        pid = wintypes.DWORD()
        if user.GetWindowThreadProcessId(window, ctypes.byref(pid)) and pid.value == process.pid:
            user.PostMessageW(window, 0x0010, 0, 0)
            try:
                process.wait(timeout=3)
                return
            except subprocess.TimeoutExpired:
                pass
    process.terminate()
    process.wait(timeout=4)


def detached_metadata(manifest, producer_pid):
    lines = manifest_metadata(manifest).splitlines()
    if len(lines) != 5:
        return None
    try:
        width, height, fmt = map(int, lines[2].split())
        low, high = map(int, lines[3].split())
        pid = int(lines[4])
    except ValueError:
        return None
    if (width, height) != (640, 480) or fmt not in (28, 87) or pid != producer_pid:
        return None
    return {"width": width, "height": height, "format": fmt, "adapter_luid": f"{low},{high}"}


def create_source(folder, source_bin, cleanup, scaler_bin, report, *, direct=False, gpu_luid=None,
                  pointer=False, crop=False, publish_layout=True):
    if (pointer and (not direct or not scaler_bin)) or (crop and not pointer):
        raise ValueError("the pointer fixture uses only the exact detached route")
    (folder / "vn-sunshine-source.dat").touch(exist_ok=False)
    log = folder / "source.log"
    arguments = ("--mouse",) if pointer else ("--half",) if scaler_bin else ()
    color = launch_owned(source_bin, arguments, folder, log)
    cleanup.callback(stop_window, color, None)
    match = wait_marker(color, log, r"VN_SUNSHINE_SOURCE:ready:(\d+):(\d+)")
    color_window, color_pid = map(int, match.groups())
    if color_pid != color.pid:
        raise RuntimeError("fixture PID did not match the launched child")
    cleanup.callback(stop_window, color, color_window)
    if scaler_bin is None:
        return color, color_window, None

    manifest = folder / "bridge-source.vns"
    scaler_home = folder / "scaler-runtime"
    shutil.copytree(scaler_bin.parent, scaler_home)
    local_scaler = scaler_home / scaler_bin.name
    if crop:
        scaler_hash = KNOWN_VIEWPORT_SCALER
    else:
        scaler_hash = KNOWN_EXPLICIT_GPU_SCALER if gpu_luid else KNOWN_DETACHED_SCALER
    if digest(local_scaler, "sha256") != scaler_hash:
        raise RuntimeError("the detached scaler copy did not preserve its tested bytes")
    arguments = ["--window", color_window, "--wgc", "--lanczos",
                 "--render-only", "640x480", "--share-texture", manifest]
    if gpu_luid:
        arguments.extend(("--gpu-luid", gpu_luid))
    if crop:
        arguments.extend(("--crop", "0.1,0.1,0.9,0.9"))
        if publish_layout:
            arguments.extend(("--share-viewport", str(manifest.with_suffix(".vnv"))))
    scaler = launch_owned(local_scaler, arguments, scaler_home, folder / "scaler.log")
    cleanup.callback(stop_window, scaler, None)
    report["detached_scaler_sha256"] = scaler_hash
    report["requested_producer_gpu_luid"] = gpu_luid
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline and scaler.poll() is None:
        offer = detached_metadata(manifest, scaler.pid)
        if offer:
            break
        time.sleep(0.1)
    else:
        raise RuntimeError("detached native scaler did not publish its reserved texture manifest")
    if gpu_luid and offer["adapter_luid"] != gpu_luid:
        raise RuntimeError("the producer did not export on the exact requested DXGI adapter")
    report["producer_manifest"] = offer
    if direct:
        report["detached_manifest_ready"] = True
        return color, color_window, scaler
    view_log = folder / "bridge.log"
    view = launch_owned(source_bin, ("--bridge", manifest), folder, view_log)
    cleanup.callback(stop_window, view, None)
    match = wait_marker(view, view_log, r"VN_SUNSHINE_SOURCE:ready:(\d+):(\d+)")
    window, pid = map(int, match.groups())
    if pid != view.pid:
        raise RuntimeError("texture view PID did not match the launched child")
    cleanup.callback(stop_window, view, window)
    wait_marker(view, view_log, r"VN_SUNSHINE_SOURCE:presented-shared-frame")
    report["detached_window_texture_bridge_ready"] = True
    return view, window, scaler


def scoped_host_endpoints(process, report, listening=False):
    current = windows_ip_endpoints(process.pid)
    if len(report) < 400 and (not report or current != report[-1]):
        report.append(current)
    if current["tcp6"] or current["udp6"]:
        raise RuntimeError("the native host opened IPv6")
    if any(row["local"] != HOST or row["port"] not in UDP for row in current["udp4"]):
        raise RuntimeError("the native host opened a UDP socket outside the exact local GameStream ports")
    if any(row["local"] != HOST or row["port"] not in TCP or
           (row["state"] != 2 and row["remote"] not in ("0.0.0.0", HOST)) for row in current["tcp4"]):
        raise RuntimeError("the native host opened a TCP socket outside its exact local ports")
    if listening and {row["port"] for row in current["tcp4"] if row["state"] == 2} != set(TCP):
        raise RuntimeError("the expected local Sunshine listener set is incomplete")


def api(certificate, secret, path, payload=None, csrf=None):
    context = ssl.create_default_context(cafile=str(certificate))
    context.check_hostname = False
    expected = ssl.PEM_cert_to_DER_cert(certificate.read_text(encoding="ascii"))
    connection = http.client.HTTPSConnection(HOST, 57890, context=context, timeout=5)
    try:
        connection.connect()
        if connection.sock.getpeercert(binary_form=True) != expected:
            raise RuntimeError("Sunshine lab HTTPS peer failed its exact certificate pin")
        headers = {"Authorization": "Basic " + base64.b64encode(f"{LOGIN}:{secret}".encode()).decode("ascii")}
        if payload is not None:
            headers.update({"Origin": f"https://{HOST}:57890", "X-CSRF-Token": csrf, "Content-Type": "application/json"})
        connection.request("POST" if payload is not None else "GET", f"/api/{path}",
                           json.dumps(payload) if payload is not None else None, headers)
        reply = connection.getresponse()
        if reply.status != 200:
            raise RuntimeError(f"unexpected isolated HTTPS status {reply.status}")
        return json.loads(reply.read())
    finally:
        connection.close()


def collect_colors(trace):
    colors = re.findall(r"VN_LOOPBACK:decoded-and-rendered:(\d+):([RGB])", trace)
    samples = re.findall(r"VN_LOOPBACK:color-samples:(\d+):([\d,]+):([\d,]+):([\d,]+)", trace)
    return colors, [[list(map(int, row.split(","))) for row in values[1:]] for values in samples]


def win_counter(function):
    value = ctypes.c_longlong()
    if not function(ctypes.byref(value)) or value.value <= 0:
        raise RuntimeError("Windows performance counter failed")
    return value.value


def collect_latency(trace, commands, frequency, warmups):
    stamps = [(int(n), int(tick)) for n, tick in re.findall(r"VN_LOOPBACK:latency-submit-qpc:(\d+):(\d+)", trace)]
    if [n for n, _ in stamps] != list(range(1, len(commands) + 2)):
        raise RuntimeError("the renderer did not stamp every expected state at a successful Vulkan submission")
    prior = stamps[0][1]
    samples = []
    for (n, submitted), record in zip(stamps[1:], commands, strict=True):
        if n != record["state"] or not prior < record["dispatch_qpc"] <= submitted:
            raise RuntimeError("a fixture dispatch and Vulkan submit stamp are out of sequence")
        samples.append({
            **record,
            "vulkan_submit_qpc": submitted,
            "dispatch_to_submit_ms": 1000 * (submitted - record["dispatch_qpc"]) / frequency,
        })
        prior = submitted
    measured = [sample["dispatch_to_submit_ms"] for sample in samples[warmups:]]
    return {
        "basis": "Windows QPC from the owned fixture color-file write dispatch to successful libplacebo Vulkan swapchain submission",
        "qpc_frequency_hz": frequency,
        "warmup_transitions_excluded": warmups,
        "measured_count": len(measured),
        "median_ms": statistics.median(measured),
        "p95_ms": statistics.quantiles(measured, n=100, method="inclusive")[94],
        "min_ms": min(measured),
        "max_ms": max(measured),
        "samples": samples,
    }


def settle_disconnected_receiver(stream, trace_file, observe, report):
    deadline = time.monotonic() + 9
    while time.monotonic() < deadline:
        observe(stream)
        trace = read_log(trace_file)
        cleaned = re.search(r"Cleaning up platform\.\.\.[^\n]*\n[^\n]*done", trace)
        if cleaned and not any(windows_ip_endpoints(stream.pid).values()):
            report["receiver_transport_and_platform_cleanup"] = True
            break
        time.sleep(0.1)
    else:
        raise RuntimeError("the disconnected receiver did not finish platform and IP socket cleanup")
    if stream.poll() is None:
        # The offscreen CLI can remain in its Qt error flow after the SDL session has ended.
        report["receiver_stopped_after_transport_cleanup"] = True
        stop_window(stream, None)
    else:
        report["receiver_stopped_after_transport_cleanup"] = False


def run(args, report):
    target = WORKSPACE / "artifacts" / "sunshine-source" / "VnSunshineSource.exe"
    source = scoped_executable(target, target.name, args.source_sha256)
    host = scoped_executable(args.host, HOST_BUILD_NAME, args.host_sha256)
    client_profile = args.receiver.resolve(strict=True)
    client = client_profile / "Moonlight-VN-Loopback.exe"
    verify_scope(client_profile, client, args.receiver_sha256)
    if args.latency_transitions or args.codec != "h264":
        receipt = client_profile / "provenance" / "windows-loopback-build.json"
        identity = json.loads(receipt.read_text(encoding="utf-8-sig"))
        required_variant = "latencyProbe" if args.latency_transitions else "codecProbe"
        if not identity.get(required_variant) or identity.get("executableSHA256") != args.receiver_sha256:
            raise RuntimeError(f"the {required_variant} route requires its exact lab receiver build receipt")
    scaler_hash = KNOWN_EXPLICIT_GPU_SCALER if args.producer_gpu_luid else KNOWN_DETACHED_SCALER
    scaler = scoped_executable(args.scaler, "VnUpscaler.exe", scaler_hash) if args.scaler else None
    folder = args.work.resolve()
    folder.mkdir(exist_ok=False)
    before_foreground = foreground()[0]
    before_pointer = pointer_position()
    report["original_foreground_preserved"] = True
    report["physical_cursor_preserved"] = before_pointer is not None
    report["host_endpoints"] = []
    report["client_endpoints"] = []
    if not args.preflight_only:
        with ExitStack() as preflight:
            for port in TCP:
                local_socket(socket.SOCK_STREAM, port, preflight)
            for port in UDP:
                local_socket(socket.SOCK_DGRAM, port, preflight)
    profile, executable, configuration = stage_host(folder, host, args.host_sha256,
                                                    direct=args.direct_shared, nvenc=args.nvenc, codec=args.codec)
    with ExitStack() as cleanup:
        secret = secrets.token_hex(16)
        credentials = launch_owned(executable, (configuration, "--creds", LOGIN, secret), profile, folder / "credentials.log")
        cleanup.callback(stop_window, credentials, None)
        deadline = time.monotonic() + 12
        while credentials.poll() is None and time.monotonic() < deadline:
            if any(windows_ip_endpoints(credentials.pid).values()):
                raise RuntimeError("the disposable credentials command opened a network endpoint")
            time.sleep(0.08)
        if credentials.poll() != 0 or not (profile / "config" / "state.json").is_file():
            raise RuntimeError("the disposable Sunshine web credentials were not created")
        report["credential_command_exited_without_ip_sockets"] = True
        if args.preflight_only:
            return

        target_process, window, producer = create_source(
            folder, source, cleanup, scaler, report, direct=args.direct_shared, gpu_luid=args.producer_gpu_luid,
        )

        source_environment = {
            "VN_SUNSHINE_SOURCE_HWND": str(window), "VN_SUNSHINE_SOURCE_PID": str(target_process.pid),
        }
        if args.direct_shared:
            source_environment["VN_SUNSHINE_PRODUCER_PID"] = str(producer.pid)
        server = launch_owned(executable, (configuration,), profile, folder / "sunshine-console.log", source_environment)

        def close_server():
            if server.poll() is None:
                (profile / "stop-lab").touch(exist_ok=True)
                try:
                    server.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    stop_window(server, None)
            report["host_exit_code"] = server.returncode

        cleanup.callback(close_server)

        def observe(process=None):
            scoped_host_endpoints(server, report["host_endpoints"])
            if process is not None:
                audit_client(process, report["client_endpoints"])
            hwnd, pid = foreground()
            report["original_foreground_preserved"] &= hwnd == before_foreground
            report["physical_cursor_preserved"] &= pointer_position() == before_pointer
            if hwnd and pid in {target_process.pid, server.pid, process.pid if process else 0,
                                producer.pid if producer else 0}:
                raise RuntimeError("an owned lab component unexpectedly acquired foreground")

        if args.expect_encoder_rejection:
            deadline = time.monotonic() + 18
            while server.poll() is None and time.monotonic() < deadline:
                observe()
                if any(report["host_endpoints"][-1].values()):
                    raise RuntimeError("Sunshine opened an IP endpoint before rejecting the unavailable encoder")
                time.sleep(0.05)
            trace = read_log(folder / "sunshine-console.log")
            if (server.poll() != 2 or "Video failed to find working encoder" not in trace or
                    "Couldn't find any working encoder matching [nvenc]" not in trace):
                raise RuntimeError("Sunshine did not reject the unavailable NVENC adapter before serving")
            report["host_exit_code"] = server.returncode
            report["unavailable_encoder_refused_before_listening"] = True
            return

        certificate = profile / "config" / "host-cert.pem"
        deadline = time.monotonic() + 20
        while server.poll() is None and time.monotonic() < deadline:
            observe()
            if certificate.is_file():
                try:
                    connection = http.client.HTTPConnection(HOST, 57889, timeout=1)
                    connection.request("GET", "/serverinfo")
                    answer = connection.getresponse()
                    info = answer.read()
                    connection.close()
                    if answer.status == 200 and b"VN Windows Native Host" in info:
                        if args.codec != "h264":
                            advertised = int(ET.fromstring(info).findtext("ServerCodecModeSupport", "0"))
                            if (advertised & 0x30300) != MAIN8_SERVER_FLAGS[args.codec]:
                                raise RuntimeError("the host did not advertise exactly the requested Main 8-bit extension")
                            report["server_codec_mode_support"] = advertised
                        break
                except OSError:
                    pass
            time.sleep(0.15)
        else:
            raise RuntimeError("only the scoped Windows host failed to become ready")
        scoped_host_endpoints(server, report["host_endpoints"], listening=True)

        pair_log = folder / "windows-pair.log"
        pair = launch_client(client_profile, client, ("pair", ENDPOINT, "--pin", "5173"), pair_log)
        cleanup.callback(stop_window, pair, None)
        deadline = time.monotonic() + 15
        while pair.poll() is None and time.monotonic() < deadline:
            observe(pair)
            pending = api(certificate, secret, "pin")["pairings"]
            if pending:
                if len(pending) != 1 or pending[0]["address"] != HOST:
                    raise RuntimeError("the Windows host received an unexpected pairing identity")
                token = api(certificate, secret, "csrf-token")["csrf_token"]
                accepted = api(certificate, secret, "pin", {
                    "pairing_id": pending[0]["id"], "pin": "5173", "name": "VN Native Lab",
                }, token)
                if not accepted["status"]:
                    raise RuntimeError("the isolated Windows Sunshine PIN approval failed")
                break
            time.sleep(0.12)
        report["windows_receiver_pair_exit_code"] = pair.wait(timeout=12)
        if report["windows_receiver_pair_exit_code"] != 0 or "VN_LOOPBACK:pair:success" not in read_log(pair_log):
            raise RuntimeError("the direct Windows host did not pair the exact Moonlight receiver")

        trace_file = folder / "windows-stream.log"
        latency = args.latency_transitions
        stream_args = list(STREAM)
        stream_args[stream_args.index("--video-codec") + 1] = VIDEO_CODEC_NAMES[args.codec]
        if args.codec != "h264":
            stream_args.append("--no-hdr")
        stream = launch_client(client_profile, client, stream_args, trace_file, enhance=True, artcnn=args.artcnn,
                               latency_states=latency + 1 if latency else 0)
        cleanup.callback(stop_window, stream, None)
        deadline = time.monotonic() + (28 + latency if latency else 32)
        next_command = 0
        expected_colors = "RGB" if args.verify_source_exit else "RGBR"
        if latency:
            expected_colors = ("RGB" * ((latency + 3) // 3))[:latency + 1]
        timing_records = []
        windows_clock = ctypes.WinDLL("kernel32") if latency else None
        frequency = win_counter(windows_clock.QueryPerformanceFrequency) if latency else None
        dispatch_due = None
        audit_due = 0
        manifest = folder / "bridge-source.vns"
        while stream.poll() is None and time.monotonic() < deadline:
            now = time.monotonic()
            if now >= audit_due:
                observe(stream)
                audit_due = now + 0.12
            colors, _ = collect_colors(read_log(trace_file))
            if args.verify_source_exit and len(colors) >= len(expected_colors):
                stop_window(producer, None)
                closed = wait_marker(server, folder / "sunshine-console.log",
                                     r"VN_SUNSHINE:direct-shared-ended:(\d+):(producer-exit|manifest-invalidated)", seconds=4)
                if int(closed.group(1)) < len(expected_colors) or manifest.exists():
                    raise RuntimeError("the stale source retained its manifest or did not yield three frames")
                report["direct_source_process_closed"] = True
                report["direct_source_manifest_removed"] = True
                report["direct_frames_before_source_closed"] = int(closed.group(1))
                report["direct_source_closed_reason"] = closed.group(2)
                settle_disconnected_receiver(stream, trace_file, observe, report)
                break
            if next_command < len(expected_colors) - 1 and len(colors) > next_command:
                if dispatch_due is None:
                    jitter_ms = 17 + (next_command * 37) % 53 if latency else 0
                    dispatch_due = now + jitter_ms / 1000
                if now >= dispatch_due:
                    color = expected_colors[next_command + 1]
                    if latency:
                        timing_records.append({
                            "state": next_command + 2,
                            "color": color,
                            "dispatch_qpc": win_counter(windows_clock.QueryPerformanceCounter),
                        })
                    (folder / "source-color.txt").write_text(color + "\n", encoding="ascii")
                    next_command += 1
                    dispatch_due = None
            time.sleep(0.012 if latency else 0.12)
        trace = read_log(trace_file)
        colors, samples = collect_colors(trace)
        expected = [(str(n), color) for n, color in enumerate(expected_colors, 1)]
        report["windows_receiver_stream_exit_code"] = stream.poll()
        report["decoded_fixture_states"] = colors
        if (report["windows_receiver_stream_exit_code"] is None or
                (not args.verify_source_exit and report["windows_receiver_stream_exit_code"] != 0) or
                (args.verify_source_exit and not report.get("receiver_transport_and_platform_cleanup")) or
                colors != expected or len(samples) != len(expected_colors)):
            raise RuntimeError("the isolated native Windows host did not reproduce the expected RGB media states")
        scale_marker = ("VN ArtCNN C4F16 doubled decoded luma in Vulkan" if args.artcnn
                        else "Using VN Lanczos in the Vulkan video renderer")
        if scale_marker not in trace:
            raise RuntimeError(f"the receiver did not emit the expected Vulkan scaling marker: {scale_marker}")
        report["receiver_vulkan_scaling_evidence"] = scale_marker
        if args.codec != "h264" and "VN_LOOPBACK:codec-window-noactivate" not in trace:
            raise RuntimeError("the codec-specific receiver window was not confirmed passive")
        host_log = read_log(profile / "config" / "sunshine.log")
        if args.direct_shared:
            capture_mode = "vram-copy" if args.nvenc else "software-readback"
            capture_marker = f"VN_SUNSHINE:direct-shared:640x480:{capture_mode}:"
            if (capture_marker not in host_log or
                    "VN_SUNSHINE:direct-shared-first-frame" not in host_log or
                    "VN_SUNSHINE:owned-window-capture:" in host_log):
                raise RuntimeError("missing direct D3D11 ingest evidence or unexpected WGC fallback")
            if args.nvenc and (not re.search(re.escape(capture_marker) + r"\d+:" + re.escape(args.producer_gpu_luid), host_log)
                               or ":software-readback:" in host_log):
                raise RuntimeError("requested NVENC display adapter was not used, or software capture was attempted")
            report["host_capture_marker"] = capture_marker
        elif "VN_SUNSHINE:owned-window-capture:640x480" not in host_log:
            raise RuntimeError("missing exact HWND WGC capture evidence")
        encoder = f"{args.codec}_nvenc" if args.nvenc else "libx264"
        _, session_marker, active_log = host_log.rpartition("New streaming session started")
        if not session_marker or f"Creating encoder [{encoder}]" not in active_log:
            raise RuntimeError(f"missing active GameStream host encoder evidence for {encoder}")
        report["host_encoder"] = encoder
        report["decoded_rgb_samples"] = samples
        palette = {"R": (219, 47, 47), "G": (47, 219, 47), "B": (47, 47, 219)}
        report["maximum_rgb_code_error"] = max(
            abs(actual - target_code)
            for frame, color in zip(samples, expected_colors, strict=True)
            for sample in frame for actual, target_code in zip(sample, palette[color], strict=True)
        )
        if report["maximum_rgb_code_error"] > 5:
            raise RuntimeError("the native Windows host shifted fixture RGB beyond the test tolerance")
        if latency:
            if len(timing_records) != latency:
                raise RuntimeError("not all scoped synthetic fixture changes were dispatched")
            report["latency"] = collect_latency(trace, timing_records, frequency, args.latency_warmup)
        close_server()
        if report["host_exit_code"] != 0:
            raise RuntimeError("the scoped Windows Sunshine did not stop cleanly")
        if any(windows_ip_endpoints(server.pid).values()):
            raise RuntimeError("the owned Sunshine PID still has an IP endpoint after exit")
        if not report["original_foreground_preserved"] or not report["physical_cursor_preserved"]:
            raise RuntimeError("this passive run observed a desktop focus or physical cursor change")
        report["host_endpoints_closed"] = True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--host", type=Path, required=True)
    parser.add_argument("--host-sha256", required=True)
    parser.add_argument("--receiver", type=Path, required=True)
    parser.add_argument("--receiver-sha256", required=True)
    parser.add_argument("--source-sha256", required=True)
    parser.add_argument("--scaler", type=Path)
    parser.add_argument("--artcnn", action="store_true")
    parser.add_argument("--direct-shared", action="store_true")
    parser.add_argument("--producer-gpu-luid")
    parser.add_argument("--nvenc", action="store_true")
    parser.add_argument("--codec", choices=VIDEO_CODEC_NAMES, default="h264")
    parser.add_argument("--expect-encoder-rejection", action="store_true")
    parser.add_argument("--latency-transitions", type=int, default=0)
    parser.add_argument("--latency-warmup", type=int, default=4)
    parser.add_argument("--verify-source-exit", action="store_true")
    parser.add_argument("--preflight-only", action="store_true")
    args = parser.parse_args()
    if args.direct_shared and not args.scaler:
        parser.error("the exact detached scaler is required for the direct D3D11 route")
    if args.producer_gpu_luid:
        values = re.fullmatch(r"(\d{1,10}),(-?\d{1,10})", args.producer_gpu_luid)
        if (not args.direct_shared or not values or not 0 <= int(values[1]) <= 0xFFFFFFFF or
                not -0x80000000 <= int(values[2]) <= 0x7FFFFFFF):
            parser.error("use one exact Windows DXGI adapter identity as unsigned-low,signed-high")
    if args.nvenc and not args.producer_gpu_luid:
        parser.error("the NVENC route requires direct texture export and an explicit DXGI adapter")
    if args.codec != "h264" and not args.nvenc:
        parser.error("the additional 8-bit codecs are scoped to the exact direct NVENC route")
    if args.expect_encoder_rejection and (not args.nvenc or args.preflight_only or args.verify_source_exit):
        parser.error("check rejection only while starting the scoped NVENC variant")
    if args.latency_transitions and (args.artcnn or args.verify_source_exit or args.expect_encoder_rejection or args.preflight_only or
                                     not 8 <= args.latency_transitions <= 120 or
                                     not 0 <= args.latency_warmup <= args.latency_transitions - 4):
        parser.error("latency mode needs 8 to 120 transitions, at least four measured samples and the fixed Vulkan Lanczos route")
    if args.verify_source_exit and (not args.direct_shared or args.preflight_only):
        parser.error("source exit is checked during an actual direct D3D11 session")
    folder = args.work.resolve()
    if folder.parent != WORKSPACE / "work" or not folder.name.startswith("sunshine-windows-host-") or folder.exists():
        parser.error("start with a fresh named E-drive Window host proof directory")
    for key in ("host_sha256", "receiver_sha256", "source_sha256"):
        value = getattr(args, key).lower()
        if not re.fullmatch("[0-9a-f]{64}", value):
            parser.error(f"invalid {key}")
        setattr(args, key, value)
    report = {
        "status": "fail",
        "route": "direct 127.0.0.1 native GameStream",
        "host_sha256": args.host_sha256,
        "receiver_sha256": args.receiver_sha256,
        "source_sha256": args.source_sha256,
        "detached_texture_bridge": args.scaler is not None and not args.direct_shared,
        "direct_named_d3d11_texture": args.direct_shared,
        "requested_nvenc": args.nvenc,
        "requested_codec": args.codec,
        "expect_encoder_rejection": args.expect_encoder_rejection,
        "verify_source_exit": args.verify_source_exit,
        "receiver_artcnn": args.artcnn,
        "fixture_inputs_disabled": True,
        "requested_latency_transitions": args.latency_transitions,
        "preflight_only": args.preflight_only,
    }
    try:
        run(args, report)
        report["status"] = "pass"
    except Exception as error:
        report["error"] = str(error)
    if folder.exists():
        (folder / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(report["status"], report.get("error", folder))
    return 0 if report["status"] == "pass" else 1


if __name__ == "__main__":
    raise SystemExit(main())
