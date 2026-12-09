"""Prove the three fixed lab UDP channels across restricted QEMU TCP hostfwd."""

import argparse
from collections import Counter
from contextlib import ExitStack
import json
from pathlib import Path
import secrets
import select
import socket
import subprocess
import sys
from threading import Event, Thread
import time

import loopback_datagram_relay as relay


DENY_PORT = 38493
REQUESTS = (b"one", bytes(range(256)) * 8, b"three")


def launch_workers(errors, target, arguments, lifecycle=None):
    def run():
        if lifecycle is not None:
            lifecycle.append((round(time.monotonic(), 3), "started"))
        try:
            target(*arguments)
        except EOFError:
            if lifecycle is not None:
                lifecycle.append((round(time.monotonic(), 3), "tcp-eof"))
            return
        except Exception as error:
            errors.append(str(error))
        finally:
            if lifecycle is not None:
                lifecycle.append((round(time.monotonic(), 3), "ended"))

    worker = Thread(target=run, daemon=True)
    worker.start()
    return worker


def guest_probe(key, sustained=False):
    try:
        blocked = socket.create_connection(("10.0.2.2", DENY_PORT), timeout=1.5)
    except OSError:
        print("VN_RELAY:guest-initiation-denied", flush=True)
    else:
        blocked.close()
        raise RuntimeError("guest could reach a different host loopback socket")

    stop = Event()
    errors = []
    workers = []
    expected = {channel for channel, _, _ in relay.UDP_CHANNELS}
    sent, counts, worker_states = Counter(), {}, {}
    requests = REQUESTS * (4 if sustained else 1)
    total = len(requests) * len(expected)
    with ExitStack() as cleanup:
        targets = {}
        for channel, _, port in relay.UDP_CHANNELS:
            if sustained and channel == 3:
                continue
            target = cleanup.enter_context(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
            target.bind((relay.GUEST, port))
            targets[target] = channel
        listener = cleanup.enter_context(socket.socket())
        listener.bind((relay.GUEST, relay.TCP_HOP))
        listener.settimeout(18)
        listener.listen(4)
        print("VN_RELAY:ready", flush=True)
        for _ in range(len(expected) + 2):
            connection, sender = listener.accept()
            connection.settimeout(3)
            try:
                if sender[0] != "10.0.2.2":
                    raise ValueError("unknown guest TCP peer")
                channel = relay.authenticate_guest(connection, key, expected)
            except (ValueError, EOFError, TimeoutError):
                connection.close()
                print("VN_RELAY:authentication-rejected", flush=True)
                continue
            expected.remove(channel)
            connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            counts[channel] = Counter()
            worker_states[channel] = []
            workers.append(launch_workers(errors, relay.guest_channel,
                                          (channel, connection, stop, counts[channel]), worker_states[channel]))
            if not expected:
                break
        if expected:
            raise RuntimeError("not all three fixed channels authenticated")
        listener.close()
        if sustained:
            print("VN_RELAY:audio-deliberately-absent", flush=True)
            deadline = time.monotonic() + 8
            while not counts[3]["udp_peer_refused"] and time.monotonic() < deadline:
                time.sleep(0.02)
            if counts[3]["udp_peer_refused"] != 1:
                raise RuntimeError("expected one scoped UDP refusal on the absent guest audio port")
            channel, _, port = relay.UDP_CHANNELS[2]
            target = cleanup.enter_context(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
            target.bind((relay.GUEST, port))
            targets[target] = channel
            print("VN_RELAY:audio-refusal-recovered", flush=True)
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline and sum(sent.values()) < total:
            readable, _, _ = select.select(tuple(targets), (), (), 0.25)
            for handle in readable:
                datagram, sender = handle.recvfrom(relay.MAX_PACKET + 1)
                channel = targets[handle]
                if sender[0] != relay.GUEST or datagram != requests[sent[channel]]:
                    raise RuntimeError(f"wrong data or peer on guest channel {channel}")
                handle.sendto(datagram, sender)
                sent[channel] += 1
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline and sum(row["toward_windows"] for row in counts.values()) < total:
            time.sleep(0.05)
        stop.set()
        for worker in workers:
            worker.join(timeout=2)
    if errors or sum(sent.values()) != total or any(row["toward_windows"] != len(requests) for row in counts.values()):
        raise RuntimeError(f"incomplete guest relay observations: {counts}, {errors}, {worker_states}")
    print(f"VN_RELAY:authenticated-round-trips:video={len(requests)}:control={len(requests)}:audio={len(requests)}", flush=True)
    print("VN_RELAY:PASS", flush=True)


def host_probe(folder, report, sustained=False):
    from guest_loopback import DEBIAN, prepare_guest, windows_ip_endpoints
    from host_loopback_sentinel import MAC, local_socket, seed_script

    key = secrets.token_bytes(32)
    static_setup = seed_script("unused").split("python3 - <<'PY'", 1)[0]
    script = static_setup + """install -d /mnt/vn-relay
mount -o ro -L CIDATA /mnt/vn-relay
cd /mnt/vn-relay
umask 077
printf '%s\n' '__KEY__' >/run/vn-relay-key
python3 -B relay_loopback_probe.py --guest-key-file /run/vn-relay-key __SUSTAINED__
""".replace("__KEY__", key.hex()).replace("__SUSTAINED__", "--sustained" if sustained else "")
    network = (
        f"user,model=virtio-net-pci,mac={MAC},restrict=on,ipv6=off,net=10.0.2.0/24"
        f",hostfwd=tcp:{relay.HOST}:{relay.TCP_HOP}-{relay.GUEST}:{relay.TCP_HOP}"
    )
    directory = Path(__file__).resolve().parent
    payload = {leaf: directory / leaf for leaf in ("relay_loopback_probe.py", "loopback_datagram_relay.py")}
    with ExitStack() as cleanup:
        with ExitStack() as preflight:
            local_socket(socket.SOCK_STREAM, relay.TCP_HOP, preflight)
            for _, _, port in relay.UDP_CHANNELS:
                local_socket(socket.SOCK_DGRAM, port, preflight)
        forbidden = local_socket(socket.SOCK_STREAM, DENY_PORT, cleanup)
        forbidden.listen(1)
        forbidden.setblocking(False)
        qemu, serial, console = prepare_guest(folder, script, payload, DEBIAN, DEBIAN, network)
        report["qemu_arguments"] = qemu
        log = cleanup.enter_context(console.open("wb"))
        child = subprocess.Popen(
            qemu, cwd=folder, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT,
            creationflags=subprocess.CREATE_NO_WINDOW,
        )

        def audit(expect_listener=False):
            try:
                unwanted, _ = forbidden.accept()
            except BlockingIOError:
                pass
            else:
                unwanted.close()
                raise RuntimeError("guest reached the unforwarded host sentinel")
            endpoints = windows_ip_endpoints(child.pid)
            rows = endpoints["tcp4"]
            report["qemu_endpoints"].append(endpoints)
            if any(endpoints[kind] for kind in ("tcp6", "udp4", "udp6")):
                raise RuntimeError("QEMU created an IP socket outside the single TCP hop")
            if any(row["local"] != relay.HOST or row["port"] != relay.TCP_HOP
                   or (row["state"] != 2 and row["remote"] != relay.HOST) for row in rows):
                raise RuntimeError("QEMU TCP hop endpoint failed the exact scope check")
            if expect_listener and not any(row["state"] == 2 for row in rows):
                raise RuntimeError("the exact localhost TCP hop listener is absent")

        stop = Event()
        errors, workers, counts, worker_states = [], [], {}, {}
        try:
            deadline = time.monotonic() + 120
            while child.poll() is None and time.monotonic() < deadline:
                audit()
                if serial.is_file() and "VN_RELAY:ready" in serial.read_text(encoding="utf-8", errors="replace"):
                    break
                time.sleep(1)
            else:
                raise RuntimeError("framed guest relay did not reach ready")
            audit(expect_listener=True)

            with socket.create_connection((relay.HOST, relay.TCP_HOP), timeout=3, source_address=(relay.HOST, 0)) as wrong:
                try:
                    relay.authenticate_host(wrong, b"0" * 32, relay.UDP_CHANNELS[0][0])
                except (EOFError, ConnectionResetError):
                    report["invalid_authentication_rejected"] = True
                else:
                    raise RuntimeError("unknown credentials unexpectedly authenticated")

            peer = local_socket(socket.SOCK_DGRAM, 0, cleanup)
            peer.settimeout(3)
            peer_address = peer.getsockname()
            for channel, _, port in relay.UDP_CHANNELS:
                started = Event()
                counts[channel] = Counter()
                worker_states[channel] = []
                args = (channel, port, key, lambda sender: sender == peer_address, stop, started, counts[channel])
                workers.append(launch_workers(errors, relay.host_channel, args, worker_states[channel]))
                if not started.wait(timeout=5):
                    raise RuntimeError(f"channel {channel} did not authenticate: {errors}")
            report["bound_proxy_peer"] = peer_address
            audit()
            if sustained:
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline:
                    if "VN_RELAY:audio-deliberately-absent" in serial.read_text(encoding="utf-8", errors="replace"):
                        break
                    time.sleep(0.05)
                else:
                    raise RuntimeError("synthetic late audio-pin test did not arm")
                _, _, audio_port = relay.UDP_CHANNELS[2]
                peer.sendto(b"intentionally-early-audio-ping", (relay.HOST, audio_port))
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline:
                    if "VN_RELAY:audio-refusal-recovered" in serial.read_text(encoding="utf-8", errors="replace"):
                        break
                    time.sleep(0.05)
                else:
                    raise RuntimeError("the fixed audio channel did not survive UDP refusal")
                time.sleep(4)
            for request in REQUESTS * (4 if sustained else 1):
                for channel, _, port in relay.UDP_CHANNELS:
                    peer.sendto(request, (relay.HOST, port))
                    response, sender = peer.recvfrom(relay.MAX_PACKET + 1)
                    if response != request or sender != (relay.HOST, port):
                        raise RuntimeError(f"datagram or source port changed for channel {channel}")
                if sustained:
                    time.sleep(0.5)
            if child.wait(timeout=20) != 0:
                raise RuntimeError("guest relay did not shut down cleanly")
            audit()
        finally:
            stop.set()
            if child.poll() is None:
                child.kill()
                child.wait()
            for worker in workers:
                worker.join(timeout=4.5)
            report["per_channel"] = {str(key): dict(value) for key, value in counts.items()}
            report["worker_errors"] = errors
            report["worker_lifecycles"] = worker_states
            if serial.is_file():
                report["guest_markers"] = [
                    line for line in serial.read_text(encoding="utf-8", errors="replace").splitlines()
                    if line.startswith("VN_RELAY:")
                ]
        if errors or "VN_RELAY:PASS" not in report.get("guest_markers", ()):
            raise RuntimeError("incomplete guest and host relay evidence")


def self_test():
    key = b"1" * 32
    left, right = socket.socketpair()
    with left, right:
        left.settimeout(2)
        right.settimeout(2)
        accepted = []

        def meet():
            accepted.append(relay.authenticate_guest(right, key, {1, 2, 3}))

        waiter = Thread(target=meet)
        waiter.start()
        relay.authenticate_host(left, key, 2)
        waiter.join(timeout=2)
        assert accepted == [2]
        for packet in (b"x", REQUESTS[1]):
            relay.send_frame(left, packet)
            assert relay.read_frame(right) == packet
        for length in (0, relay.MAX_PACKET + 1):
            left.sendall(relay.LENGTH.pack(length))
            try:
                relay.read_frame(right)
            except ValueError:
                continue
            raise RuntimeError("invalid frame length accepted by the lab protocol")

    left, right = socket.socketpair()
    with left, right:
        hello = relay.HELLO.pack(relay.MAGIC, 2, b"0" * 16)
        left.sendall(hello + relay.tag(b"2" * 32, b"host", hello))
        try:
            relay.authenticate_guest(right, key, {1, 2, 3})
        except ValueError:
            pass
        else:
            raise RuntimeError("incorrect lab key authenticated")
    print("fixed channel authentication and framing passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_mutually_exclusive_group(required=True)
    modes.add_argument("--work", type=Path)
    modes.add_argument("--guest-key-file", type=Path)
    modes.add_argument("--self-test", action="store_true")
    parser.add_argument("--sustained", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        self_test()
        return 0
    if args.guest_key_file is not None:
        if args.guest_key_file != Path("/run/vn-relay-key"):
            parser.error("expected the fixed guest-only key file")
        key = bytes.fromhex(args.guest_key_file.read_text(encoding="ascii").strip())
        if len(key) != 32:
            parser.error("expected the test envelope's fixed-size key")
        guest_probe(key, args.sustained)
        return 0
    work = args.work.resolve()
    if work.drive.casefold() != "e:" or work.exists() or "," in str(work):
        parser.error("choose a fresh E-drive folder without commas")
    report = {"status": "fail", "route": "three fixed UDP channels over an authenticated TCP hop",
              "streaming_programs_started": False, "qemu_endpoints": []}
    try:
        host_probe(work, report, args.sustained)
        report["status"] = "pass"
    except Exception as error:
        report["error"] = str(error)
    finally:
        work.mkdir(parents=True, exist_ok=True)
        result = work / "result.json"
        result.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(f"{report['status']}. Evidence: {result}")
    return report["status"] != "pass"


if __name__ == "__main__":
    sys.exit(main())
