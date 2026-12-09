"""Run only the isolated Windows Moonlight lab against disposable QEMU Sunshine."""

import argparse
from collections import Counter
from contextlib import ExitStack
import ctypes
from ctypes import wintypes
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import socket
import subprocess
import sys
from threading import Event, Lock
import time
from traceback import extract_stack, extract_tb

import loopback_datagram_relay as relay
from guest_loopback import DEBIAN, GENERIC, SETUP_INPUT, WORKSPACE, digest, earlier_video, prepare_guest, windows_ip_endpoints
from host_loopback_sentinel import DENY_PORT, MAC, local_socket, seed_script
from relay_loopback_probe import launch_workers


ENDPOINT = f"{relay.HOST}:{relay.BASE_PORT}"
GAME_PORTS = (57884, 57889, 57910)
TCP_PORTS = (*GAME_PORTS, relay.TCP_HOP)
UDP_PORTS = tuple(port for _, _, port in relay.UDP_CHANNELS)
MARKER = "VN_WIN_GUEST:"
STREAM = (
    "stream", ENDPOINT, "VN Loopback Fixture", "--resolution", "640x480", "--fps", "15",
    "--bitrate", "3000", "--video-codec", "H.264", "--video-decoder", "software",
    "--display-mode", "windowed", "--absolute-mouse", "--no-keep-awake",
    "--no-game-optimization", "--no-vsync", "--capture-system-keys", "never",
)


def verify_scope(profile, executable, expected_hash):
    if not profile.is_relative_to(WORKSPACE / "work") or not profile.name.startswith("moonlight-win-loopback-profile-"):
        raise RuntimeError("use a fresh E-drive lab profile")
    if not all((profile / name).is_file() for name in ("portable.dat", "vn-loopback-profile.dat")):
        raise RuntimeError("the exact disposable lab profile markers are missing")
    if executable.name != "Moonlight-VN-Loopback.exe" or digest(executable, "sha256") != expected_hash:
        raise RuntimeError("unexpected lab Moonlight executable identity")
    qt_settings = profile / "Moonlight Game Streaming Project" / "Moonlight VN Loopback Lab.ini"
    if qt_settings.exists() or any(profile.glob("*.ini")):
        raise RuntimeError("the disposable Moonlight lab settings must start fresh")


def prepare_fresh_profile(source, destination, expected_hash):
    root = WORKSPACE / "work"
    if (source.parent != root or destination.parent != root or not source.name.startswith("moonlight-win-loopback-profile-")
            or not destination.name.startswith("moonlight-win-loopback-profile-") or destination.exists()):
        raise ValueError("use an existing lab binary and a new adjacent profile on E:")
    image = source / "Moonlight-VN-Loopback.exe"
    if digest(image, "sha256") != expected_hash:
        raise ValueError("unexpected Moonlight lab binary")
    destination.mkdir()
    # A previous Qt profile contains a private identity. Only runtime inputs
    # are copied, and this instance will pair into its own empty settings.
    for name in ("iconengines", "imageformats", "networkinformation", "platforms", "qml", "tls", "translations"):
        shutil.copytree(source / name, destination / name)
    for leaf in (*source.glob("*.dll"), image, source / "qt.conf", source / "gamecontrollerdb.txt"):
        shutil.copy2(leaf, destination / leaf.name)
    for name in ("portable.dat", "vn-loopback-profile.dat"):
        (destination / name).touch()


def read_log(file):
    return file.read_text(encoding="utf-8", errors="replace") if file.is_file() else ""


def guest_plan(key, pair_only, mouse_probe, registered_player=False, rotate_receiver=False, projected_pointer=False):
    static = seed_script("unused").split("python3 - <<'PY'", 1)[0]
    return static + """python3 - <<'PY'
import socket
try:
    blocked = socket.create_connection(("10.0.2.2", 38493), timeout=2)
except OSError:
    print("VN_WIN_GUEST:guest-initiation-denied", flush=True)
else:
    blocked.close()
    raise SystemExit("unsafe guest host endpoint access")
PY
systemctl stop avahi-daemon.socket avahi-daemon.service 2>/dev/null || true
test "$(systemctl show -p ActiveState --value avahi-daemon.service)" != active
install -d /mnt/vn-bridge
mount -o ro -L CIDATA /mnt/vn-bridge
__INPUT_SETUP__
runtime=$(runuser -u debian -- mktemp -d /home/debian/vn-host-bridge.XXXXXXXX)
install -m 0600 -o debian -g debian /dev/null "$runtime/relay.key"
printf '%s\n' '__KEY__' >"$runtime/relay.key"
exec runuser -u debian -- env VN_PAIR_ONLY=__PAIR_ONLY__ VN_WINDOW_MOUSE=__WINDOW_MOUSE__ VN_REGISTERED_PLAYER=__PLAYER__ VN_ROTATE_RECEIVER=__ROTATE__ VN_PROJECTED_POINTER=__PROJECT__ sh -c 'cd "$1" && exec sh /mnt/vn-bridge/host_bridge_guest.sh' sh "$runtime"
""".replace("__KEY__", key.hex()).replace("__PAIR_ONLY__", str(int(pair_only))).replace(
        "__WINDOW_MOUSE__", str(int(mouse_probe)),
    ).replace("__PLAYER__", str(int(registered_player))).replace("__ROTATE__", str(int(rotate_receiver))).replace(
        "__PROJECT__", str(int(projected_pointer))).replace("__INPUT_SETUP__", SETUP_INPUT if mouse_probe else "")


class ClientSocketOwner:
    def __init__(self):
        self.process = None
        self.checked = 0.0
        self.udp = set()
        self.lock = Lock()

    def permits(self, sender):
        with self.lock:
            process = self.process
            if process is None or process.poll() is not None:
                return False
            now = time.monotonic()
            if now - self.checked >= 0.2 or sender not in self.udp:
                self.udp = {(row["local"], row["port"]) for row in windows_ip_endpoints(process.pid)["udp4"]}
                self.checked = now
            return sender in self.udp


def launch_client(profile, executable, arguments, log, headless=False, force_sdl=False, enhance=False,
                  mouse=False, artcnn=False, latency_states=0, host_fit=False, desktop_pointer=False, rotate_receiver=False):
    env = os.environ.copy()
    for name in tuple(env):
        if name.upper().startswith(("QT_", "QML", "SDL_", "MOONLIGHT_", "VN_", "VK_", "DXVK_")):
            env.pop(name)
    env["TEMP"] = env["TMP"] = str(profile / "lab-temp")
    Path(env["TEMP"]).mkdir(exist_ok=True)
    env["QML_DISK_CACHE_PATH"] = str(profile / "lab-qml-cache")
    env["QT_QUICK_BACKEND"] = "software"
    env["QT_QPA_PLATFORM"] = "offscreen"
    env["SDL_WINDOW_NO_ACTIVATION_WHEN_SHOWN"] = "1"
    env["SDL_AUDIODRIVER"] = "dummy"
    if headless:
        env["SDL_VIDEODRIVER"] = "dummy"
        env["SDL_RENDER_DRIVER"] = "software"
    if force_sdl:
        env["VN_LAB_FORCE_SDL"] = "1"
    if enhance:
        env["MOONLIGHT_VN_LANCZOS"] = "1"
    if artcnn:
        env["MOONLIGHT_VN_ARTCNN"] = "1"
    if mouse:
        env["VN_LAB_MOUSE"] = "1"
    if desktop_pointer:
        env["VN_LAB_DESKTOP_POINTER"] = "1"
    if rotate_receiver:
        env["VN_LAB_ROTATE_RECEIVER"] = "1"
    if host_fit:
        if not mouse:
            raise ValueError("the exact host-fit case requires the scoped mouse replay")
        env["VN_LAB_HOST_FIT"] = "1"
    if latency_states:
        env["VN_LAB_LATENCY_STATES"] = str(latency_states)
    with log.open("wb") as output:
        return subprocess.Popen(
            [str(executable), *arguments], cwd=profile, env=env, stdin=subprocess.DEVNULL,
            stdout=output, stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW,
        )


def audit_client(client, result):
    endpoints = windows_ip_endpoints(client.pid)
    if len(result) < 1200 and (not result or result[-1] != endpoints):
        result.append(endpoints)
    if endpoints["tcp6"] or endpoints["udp6"]:
        raise RuntimeError("Windows Moonlight created an IPv6 socket")
    if any(row["local"] != relay.HOST for row in endpoints["udp4"]):
        raise RuntimeError("Windows Moonlight opened an unscoped UDP socket")
    if any(row["local"] != relay.HOST or row["remote"] != relay.HOST or
           row["remote_port"] not in GAME_PORTS or row["state"] == 2 for row in endpoints["tcp4"]):
        raise RuntimeError("Windows Moonlight opened an unscoped TCP socket")


def foreground():
    user = ctypes.WinDLL("user32.dll")
    user.GetForegroundWindow.restype = wintypes.HWND
    user.GetWindowThreadProcessId.argtypes = (wintypes.HWND, ctypes.POINTER(wintypes.DWORD))
    window = user.GetForegroundWindow()
    process = wintypes.DWORD()
    if window:
        user.GetWindowThreadProcessId(window, ctypes.byref(process))
    return window, process.value


def pointer_position():
    user = ctypes.WinDLL("user32.dll")
    point = wintypes.POINT()
    if not user.GetPhysicalCursorPos(ctypes.byref(point)):
        return None
    return point.x, point.y


def receiver_window(pid):
    user = ctypes.WinDLL("user32.dll")
    callback_type = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    user.EnumWindows.argtypes = (callback_type, wintypes.LPARAM)
    user.GetWindowThreadProcessId.argtypes = (wintypes.HWND, ctypes.POINTER(wintypes.DWORD))
    user.IsWindowVisible.argtypes = (wintypes.HWND,)
    user.GetClassNameW.argtypes = (wintypes.HWND, wintypes.LPWSTR, ctypes.c_int)
    user.GetWindowTextW.argtypes = (wintypes.HWND, wintypes.LPWSTR, ctypes.c_int)
    windows = []

    @callback_type
    def match(window, _):
        owner = wintypes.DWORD()
        user.GetWindowThreadProcessId(window, ctypes.byref(owner))
        if owner.value == pid and user.IsWindowVisible(window):
            kind = ctypes.create_unicode_buffer(100)
            title = ctypes.create_unicode_buffer(100)
            user.GetClassNameW(window, kind, len(kind))
            user.GetWindowTextW(window, title, len(title))
            if kind.value == "SDL_app" and title.value == "VN Windows Loopback Guest - Moonlight":
                windows.append(window)
        return True

    user.EnumWindows(match, 0)
    if len(windows) != 1:
        raise RuntimeError("could not identify one owned passive SDL receiver window")
    return windows[0]


def sample_receiver_bars(pid, executable, folder, report):
    capture = WORKSPACE / "artifacts" / "moonlight-input-probe" / "OutputCapture.exe"
    window = receiver_window(pid)
    report["windows_receiver_bar_capture_sha256"] = digest(capture, "sha256")
    result = subprocess.run([str(capture), "--sample-lab-moonlight", str(window), str(pid), str(executable)],
                            cwd=folder, stdin=subprocess.DEVNULL, capture_output=True,
                            timeout=6, creationflags=subprocess.CREATE_NO_WINDOW)
    (folder / "windows-receiver-bars.log").write_bytes(result.stdout + result.stderr)
    if result.returncode != 0:
        raise RuntimeError("owned SDL window WGC samples did not prove the visible pillarbox boundaries")
    report["windows_receiver_bar_pixels"] = json.loads(result.stdout)


def drive_mouse(profile, executable, process, serial, trace_file, folder, report, player=None, desktop_pointer=False,
                rotate_receiver=False):
    commands = report["windows_replay_commands"]
    trace = read_log(trace_file)
    wanted = re.findall(r"^VN_WIN_GUEST:input-step-ready:(\d+)$", read_log(serial), re.MULTILINE)
    step = len(commands) + 1
    previous_feedback = len(re.findall(r"VN_LOOPBACK:decoded-and-rendered:\d+:[RGB]", trace))
    if str(step) not in wanted or previous_feedback < min(step, 10):
        return
    if step == 1 and "windows_receiver_bar_pixels" not in report:
        sample_receiver_bars(process.pid, executable, folder, report)
    if player:
        if not player.source:
            player.attach(process, receiver_window(process.pid), executable)
        player.check_geometry()
        if desktop_pointer:
            if "desktop_steps" not in player.report:
                player.sample("R")
                player.report["initial_reading_frame"] = player.report["frames"].pop()
                player.enter_pointer_view()
                (profile / "vn-loopback-os-pointer-ready").touch(exist_ok=False)
            if "VN_LOOPBACK:os-pointer-active" not in trace:
                return
            if player.projected and step == 1:
                if "hover_without_click" not in player.report:
                    player.send_hover()
                if "VN_WIN_GUEST:input-hover:" not in read_log(serial):
                    return
            if rotate_receiver and step == 4 and 'rotation' not in player.report:
                if player.projected:
                    player.sample("R", before_resize=True)
                    player.rotate_during_press()
                else:
                    player.rotate_receiver()
            if (rotate_receiver and player.projected and step == 4 and
                    "VN_WIN_GUEST:input-rotation-canceled:" not in read_log(serial)):
                return
        if step <= 10 and len(player.report["frames"]) < step:
            player.sample("RGBRGBRGBR"[step - 1])
        if desktop_pointer and step < 16 and len(player.report["desktop_steps"]) < step:
            player.send_pointer_step(step)
        if desktop_pointer and player.projected and step == 16:
            if "newer_motion" not in player.report:
                player.send_newer_motion()
            if "VN_WIN_GUEST:input-newer-motion:" not in read_log(serial):
                return
            if "returned_cursor" not in player.report["newer_motion"]:
                player.sample_newer_motion()
    temporary = profile / "vn-loopback-input-step.tmp"
    temporary.write_text(f"{step}\n", encoding="ascii")
    try:
        temporary.replace(profile / "vn-loopback-input-step")
    except PermissionError:
        # The SDL process may be reading the previous step with QFile.
        return
    commands.append(step)


def run(folder, profile, executable, expected_hash, earlier, pair_only, headless, force_sdl, enhance, mouse, report,
        registered_player=False, desktop_pointer=False, rotate_receiver=False, projected_pointer=False):
    verify_scope(profile, executable, expected_hash)
    if mouse and any((profile / name).exists() for name in ("vn-loopback-input-step", "vn-loopback-input-step.tmp", "vn-loopback-os-pointer-ready")):
        raise RuntimeError("input replay requires a fresh scoped command file")
    backing, _ = earlier_video(earlier, "input" if mouse else "video")
    if any(port == 57890 for port in TCP_PORTS):
        raise RuntimeError("the guest configuration UI must remain inaccessible on Windows")
    directory = Path(__file__).resolve().parent
    leaves = (
        "loopback_datagram_relay.py", "relay_loopback_probe.py", "host_bridge_guest.sh", "host_bridge_guest.py",
    )
    if mouse:
        leaves += ("guest_bridge_mouse.py", "guest_input_events.py", "guest_pixels.py")
    payload = {leaf: directory / leaf for leaf in leaves}
    key = secrets.token_bytes(32)
    network = f"user,model=virtio-net-pci,mac={MAC},restrict=on,ipv6=off,net=10.0.2.0/24"
    for port in TCP_PORTS:
        network += f",hostfwd=tcp:{relay.HOST}:{port}-{relay.GUEST}:{port}"
    owner = ClientSocketOwner()
    stop = Event()
    errors, workers, counts, lifecycles = [], [], {}, {}
    qemu = pair = stream = None
    serial = None
    qemu_endpoints = report.setdefault("qemu_endpoints", [])
    pair_endpoints = report.setdefault("windows_pair_endpoints", [])
    stream_endpoints = report.setdefault("windows_stream_endpoints", [])

    with ExitStack() as cleanup:
        with ExitStack() as preflight:
            for port in TCP_PORTS:
                local_socket(socket.SOCK_STREAM, port, preflight)
            for port in UDP_PORTS:
                local_socket(socket.SOCK_DGRAM, port, preflight)
        forbidden = local_socket(socket.SOCK_STREAM, DENY_PORT, cleanup)
        forbidden.listen(1)
        forbidden.setblocking(False)
        args, serial, console = prepare_guest(
            folder, guest_plan(key, pair_only, mouse, registered_player, rotate_receiver, projected_pointer), payload, backing, GENERIC if mouse else DEBIAN, network,
        )
        report["qemu_arguments"] = args
        qemu_console = cleanup.enter_context(console.open("wb"))
        qemu = subprocess.Popen(args, cwd=folder, stdin=subprocess.DEVNULL, stdout=qemu_console,
                                stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW)

        def audit(expect_listeners=False):
            try:
                unwanted, _ = forbidden.accept()
            except BlockingIOError:
                pass
            else:
                unwanted.close()
                raise RuntimeError("guest reached the unforwarded host sentinel")
            endpoints = windows_ip_endpoints(qemu.pid)
            if not qemu_endpoints or qemu_endpoints[-1] != endpoints:
                qemu_endpoints.append(endpoints)
            rows = endpoints["tcp4"]
            if any(endpoints[kind] for kind in ("tcp6", "udp4", "udp6")):
                raise RuntimeError("QEMU created an IP endpoint beyond its fixed TCP ports")
            if any(row["local"] != relay.HOST or row["port"] not in TCP_PORTS or
                   (row["state"] != 2 and row["remote"] != relay.HOST) for row in rows):
                raise RuntimeError("QEMU TCP endpoint failed the exact localhost scope check")
            if expect_listeners and {row["port"] for row in rows if row["state"] == 2} != set(TCP_PORTS):
                raise RuntimeError("a required localhost forwarding listener is absent")
            if pair is not None and pair.poll() is None:
                audit_client(pair, pair_endpoints)
            if stream is not None and stream.poll() is None:
                audit_client(stream, stream_endpoints)

        try:
            deadline = time.monotonic() + 105
            while qemu.poll() is None and time.monotonic() < deadline:
                audit()
                if "VN_WIN_GUEST:guest-host-and-relay-ready" in read_log(serial):
                    break
                time.sleep(0.5)
            else:
                raise RuntimeError("Sunshine and the relay did not become ready")
            audit(expect_listeners=True)

            for channel, _, port in relay.UDP_CHANNELS:
                started = Event()
                counts[channel] = Counter()
                lifecycles[channel] = []
                args = (channel, port, key, owner.permits, stop, started, counts[channel])
                workers.append(launch_workers(errors, relay.host_channel, args, lifecycles[channel]))
                if not started.wait(timeout=5):
                    raise RuntimeError(f"could not authenticate channel {channel}: {errors}")

            pair_log = folder / "windows-pair.log"
            pair = launch_client(profile, executable, ("pair", ENDPOINT, "--pin", "5173"), pair_log)
            deadline = time.monotonic() + 35
            while pair.poll() is None and time.monotonic() < deadline:
                audit()
                time.sleep(0.15)
            report["windows_pair_exit_code"] = pair.poll()
            if pair.poll() != 0 or "VN_LOOPBACK:pair:success" not in read_log(pair_log):
                raise RuntimeError("Windows Moonlight did not complete its isolated PIN pairing")

            if not pair_only:
                player = None
                if registered_player:
                    from player_receiver import RegisteredReceiver
                    player = cleanup.enter_context(RegisteredReceiver(folder, report.setdefault("player", {}), projected_pointer))
                stream_log = folder / "windows-stream.log"
                original_foreground = foreground()[0]
                original_pointer = pointer_position()
                report["foreground_same_on_all_sampled_checks"] = True
                report["physical_cursor_same_on_all_sampled_checks"] = bool(original_pointer)
                stream = launch_client(profile, executable, STREAM, stream_log, headless, force_sdl, enhance, mouse,
                                       desktop_pointer=desktop_pointer, rotate_receiver=rotate_receiver)
                owner.process = stream
                stream_start = time.monotonic()
                deadline = stream_start + (90 if mouse else 35)
                sample_at = time.monotonic()
                report["transport_runtime_samples"] = []
                if mouse:
                    report["windows_replay_commands"] = []
                while stream.poll() is None and time.monotonic() < deadline:
                    audit()
                    guest_log = read_log(serial)
                    failure = re.search(r"^RuntimeError: (.+)$", re.sub(r"\x1b\[[0-9;]*m", "", guest_log), re.MULTILINE)
                    if failure:
                        raise RuntimeError("The streamed fixture stopped: " + failure[1].strip())
                    if qemu.poll() is not None and MARKER + "PASS" not in guest_log.splitlines():
                        raise RuntimeError("The guest stopped before confirming its painted cursor and input")
                    window, process = foreground()
                    if original_foreground != window:
                        report["foreground_same_on_all_sampled_checks"] = False
                    if original_pointer != pointer_position():
                        report["physical_cursor_same_on_all_sampled_checks"] = False
                    if process == stream.pid:
                        if not player or (player.source and player.source != window):
                            raise RuntimeError("the Windows Moonlight lab unexpectedly acquired foreground")
                        if not player.source:
                            player.report["receiver_had_foreground_before_attachment"] = True
                    if errors:
                        raise RuntimeError(f"relay worker error: {errors}")
                    if mouse:
                        drive_mouse(profile, executable, stream, serial, stream_log, folder, report, player, desktop_pointer, rotate_receiver)
                    if time.monotonic() >= sample_at:
                        stacks = sys._current_frames()
                        report["transport_runtime_samples"].append({
                            "elapsed": round(time.monotonic() - stream_start, 2),
                            "channels": {
                                name: {
                                    "counts": dict(counts[channel]),
                                    "frames": [
                                        [Path(frame.filename).name, frame.name, frame.lineno]
                                        for frame in extract_stack(stacks[worker.ident])[-5:]
                                    ] if worker.ident in stacks else [],
                                }
                                for (channel, name, _), worker in zip(relay.UDP_CHANNELS, workers)
                            },
                        })
                        sample_at = time.monotonic() + 1
                    time.sleep(0.16)
                report["windows_stream_exit_code"] = stream.poll()
                trace = read_log(stream_log)
                decoded = re.findall(r"VN_LOOPBACK:decoded-and-rendered:(\d+):([RGB])", trace)
                report["decoded_after_render_call"] = decoded
                sequence = "RGBRGBRGBR" if mouse else "RGBR"
                if stream.poll() != 0 or decoded != [(str(i), color) for i, color in enumerate(sequence, 1)]:
                    raise RuntimeError("Windows Moonlight did not decode and render the expected fixture states")
                colors = []
                for index, *samples in re.findall(r"VN_LOOPBACK:color-samples:(\d+):([\d,]+):([\d,]+):([\d,]+)", trace):
                    colors.append([int(index), [list(map(int, sample.split(","))) for sample in samples]])
                report["three_decoded_samples_per_state"] = colors
                palette = {"R": (219, 47, 47), "G": (47, 219, 47), "B": (47, 47, 219)}
                expected_colors = [palette[color] for color in sequence]
                if len(colors) != len(expected_colors):
                    raise RuntimeError("missing measured RGB values in the Windows renderer trace")
                report["max_rgb_code_error"] = max(
                    abs(actual - expected)
                    for (_, samples), reference in zip(colors, expected_colors)
                    for sample in samples for actual, expected in zip(sample, reference, strict=True)
                )
                if report["max_rgb_code_error"] > 5:
                    raise RuntimeError("decoded fixture colors drifted outside the visible-content tolerance")
                if enhance and "Using VN Lanczos in the Vulkan video renderer" not in trace:
                    raise RuntimeError("Lanczos was requested without a qualifying Vulkan scaling frame")
                if mouse:
                    receipt = "os-step" if desktop_pointer else "input-dispatched"
                    dispatched = re.findall(rf"VN_LOOPBACK:{receipt}:(\d+):(\d+):(\d+)", trace)
                    report["windows_pointer_acknowledgements" if desktop_pointer else "windows_replay_dispatched"] = dispatched
                    complete = [int(step) for step, _, _ in dispatched] == list(range(1, 17))
                    observed = "VN_WIN_GUEST:input:pass" in read_log(serial)
                    if not (complete and observed):
                        raise RuntimeError("incomplete native SDL and guest virtual mouse evidence")
                    if desktop_pointer:
                        buttons = [tuple(map(int, m)) for m in re.findall(r"VN_LOOPBACK:os-button:(\d+):(\d+):(\d+):(\d+)", trace)]
                        wheels = [tuple(map(int, m)) for m in re.findall(r"VN_LOOPBACK:os-wheel:(\d+):(-?\d+):(\d+):(\d+)", trace)]
                        report.update(windows_sdl_button_events=buttons, windows_sdl_wheel_events=wheels)
                        expected = []
                        for cmd in player.report["desktop_steps"][:13]:
                            px, py = cmd["client"]
                            expected.extend([(1, px, py), (0, *cmd['release'])])
                        if player.projected:
                            point = player.report["newer_motion"]["click_client"]
                            expected.extend([(1,*point),(0,*point)])
                            samples = list(player.report["returned_game_cursor"])
                            if "cursor_before_resize" in player.report:
                                samples.append(player.report["cursor_before_resize"])
                            click_samples = [sample for sample in samples if "physical_click" in sample]
                            if sorted(sample["step"] for sample in click_samples) != list(range(1,10)):
                                raise RuntimeError("Each target requires a measured Windows click in its original orientation")
                            player.report["pointer_accuracy"] = {
                                "physical_clicks": len(click_samples),
                                "max_desktop_click_to_visible_hotspot_px": max(sample["screen_error"] for sample in click_samples),
                                "max_theoretical_position_to_visible_hotspot_px": max(sample["enlarged"]["error"] for sample in samples),
                                "distance": "maximum absolute error on either axis, in physical output pixels",
                            }
                        expected_wheels = [(sign, *cmd['client']) for sign, cmd in zip((1, -1), player.report['desktop_steps'][13:15], strict=True)]
                        if ([row[1:] for row in buttons] != expected or [row[1:] for row in wheels] != expected_wheels
                                or any(row[0] == 0x7FFE564E for row in buttons + wheels)):
                            raise RuntimeError("the receiver's Windows SDL event coordinates did not match the OS pointer steps")
                    if player:
                        if len(player.report["frames"]) != 10:
                            raise RuntimeError("missing an enlarged presentation state")
                        player.receiver_closed()
                if not counts[1]["toward_receiver"] or not counts[2]["toward_receiver"]:
                    raise RuntimeError("the Windows video/control directions were not verified")

            deadline = time.monotonic() + 32
            while qemu.poll() is None and time.monotonic() < deadline:
                audit()
                time.sleep(0.25)
            report["qemu_exit_code"] = qemu.poll()
            expected = MARKER + ("PASS-PAIR-ONLY" if pair_only else "PASS")
            if qemu.poll() != 0 or expected not in read_log(serial).splitlines():
                raise RuntimeError("guest proof or guest-poweroff gate failed")
        finally:
            stop.set()
            for process in (pair, stream, qemu):
                if process is not None and process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=4)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait(timeout=4)
            for worker in workers:
                worker.join(timeout=4.5)
            report["windows_transport_datagrams"] = {name: dict(counts.get(channel, {}))
                                                     for channel, name, _ in relay.UDP_CHANNELS}
            report["transport_worker_errors"] = errors
            report["transport_worker_lifecycles"] = {name: lifecycles.get(channel, ())
                                                      for channel, name, _ in relay.UDP_CHANNELS}
            report["guest_markers"] = [line for line in read_log(serial).splitlines() if line.startswith(MARKER)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--profile", type=Path, required=True)
    parser.add_argument("--fresh-profile-from", type=Path,
                        help="Copy the pinned lab runtime to a new profile and pair with a new identity")
    parser.add_argument("--sha256", required=True)
    parser.add_argument("--video-result", type=Path, required=True)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--pair-only", action="store_true")
    mode.add_argument("--render-window", action="store_true")
    mode.add_argument("--diagnose-headless", action="store_true")
    renderer = parser.add_mutually_exclusive_group()
    renderer.add_argument("--force-sdl", action="store_true")
    renderer.add_argument("--enhance", action="store_true")
    parser.add_argument("--mouse-probe", action="store_true")
    parser.add_argument("--registered-player", action="store_true",
                        help="Enlarge only the foreground lab receiver and capture each decoded state from the registered output")
    parser.add_argument("--desktop-pointer", action="store_true",
                        help="Use scoped Windows absolute mouse input on the receiver through the registered player")
    parser.add_argument("--rotate-receiver", action="store_true",
                        help="Resize the owned receiver from 1280x720 to 720x960 after its first three native clicks")
    parser.add_argument("--projected-pointer", action="store_true",
                        help="Send all Windows input to the enlarged receiver without changing player view")
    args = parser.parse_args()
    if args.rotate_receiver and not args.desktop_pointer:
        parser.error("--rotate-receiver requires --desktop-pointer")
    if args.projected_pointer and not args.desktop_pointer:
        parser.error("--projected-pointer requires --desktop-pointer")
    if (args.force_sdl or args.enhance) and args.pair_only:
        parser.error("renderer diagnostics require a stream")
    if args.mouse_probe and not args.render_window:
        parser.error("mouse replay requires the visible, verified own SDL window")
    if args.registered_player and not args.mouse_probe:
        parser.error("registered output observation requires the owned, state-driven receiver")
    if args.desktop_pointer and not args.registered_player:
        parser.error("the Windows pointer case requires the registered player and its owned receiver")
    folder = args.work.resolve()
    if not folder.is_relative_to(WORKSPACE / "work") or folder.exists():
        parser.error("use a fresh proof folder under E:\\VN-Upscaler\\work")
    if not re.fullmatch("[0-9a-fA-F]{64}", args.sha256):
        parser.error("pass the exact built Windows lab executable SHA-256")
    profile = args.profile.resolve()
    if args.fresh_profile_from:
        prepare_fresh_profile(args.fresh_profile_from.resolve(strict=True), profile, args.sha256.lower())
    profile = profile.resolve(strict=True)
    executable = profile / "Moonlight-VN-Loopback.exe"
    result = {
        "status": "fail",
        "phase": "pair-only" if args.pair_only else "diagnose-headless" if args.diagnose_headless else "render-window",
        "windows_lab_executable": str(executable),
        "windows_lab_sha256": args.sha256.lower(),
        "windows_tcp_hostfwd": list(TCP_PORTS),
        "video_transport": "GameStream datagrams over authenticated loopback TCP hop, none sent directly through Slirp UDP",
        "physical_windows_input": ("Windows absolute input on enlarged receiver picture" if args.projected_pointer else
                                   "Windows SendInput on the verified receiver" if args.desktop_pointer else
                                   "owned caption activation if required" if args.registered_player else False),
        "force_sdl_diagnostic": args.force_sdl or args.diagnose_headless,
        "enhancer_requested": args.enhance,
        "synthetic_windows_sdl_input": args.mouse_probe and not args.desktop_pointer,
    }
    try:
        run(folder, profile, executable, args.sha256.lower(), args.video_result,
            args.pair_only, args.diagnose_headless, args.force_sdl or args.diagnose_headless,
            args.enhance, args.mouse_probe, result, args.registered_player, args.desktop_pointer, args.rotate_receiver,
            args.projected_pointer)
        result["status"] = "pass"
    except Exception as error:
        result["error"] = str(error)
        result["failure_site"] = [f"{Path(f.filename).name}:{f.lineno} {f.name}" for f in extract_tb(error.__traceback__)]
    if folder.exists():
        (folder / "result.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print(result["status"], result.get("error", str(folder)))
    return 0 if result["status"] == "pass" else 1


if __name__ == "__main__":
    raise SystemExit(main())
