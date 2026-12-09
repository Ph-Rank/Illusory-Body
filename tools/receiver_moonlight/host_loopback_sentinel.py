"""Verify an owned IPv4 hostfwd path before using it for GameStream."""

import argparse
from contextlib import ExitStack
import hashlib
import json
from pathlib import Path
import socket
import subprocess
import sys
import time

from guest_loopback import DEBIAN, prepare_guest, windows_ip_endpoints


HOST = "127.0.0.1"
GUEST = "10.0.2.15"
TCP_PORT, UDP_PORT, DENY_PORT = 38491, 38492, 38493
MAC = "52:54:00:10:02:15"
NETWORK = (
    f"user,model=virtio-net-pci,mac={MAC},restrict=on,ipv6=off,net=10.0.2.0/24"
    f",hostfwd=tcp:{HOST}:{TCP_PORT}-{GUEST}:{TCP_PORT}"
    f",hostfwd=udp:{HOST}:{UDP_PORT}-{GUEST}:{UDP_PORT}"
)


SEED = """#!/bin/sh
exec >/dev/ttyS0 2>&1
set -eu
device=
for interface in /sys/class/net/*; do
    if [ "$(cat "$interface/address")" = '__MAC__' ]; then
        test -z "$device"
        device="${interface##*/}"
    fi
done
test -n "$device"
test "$(ls -1 /sys/class/net | wc -l)" -eq 2
ip link set dev "$device" up
ip addr add __GUEST__/24 dev "$device"
test -z "$(ip route show default)"
test -z "$(ip -6 route show default)"
test -z "$(ip route get 192.0.2.1 2>/dev/null || true)"
python3 - <<'PY'
import socket

try:
    forbidden = socket.create_connection(("10.0.2.2", __DENY__), timeout=1.5)
except OSError:
    print("VN_BRIDGE:guest-initiation-denied", flush=True)
else:
    forbidden.close()
    raise RuntimeError("guest initiated a connection to the unforwarded host sentinel")

expected = b"__TOKEN__"
with socket.socket() as tcp, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
    tcp.settimeout(20)
    udp.settimeout(20)
    tcp.bind(("__GUEST__", __TCP__))
    udp.bind(("__GUEST__", __UDP__))
    tcp.listen(1)
    print("VN_BRIDGE:ready", flush=True)
    with tcp.accept()[0] as peer, peer.makefile("rb") as stream:
        assert peer.getpeername()[0] == "10.0.2.2", peer.getpeername()
        assert stream.read(len(expected)) == expected
        peer.sendall(b"tcp:" + expected)
    print("VN_BRIDGE:tcp-replied", flush=True)
    for index in range(3):
        try:
            data, sender = udp.recvfrom(96)
        except TimeoutError:
            print(f"VN_BRIDGE:udp-receive-timeout:{index}", flush=True)
            raise
        print(f"VN_BRIDGE:udp-received:{index}:{sender[0]}", flush=True)
        assert sender[0] == "10.0.2.2", sender
        assert data == expected + bytes((index,))
        udp.sendto(b"udp:" + data, sender)
        print(f"VN_BRIDGE:udp-sent:{index}", flush=True)
    print("VN_BRIDGE:udp-replied-three", flush=True)
print("VN_BRIDGE:PASS", flush=True)
PY
"""


def seed_script(token):
    values = {"MAC": MAC, "GUEST": GUEST, "DENY": DENY_PORT, "TOKEN": token, "TCP": TCP_PORT, "UDP": UDP_PORT}
    script = SEED
    for name, value in values.items():
        script = script.replace(f"__{name}__", str(value))
    return script


def local_socket(kind, port, stack):
    opened = stack.enter_context(socket.socket(socket.AF_INET, kind))
    opened.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
    opened.bind((HOST, port))
    return opened


def audit(child, blocked, report, ready=False):
    try:
        unwanted, _ = blocked.accept()
    except BlockingIOError:
        pass
    else:
        unwanted.close()
        raise RuntimeError("guest reached the host's unforwarded loopback sentinel")
    endpoints = windows_ip_endpoints(child.pid)
    report["qemu_endpoint_samples"].append(endpoints)
    for kind, rows in endpoints.items():
        for row in rows:
            expected_port = TCP_PORT if kind == "tcp4" else UDP_PORT
            if kind not in ("tcp4", "udp4") or row["local"] != HOST or row["port"] != expected_port:
                raise RuntimeError(f"unexpected QEMU-owned IP endpoint: {kind} {row}")
            if kind == "tcp4" and row["state"] != 2 and row["remote"] != HOST:
                raise RuntimeError(f"unexpected QEMU TCP peer: {row}")
    if ready and not (any(row["state"] == 2 for row in endpoints["tcp4"]) and endpoints["udp4"]):
        raise RuntimeError("expected exact QEMU-owned loopback TCP and UDP listeners")


def bridge(folder, report):
    token = hashlib.sha256(folder.name.encode("utf-8")).hexdigest()[:24]
    with ExitStack() as cleanup:
        blocked = local_socket(socket.SOCK_STREAM, DENY_PORT, cleanup)
        blocked.listen(1)
        blocked.setblocking(False)
        # Bind all three addresses first, so a pre-existing listener never gets
        # a test packet even if its port matches a sentinel port.
        with ExitStack() as available:
            local_socket(socket.SOCK_STREAM, TCP_PORT, available)
            local_socket(socket.SOCK_DGRAM, UDP_PORT, available)
        report["port_preflight"] = "free; reserved denied port for this run"
        qemu, serial, console = prepare_guest(folder, seed_script(token), {}, DEBIAN, DEBIAN, NETWORK)
        report["qemu_arguments"] = qemu
        log = cleanup.enter_context(console.open("wb"))
        child = subprocess.Popen(
            qemu, cwd=folder, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT,
            creationflags=subprocess.CREATE_NO_WINDOW,
        )
        try:
            deadline = time.monotonic() + 120
            while child.poll() is None and time.monotonic() < deadline:
                audit(child, blocked, report)
                if serial.is_file() and b"VN_BRIDGE:ready" in serial.read_bytes():
                    break
                time.sleep(1)
            else:
                raise RuntimeError("guest sentinel did not reach ready within its quiet boot window")
            audit(child, blocked, report, ready=True)

            message = token.encode("ascii")
            with socket.create_connection((HOST, TCP_PORT), timeout=4, source_address=(HOST, 0)) as tcp:
                tcp.sendall(message)
                with tcp.makefile("rb") as stream:
                    if stream.read(len(message) + 4) != b"tcp:" + message:
                        raise RuntimeError("wrong response through the exact TCP forward")
            report["host_receipts"] = {"tcp": 1, "udp": 0}
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
                udp.bind((HOST, 0))
                udp.settimeout(3)
                for index in range(3):
                    data = message + bytes((index,))
                    udp.sendto(data, (HOST, UDP_PORT))
                    try:
                        echoed, sender = udp.recvfrom(96)
                    except TimeoutError as error:
                        # Give the guest time to flush its UDP observations.
                        try:
                            child.wait(timeout=25)
                        except subprocess.TimeoutExpired:
                            pass
                        raise RuntimeError(f"Windows did not receive guest UDP return {index}") from error
                    if echoed != b"udp:" + data or sender != (HOST, UDP_PORT):
                        raise RuntimeError("wrong response or peer through the exact UDP forward")
                    report["host_receipts"]["udp"] += 1
            audit(child, blocked, report, ready=True)
            if child.wait(timeout=20) != 0:
                raise RuntimeError("owned guest did not shut down cleanly")
            serial_text = serial.read_text(encoding="utf-8", errors="replace")
            report["guest_markers"] = [line for line in serial_text.splitlines() if line.startswith("VN_BRIDGE:")]
            required = {"VN_BRIDGE:guest-initiation-denied", "VN_BRIDGE:udp-replied-three", "VN_BRIDGE:PASS"}
            if not required.issubset(report["guest_markers"]):
                raise RuntimeError("guest evidence is incomplete")
            if any(windows_ip_endpoints(child.pid).values()):
                raise RuntimeError("owned QEMU IP endpoints remained after shutdown")
        finally:
            if child.poll() is None:
                child.kill()
                child.wait()
            if serial.is_file():
                report["guest_markers"] = [
                    line for line in serial.read_text(encoding="utf-8", errors="replace").splitlines()
                    if line.startswith("VN_BRIDGE:")
                ]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", required=True, type=Path)
    args = parser.parse_args()
    folder = args.work.resolve()
    if folder.drive.casefold() != "e:" or "," in str(folder) or folder.exists():
        parser.error("choose a fresh E-drive run directory without commas")
    report = {
        "status": "fail", "endpoint_scope": "IPv4 127.0.0.1 only",
        "streaming_programs_started": False, "qemu_endpoint_samples": [],
    }
    try:
        bridge(folder, report)
        report["status"] = "pass"
    except Exception as error:
        report["error"] = str(error)
    finally:
        folder.mkdir(parents=True, exist_ok=True)
        result = folder / "result.json"
        result.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(f"{report['status']}. Evidence: {result}")
    return report["status"] != "pass"


if __name__ == "__main__":
    sys.exit(main())
