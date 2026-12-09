# SPDX-License-Identifier: GPL-3.0-only
"""Observe real loopback mouse packets and a letterboxed response through the owned fixture."""

import argparse
from contextlib import ExitStack, closing
import http.client
import json
from pathlib import Path
import re
import secrets
import socket
import subprocess
import time

import verify_native_host as native


STREAM = tuple("1280x720" if argument == "640x480" else argument for argument in native.STREAM)
PALETTE = {"R": (219, 47, 47), "G": (47, 219, 47), "B": (47, 47, 219)}
COLORS = "RGBRGBRGBR"


def wait_for(predicate, label, seconds, observe):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        observe()
        value = predicate()
        if value:
            return value
        time.sleep(0.06)
    raise RuntimeError(f"timed out observing {label}")


def server_has_fixture():
    try:
        with closing(http.client.HTTPConnection(native.HOST, 57889, timeout=0.7)) as connection:
            connection.request("GET", "/serverinfo")
            response = connection.getresponse()
            return response.status == 200 and b"VN Windows Native Host" in response.read()
    except OSError:
        return False


def authorize_pair(host_cert, secret):
    pending = native.api(host_cert, secret, "pin")["pairings"]
    if not pending:
        return False
    if len(pending) != 1 or pending[0]["address"] != native.HOST:
        raise RuntimeError("unexpected client pairing address")
    token = native.api(host_cert, secret, "csrf-token")["csrf_token"]
    answer = native.api(host_cert, secret, "pin", {
        "pairing_id": pending[0]["id"], "pin": "5173", "name": "VN Owned Mouse Lab",
    }, token)
    if not answer["status"]:
        raise RuntimeError("the isolated host rejected its disposable pairing")
    return True


def matching_game_events(source_trace, report, cropped):
    def rows(pattern):
        return [tuple(map(int, row)) for row in re.findall(pattern, source_trace)]

    selections = rows(r"VN_SUNSHINE_SOURCE:mouse-selected:(\d+):(\d+)")
    buttons = [
        rows(rf"VN_SUNSHINE_SOURCE:mouse-{event}:(\d+):(-?\d+):(-?\d+):(\d+)")
        for event in ("down", "up")
    ]
    drag = rows(r"VN_SUNSHINE_SOURCE:mouse-drag:(-?\d+):(-?\d+)")
    wheels = rows(r"VN_SUNSHINE_SOURCE:mouse-wheel:(-?\d+):(-?\d+):(-?\d+):([01])")
    report.update(selections=selections, mouse_down=buttons[0], mouse_up=buttons[1], drag=drag, wheels=wheels)
    if selections != [(i, i) for i in range(1, 10)] or any(len(events) != 10 for events in buttons):
        raise RuntimeError("missing intended choice, extra click in a black bar, or unbalanced press/release")
    left, top, horizontal_step, vertical_step = (32, 24, 64, 48) if cropped else (0, 0, 80, 60)
    targets = [(left + horizontal_step * (i % 3 + 1), top + vertical_step * (i // 3 + 1)) for i in range(9)]
    for state, events in enumerate(reversed(buttons)):
        for n, ((selection, x, y, flags), (expected_x, expected_y)) in enumerate(zip(events, targets), 1):
            if selection != n or abs(x - expected_x) > 1 or abs(y - expected_y) > 1 or flags != state:
                raise RuntimeError(f"wrong game-local coordinates or flags at cell {n}")
    if buttons[0][-1] != (5, 160, 120, 1) or buttons[1][-1] != (0, left, 120, 0) or (left, 120) not in drag:
        raise RuntimeError("a held drag outside the encoded rectangle lost its edge-clamped release")
    if wheels != [(120, 160, 120, 0), (-120, 160, 120, 0)]:
        raise RuntimeError("signed wheel changes did not reach the exact original window")


def replay(client, client_profile, stream_log, observe, report, layout_absent):
    def require_live():
        if client.poll() is not None:
            raise RuntimeError("the native receiver exited before replay completed")
        observe(client)

    wait_for(lambda: len(native.collect_colors(native.read_log(stream_log))[0]) >= 1,
             "decoded source and black host bars", 18, require_live)
    trigger = client_profile / "vn-loopback-input-step"
    for index in range(1, 17):
        trigger.write_text(f"{index}\n", encoding="ascii")
        if index == 16:
            break
        wait_for(
            lambda: f"VN_LOOPBACK:input-dispatched:{index}:" in native.read_log(stream_log),
            f"scope-only SDL replay step {index}", 5, require_live,
        )
        if index <= 9 and not layout_absent:
            wait_for(lambda: len(native.collect_colors(native.read_log(stream_log))[0]) > index,
                     f"encoded visual response {index}", 6, require_live)
    client.wait(timeout=10)
    trace = native.read_log(stream_log)
    colors, pixels = native.collect_colors(trace)
    sent = [int(index) for index in re.findall(r"VN_LOOPBACK:input-dispatched:(\d+):", trace)]
    report.update(receiver_exit_code=client.returncode, decoded_states=colors, replay_steps=sent)
    expected = COLORS[:1] if layout_absent else COLORS
    if client.returncode != 0 or sent != list(range(1, 17)) or colors != list(zip(map(str, range(1, 11)), expected)):
        raise RuntimeError("the receiver replay and decoded feedback did not finish in the expected order")
    if len(pixels) != len(expected) or "VN_LOOPBACK:pacer-input:1:1280x720:" not in trace:
        raise RuntimeError("the receiver did not check the expected letterboxed frames")
    report["max_rgb_channel_error"] = max(
        abs(actual - expected)
        for frame, color in zip(pixels, expected, strict=True)
        for sample in frame for actual, expected in zip(sample, PALETTE[color], strict=True)
    )
    if report["max_rgb_channel_error"] > 6:
        raise RuntimeError("the returned video marker exceeded the H.264 color tolerance")


def run(args, folder, report):
    workspace = native.WORKSPACE
    host = native.scoped_executable(args.host, "sunshine.exe", args.host_sha256)
    source = native.scoped_executable(workspace / "artifacts/sunshine-pointer-source/VnSunshineSource.exe",
                                      "VnSunshineSource.exe", args.source_sha256)
    if args.crop:
        scaler_identity = native.KNOWN_VIEWPORT_SCALER
    else:
        scaler_identity = native.KNOWN_EXPLICIT_GPU_SCALER if args.gpu_luid else native.KNOWN_DETACHED_SCALER
    scaler = native.scoped_executable(args.scaler, "VnUpscaler.exe", scaler_identity)
    client_profile = args.receiver.resolve(strict=True)
    receiver = client_profile / "Moonlight-VN-Loopback.exe"
    native.verify_scope(client_profile, receiver, args.receiver_sha256)
    folder.mkdir()
    report.update(host_sha256=args.host_sha256, receiver_sha256=args.receiver_sha256, source_sha256=args.source_sha256,
                  host_endpoints=[], client_endpoints=[], desktop_scope_preserved=True)
    initial = (native.foreground()[0], native.pointer_position())
    with ExitStack() as ports:
        for protocol, sequence in ((socket.SOCK_STREAM, native.TCP), (socket.SOCK_DGRAM, native.UDP)):
            for port in sequence:
                native.local_socket(protocol, port, ports)
    profile, executable, config = native.stage_host(folder, host, args.host_sha256, direct=True, nvenc=args.nvenc)
    with ExitStack() as cleanup:
        secret = secrets.token_hex(16)
        creds = native.launch_owned(executable, (config, "--creds", native.LOGIN, secret), profile,
                                    folder / "credentials.log")
        cleanup.callback(native.stop_window, creds, None)
        credential_deadline = time.monotonic() + 12
        while creds.poll() is None:
            if any(native.windows_ip_endpoints(creds.pid).values()):
                raise RuntimeError("the disposable credential helper opened an IP endpoint")
            if not (profile / "config/sunshine.conf").is_file():
                raise RuntimeError("isolated host profile disappeared")
            try:
                creds.wait(timeout=0.2)
            except subprocess.TimeoutExpired:
                if time.monotonic() > credential_deadline:
                    raise RuntimeError("credential creation exceeded its limit")
        if creds.returncode != 0:
            raise RuntimeError("the scoped credentials command failed")
        game, hwnd, producer = native.create_source(folder, source, cleanup, scaler, report, direct=True,
                                                   gpu_luid=args.gpu_luid, pointer=True, crop=args.crop,
                                                   publish_layout=not args.require_no_layout)
        environment = {
            "VN_SUNSHINE_SOURCE_HWND": str(hwnd), "VN_SUNSHINE_SOURCE_PID": str(game.pid),
            "VN_SUNSHINE_PRODUCER_PID": str(producer.pid), "VN_SUNSHINE_WINDOW_POINTER": "1",
        }
        if args.crop:
            environment["VN_SUNSHINE_WINDOW_POINTER_LAYOUT"] = "1"
        server = native.launch_owned(executable, (config,), profile, folder / "sunshine-console.log", environment)

        def stop_server():
            if server.poll() is None:
                (profile / "stop-lab").touch(exist_ok=True)
                try:
                    server.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    native.stop_window(server, None)
            report["host_exit_code"] = server.returncode

        cleanup.callback(stop_server)

        def observe(client=None):
            native.scoped_host_endpoints(server, report["host_endpoints"])
            if client is not None:
                native.audit_client(client, report["client_endpoints"])
            fg, pid = native.foreground()
            live_pointer = native.pointer_position()
            owned = {server.pid: "host", game.pid: "source", producer.pid: "producer"}
            if client is not None:
                owned[client.pid] = "receiver"
            if fg and pid in owned:
                report["owned_foreground_observed"] = owned[pid]
                raise RuntimeError("an owned component unexpectedly acquired foreground")
            if fg:
                report["desktop_scope_preserved"] &= fg == initial[0]
            else:
                report["foreground_unavailable_snapshots"] = report.get("foreground_unavailable_snapshots", 0) + 1
            report["desktop_scope_preserved"] &= live_pointer == initial[1]
            if server.poll() is not None or game.poll() is not None or producer.poll() is not None:
                report["early_exit_codes"] = {"host": server.poll(), "game": game.poll(), "producer": producer.poll()}
                raise RuntimeError("an owned component lost lifetime or unexpectedly acquired foreground")

        certificate = profile / "config/host-cert.pem"
        wait_for(lambda: certificate.is_file() and server_has_fixture(), "exact native host", 22, observe)
        native.scoped_host_endpoints(server, report["host_endpoints"], listening=True)
        pair_log = folder / "windows-pair.log"
        pair = native.launch_client(client_profile, receiver, ("pair", native.ENDPOINT, "--pin", "5173"), pair_log)
        cleanup.callback(native.stop_window, pair, None)
        wait_for(lambda: authorize_pair(certificate, secret), "one local pairing", 14, lambda: observe(pair))
        if pair.wait(timeout=12) != 0 or "VN_LOOPBACK:pair:success" not in native.read_log(pair_log):
            raise RuntimeError("the exact receiver did not pair")

        stream_log = folder / "windows-stream.log"
        stream = native.launch_client(client_profile, receiver, STREAM, stream_log, mouse=True, enhance=True, host_fit=True)
        cleanup.callback(native.stop_window, stream, None)
        replay(stream, client_profile, stream_log, observe, report, args.require_no_layout)
        source_trace = native.read_log(folder / "source.log")
        trace = native.read_log(profile / "config/sunshine.log")
        mode = "vram-copy" if args.nvenc else "software-readback"
        if (f"VN_SUNSHINE:direct-shared:640x480:{mode}:" not in trace or
                "VN_SUNSHINE:owned-window-capture:" in trace):
            raise RuntimeError("native host did not prove the exact direct texture")
        routed = "VN_SUNSHINE:window-pointer:640x480:1280x720" in trace
        if args.require_no_layout:
            if routed or "VN_SUNSHINE_SOURCE:mouse-" in source_trace:
                raise RuntimeError("missing source layout allowed pointer input")
            report["no_input_without_bound_viewport"] = True
        else:
            matching_game_events(source_trace, report, args.crop)
            if not routed or (args.crop and "VN_SUNSHINE:window-pointer-layout:32,24,288,216" not in trace):
                raise RuntimeError("native host did not prove the requested viewport-bound mouse route")
        observe()
        stop_server()
        if server.returncode or any(native.windows_ip_endpoints(server.pid).values()) or not report["desktop_scope_preserved"]:
            raise RuntimeError("host cleanup or desktop scope failed")
        native.stop_window(game, hwnd)
        if game.returncode != 0 or producer.wait(timeout=8) != 0:
            raise RuntimeError("closing the owned game did not exit its exact detached producer")
    if (any((folder / name).exists() for name in ("bridge-source.vns", "bridge-source.vnv")) or
            any(p.poll() is None for p in (game, producer, pair, stream, server))):
        raise RuntimeError("an exact fixture process or detached texture was not cleaned up")
    report["all_owned_processes_and_texture_closed"] = True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("work", "host", "receiver", "scaler"):
        parser.add_argument(f"--{name}", required=True, type=Path)
    for name in ("host", "receiver", "source"):
        parser.add_argument(f"--{name}-sha256", required=True)
    parser.add_argument("--gpu-luid")
    parser.add_argument("--nvenc", action="store_true")
    parser.add_argument("--crop", action="store_true")
    parser.add_argument("--require-no-layout", action="store_true")
    args = parser.parse_args()
    folder = args.work.resolve()
    if (folder.parent != native.WORKSPACE / "work" or
            not folder.name.startswith("sunshine-windows-host-pointer-") or folder.exists()):
        parser.error("use a fresh named E-drive pointer proof directory")
    if args.nvenc and not args.gpu_luid:
        parser.error("choose the exact NVIDIA producer LUID for the NVENC route")
    if args.gpu_luid and not re.fullmatch(r"\d{1,10},-?\d{1,10}", args.gpu_luid):
        parser.error("use the exact unsigned-low,signed-high DXGI identity")
    if args.require_no_layout and not args.crop:
        parser.error("missing layout is checked only for the cropped route")
    for name in ("host_sha256", "receiver_sha256", "source_sha256"):
        identity = getattr(args, name).lower()
        if not re.fullmatch(r"[0-9a-f]{64}", identity):
            parser.error(f"invalid {name}")
        setattr(args, name, identity)
    report = {"status": "failed", "route": "Windows paired loopback, encoder bars and owned Win32 game window",
              "encoder": "NVENC" if args.nvenc else "x264", "cropped": args.crop, "no_layout_control": args.require_no_layout}
    try:
        run(args, folder, report)
        report["status"] = "pass"
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        report["error"] = str(error)
    if folder.exists():
        (folder / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(report["status"], report.get("error", folder))
    return int(report["status"] != "pass")


if __name__ == "__main__":
    raise SystemExit(main())
