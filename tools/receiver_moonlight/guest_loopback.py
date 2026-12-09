"""Run the no-NIC guest preflight through a serial-only, portable QEMU."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import ctypes as C
from ctypes import wintypes as W
import hashlib
import io
import json
import lzma
from pathlib import Path, PurePosixPath
import re
import socket
import struct
import subprocess
import sys
from textwrap import indent
import time
from urllib.parse import quote, unquote


WORKSPACE = Path(r"E:\VN-Upscaler")
DEPS = WORKSPACE / "work" / "guest-loopback-deps"
QEMU_DIR = DEPS / "qemu-w64-20260811" / "portable"
DEBIAN = DEPS / "debian-trixie" / "debian-13-genericcloud-amd64.qcow2"
BOOT = DEBIAN.parent / "inspect" / "boot"
KERNEL = BOOT / "vmlinuz-6.12.118+deb13-cloud-amd64"
INITRD = BOOT / "initrd.img-6.12.118+deb13-cloud-amd64"
GENERIC = DEPS / "debian-generic" / "debian-13-generic-amd64-20261130-2678.qcow2"
GENERIC_BOOT = GENERIC.parent / "inspect" / "boot"
GENERIC_KERNEL = GENERIC_BOOT / "vmlinuz-6.12.118+deb13-amd64"
GENERIC_INITRD = GENERIC_BOOT / "initrd.img-6.12.118+deb13-amd64"
ISO_BUILDER = DEPS / "iso-builder" / "python"
MIRROR = DEPS / "deb-mirror"
SUNSHINE = DEPS / "release" / "sunshine_2026.914.233613-1+debiantrixie_amd64.deb"
MOONLIGHT = DEPS / "release" / "Moonlight-6.2.0-x86_64.AppImage"
DEBIAN_SHA512 = (
    "f5bb8e84eb2b99de53f38b2cfaad68364bdcebace3007235c367678f03b628d18b09fc"
    "20ee214c25c85a6f3e6eb4cdb68fce9978337e8939ca1f35d76ecf8407"
)
GENERIC_SHA512 = (
    "34df5beb4e112480ee30c205083cc0890ca2b9f27471b15dcf183799c3c5a547ce0"
    "b5fa75fcf1447a353ba077a9da1fee2820ef147027a977c57ffc3f8fe7af0"
)
PINNED_SHA256 = {
    QEMU_DIR / "qemu-system-x86_64.exe": "47d57a6072e0bb3bd98f87926eb129eb1736dfe818c67b3b81ef7ce4edd0b3cd",
    QEMU_DIR / "qemu-img.exe": "9d930582d0d574bb106d89982c547688e10b8f356192d302cc3d0ae4e8674534",
    SUNSHINE: "a86f858cbae57f60ecebd445402ee0295c1c057b857bd45d44c2ea2d255cbbfb",
    MOONLIGHT: "787b0dcbd42ae90620e76fb8d77d7c441ba6473a91c2d7fc3a0fc2466f992437",
}
BOOT_ASSETS = {
    DEBIAN: {
        "digest": DEBIAN_SHA512,
        "root_id": "1593293c-a732-44cd-acdb-651f97532215",
        "kernel": (KERNEL, "fd09ba2d352b222ed9dc5e5446d434b821d5b7eae0ba030cdd078e903a85cfb9"),
        "initrd": (INITRD, "e69e59d1c9f111563cd2efb194809f517747769e6a07818a5dc7f7271ab18aab"),
    },
    GENERIC: {
        "digest": GENERIC_SHA512,
        "root_id": "9c59b48e-60ed-4f25-b1db-4229190b622f",
        "kernel": (GENERIC_KERNEL, "f080f76ab2012d27d408635dab803f4cda43f706639c8f98515702762df60b2d"),
        "initrd": (GENERIC_INITRD, "5b77c9793af584eaa0ff5fe3d9d0e03be4fb40dc58141e7eb1f892b6053eb033"),
    },
}
PREFIX = "VN_GUEST"
TOOLS = Path(__file__).resolve().parent


def digest(path, algorithm):
    with path.open("rb") as file:
        return hashlib.file_digest(file, algorithm).hexdigest()


def windows_ip_endpoints(process_id):
    """Read Windows TCP and UDP endpoints of one owned child process."""
    iphelper = C.WinDLL("iphlpapi.dll")
    result = {}
    tables = (
        # Label, API, address family, table type, row size, local address and
        # port offsets, then the TCP peer address, peer port and state offsets.
        ("tcp4", "GetExtendedTcpTable", socket.AF_INET, 5, 24, 4, 8, 12, 16, 0),
        ("tcp6", "GetExtendedTcpTable", socket.AF_INET6, 5, 56, 0, 20, 24, 44, 48),
        ("udp4", "GetExtendedUdpTable", socket.AF_INET, 1, 12, 0, 4, None, None, None),
        ("udp6", "GetExtendedUdpTable", socket.AF_INET6, 1, 28, 0, 20, None, None, None),
    )
    for label, name, family, table_type, row_bytes, local_addr, local_port, peer_addr, peer_port, state in tables:
        get_table = getattr(iphelper, name)
        get_table.argtypes = (C.c_void_p, C.POINTER(W.DWORD), W.BOOL, W.ULONG, W.ULONG, W.ULONG)
        get_table.restype = W.DWORD
        size = W.DWORD()
        status = get_table(None, C.byref(size), False, family, table_type, 0)
        for _ in range(4):
            if status != 122:  # ERROR_INSUFFICIENT_BUFFER
                break
            buffer = C.create_string_buffer(size.value)
            status = get_table(buffer, C.byref(size), False, family, table_type, 0)
            if status == 0:
                rows = struct.unpack_from("<I", buffer)[0]
                if 4 + rows * row_bytes > len(buffer):
                    raise RuntimeError(f"invalid Windows own-process {label} table size")
                entries = []
                addr_bytes = 4 if family == socket.AF_INET else 16
                for index in range(rows):
                    offset = 4 + index * row_bytes
                    if struct.unpack_from("<I", buffer, offset + row_bytes - 4)[0] != process_id:
                        continue
                    endpoint = {
                        "local": socket.inet_ntop(family, buffer[offset + local_addr:offset + local_addr + addr_bytes]),
                        "port": int.from_bytes(buffer[offset + local_port:offset + local_port + 2], "big"),
                    }
                    if peer_addr is not None:
                        endpoint.update({
                            "remote": socket.inet_ntop(family, buffer[offset + peer_addr:offset + peer_addr + addr_bytes]),
                            "remote_port": int.from_bytes(buffer[offset + peer_port:offset + peer_port + 2], "big"),
                            "state": struct.unpack_from("<I", buffer, offset + state)[0],
                        })
                    entries.append(endpoint)
                result[label] = entries
                break
        if label not in result:
            raise OSError(status, f"cannot read Windows {label} endpoint table")
    return result


def windows_socket_counts(process_id):
    return {kind: len(rows) for kind, rows in windows_ip_endpoints(process_id).items()}


def iso_seed(path, script, payload):
    sys.path.insert(0, str(ISO_BUILDER))
    import pycdlib

    options = """#cloud-config
package_update: false
package_upgrade: false
ssh_deletekeys: true
write_files:
  - path: /root/vn-guest-test.sh
    owner: root:root
    permissions: '0700'
    content: |
""" + indent(script, "      ") + """
runcmd:
  - [ /root/vn-guest-test.sh ]
power_state:
  mode: poweroff
  timeout: 30
  condition: true
"""
    seed = pycdlib.PyCdlib()
    seed.new(interchange_level=3, vol_ident="CIDATA", rock_ridge="1.09")
    instance = hashlib.sha256(path.parent.name.encode("utf-8")).hexdigest()[:12]
    files = {
        "meta-data": f"instance-id: vn-guest-{instance}\nlocal-hostname: vn-guest\n",
        "network-config": "version: 2\nethernets: {}\n",
        "user-data": options,
    }
    for index, (name, content) in enumerate(files.items()):
        data = content.encode("ascii")
        seed.add_fp(io.BytesIO(data), len(data), f"/SEED{index};1", rr_name=name)
    directories = {PurePosixPath(): ""}
    for index, (target, source) in enumerate(payload.items()):
        target = PurePosixPath(target)
        for parent in reversed(target.parents):
            if parent not in directories:
                iso_dir = f"{directories[parent.parent]}/DIR{len(directories)}"
                seed.add_directory(iso_path=iso_dir, rr_name=parent.name)
                directories[parent] = iso_dir
        seed.add_file(str(source), iso_path=f"{directories[target.parent]}/FILE{index};1", rr_name=target.name)
    seed.write(str(path))
    seed.close()


def prepare_guest(folder, guest_script, payload, backing, base, network=None):
    folder.mkdir(parents=True, exist_ok=False)
    disk = folder / "guest.qcow2"
    serial = folder / "serial.log"
    console = folder / "qemu.log"
    seed = folder / "seed.iso"
    boot = BOOT_ASSETS[base]
    if digest(base, "sha512") != boot["digest"]:
        raise RuntimeError("Debian base image does not match the published digest")
    for path, expected in (*PINNED_SHA256.items(), boot["kernel"], boot["initrd"]):
        if digest(path, "sha256") != expected:
            raise RuntimeError(f"Unexpected binary content in {path}")
    iso_seed(seed, guest_script, payload)
    subprocess.run(
        [str(QEMU_DIR / "qemu-img.exe"), "create", "-q", "-f", "qcow2", "-F", "qcow2",
         "-b", str(backing), str(disk), "8G"],
        check=True, cwd=folder, creationflags=subprocess.CREATE_NO_WINDOW,
    )
    qemu = [
        str(QEMU_DIR / "qemu-system-x86_64.exe"),
        "-no-user-config", "-nodefaults", "-machine", "q35", "-accel", "tcg,thread=multi",
        "-cpu", "max", "-m", "3072", "-smp", "4", "-L", str(QEMU_DIR / "share"),
        "-display", "none", "-monitor", "none", "-nic", network or "none", "-no-reboot",
        "-serial", f"file:{serial}",
        "-kernel", str(boot["kernel"][0]), "-initrd", str(boot["initrd"][0]),
        "-append", f"root=PARTUUID={boot['root_id']} ro rootwait "
                   "console=ttyS0,115200 earlycon=uart,io,0x3f8 nokaslr "
                   "systemd.mask=systemd-networkd-wait-online.service "
                   "systemd.mask=ssh.socket systemd.mask=ssh.service "
                   "systemd.mask=serial-getty@ttyS0.service"
                   + (" network-config=disabled" if network else ""),
        "-drive", f"file={disk},format=qcow2,if=virtio",
        "-drive", f"file={seed},format=raw,if=ide,index=2,media=cdrom,readonly=on",
    ]
    return qemu, serial, console


def run_guest(folder, stage, guest_script, payload, timeout, backing, base):
    qemu, serial, console = prepare_guest(folder, guest_script, payload, backing, base)
    start = time.monotonic()
    host_endpoints = []
    observation_error = None
    with console.open("wb") as log:
        child = subprocess.Popen(
            qemu, cwd=folder, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT,
            creationflags=subprocess.CREATE_NO_WINDOW,
        )
        while child.poll() is None and time.monotonic() - start < timeout:
            try:
                counts = windows_socket_counts(child.pid)
                host_endpoints.append({"elapsed_s": round(time.monotonic() - start, 2), **counts})
                if any(counts.values()):
                    observation_error = "the owned QEMU process opened a Windows IP socket"
                    break
            except (OSError, RuntimeError) as error:
                observation_error = str(error)
                break
            try:
                child.wait(timeout=2)
            except subprocess.TimeoutExpired:
                pass
        exit_code = child.poll()
        if exit_code is None:
            child.kill()
            child.wait()
    text = serial.read_text(encoding="utf-8", errors="replace") if serial.is_file() else ""
    serial_markers = re.findall(rf"^{PREFIX}:[^\n]*", text, flags=re.MULTILINE)
    result = {
        "status": "pass" if exit_code == 0 and not observation_error and f"{PREFIX}:{stage}:PASS" in serial_markers else "fail",
        "stage": stage,
        "guest_nic": False,
        "host_shared_directory": False,
        "qemu_exit_code": exit_code,
        "elapsed_s": round(time.monotonic() - start, 2),
        "backing_image": str(backing),
        "base_image": str(base),
        "windows_qemu_ip_socket_observations": host_endpoints,
        "windows_socket_audit_error": observation_error,
        "serial_markers": serial_markers,
        "launch_arguments": qemu,
    }
    (folder / "result.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    return result


PREFLIGHT = """#!/bin/sh
exec >/dev/ttyS0 2>&1
set -eu
echo VN_GUEST:preflight:START
set -- /sys/class/net/*
test "$#" -eq 1
test "${1##*/}" = lo
test -z "$(ip route show default)"
test -z "$(ip -6 route show default)"
echo VN_GUEST:network:lo-only
python3 - <<'PY'
import socket
with socket.socket() as listener:
    listener.bind(("127.0.0.1", 0))
    listener.listen(1)
    with socket.create_connection(listener.getsockname(), timeout=3) as client:
        with listener.accept()[0] as peer:
            client.sendall(b"vn-guest-loopback")
            assert peer.recv(32) == b"vn-guest-loopback"
with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as listener:
    listener.settimeout(3)
    listener.bind(("127.0.0.1", 0))
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client:
        client.sendto(b"vn-guest-loopback", listener.getsockname())
        data, sender = listener.recvfrom(32)
        assert data == b"vn-guest-loopback" and sender[0] == "127.0.0.1"
print("VN_GUEST:network:tcp-and-udp-loopback")
PY
echo VN_GUEST:preflight:PASS
"""

INPUT_PREFLIGHT = PREFLIGHT.replace(
    "echo VN_GUEST:preflight:PASS",
    "modprobe uinput\nmodprobe evdev\ntest -c /dev/uinput\n"
    "echo VN_GUEST:input:guest-uinput-device\n"
    "echo VN_GUEST:input-preflight:PASS",
)

APT_SETUP = """#!/bin/sh
exec >/dev/ttyS0 2>&1
set -eu
echo VN_GUEST:apt:START
set -- /sys/class/net/*
test "$#" -eq 1
test "${1##*/}" = lo
test -z "$(ip route show default)"
test -z "$(ip -6 route show default)"
install -d /mnt/vn-seed
mount -o ro -L CIDATA /mnt/vn-seed
echo 'deb [arch=amd64 signed-by=/usr/share/keyrings/debian-archive-keyring.gpg] file:/mnt/vn-seed/mirror trixie main' >/etc/apt/vn-local.list
vn_apt() {
    apt-get -o Dpkg::Use-Pty=0 -o APT::Color=0 \
        -o Dir::Etc::SourceList=/etc/apt/vn-local.list -o Dir::Etc::SourceParts=- \
        -o Acquire::Languages=none -o Acquire::IndexTargets::deb::DEP-11::DefaultEnabled=false "$@"
}
vn_apt update >/tmp/vn-apt-update 2>&1 || { cat /tmp/vn-apt-update; exit 1; }
cat /tmp/vn-apt-update
test -n "$(find /var/lib/apt/lists -maxdepth 1 -name '*vn-seed*trixie_InRelease' -size +0c -print -quit)"
echo VN_GUEST:apt:signed-local-index
"""


APT_TARGETS = (
    "/mnt/vn-seed/sunshine.deb", "xvfb", "xauth", "x11-utils", "x11-xserver-utils", "xdotool",
    "dbus-x11", "pulseaudio", "curl", "libegl1", "libgl1", "libgl1-mesa-dri",
    "libxcb-cursor0", "libxcb-xinerama0", "libxcb-xinput0", "libxkbcommon-x11-0",
    "libasound2t64", "libpulse0", "libgpg-error0",
)


def resolver_inputs():
    paths = {
        "sunshine.deb": SUNSHINE,
        "moonlight.AppImage": MOONLIGHT,
    }
    paths.update({
        "mirror/" + path.relative_to(MIRROR).as_posix(): path
        for path in (MIRROR / "dists").rglob("*") if path.is_file() and path.stat().st_size
    })
    return paths


def package_index():
    entries = {}
    for index in (MIRROR / "dists" / "trixie" / "main").glob("binary-*/Packages.xz"):
        with lzma.open(index, mode="rt", encoding="utf-8") as file:
            entry = {}
            for line in file:
                key, separator, value = line.partition(": ")
                if separator and key in {"Filename", "SHA256", "Size"}:
                    entry[key] = value.rstrip()
                if line == "\n" and entry:
                    entries[entry["Filename"]] = (entry["SHA256"], int(entry["Size"]))
                    entry = {}
    return entries


def fetch_packages(evidence, receipt):
    plan = json.loads(evidence.read_text(encoding="utf-8"))
    if plan["status"] != "pass" or plan["stage"] not in ("resolve", "resolve-input") or plan["guest_nic"]:
        raise RuntimeError("package plan must come from the signed-index offline resolve step")
    catalog = package_index()
    pattern = re.compile(r"^VN_GUEST:apt:package:'file:/mnt/vn-seed/mirror/(pool/[^']+)' ")
    packages = {}
    for line in plan["serial_markers"]:
        match = pattern.match(line)
        if match:
            path = unquote(match.group(1))
            key = PurePosixPath(path)
            if key.is_absolute() or ".." in key.parts or key.suffix != ".deb" or path not in catalog:
                raise RuntimeError(f"unexpected package path in resolver output: {path}")
            packages[path] = catalog[path]
    if not packages:
        raise RuntimeError("resolver did not emit any matching packages")

    def download(entry):
        path, (expected, size) = entry
        target = MIRROR / path
        if not target.is_file():
            target.parent.mkdir(parents=True, exist_ok=True)
            temporary = target.with_suffix(".part")
            subprocess.run(
                ["curl.exe", "-fLsS", "--retry", "2", "--output", str(temporary),
                 "https://deb.debian.org/debian/" + quote(path, safe="/")],
                cwd=MIRROR, check=True, creationflags=subprocess.CREATE_NO_WINDOW,
            )
            if temporary.stat().st_size != size or digest(temporary, "sha256") != expected:
                raise RuntimeError(f"Debian package does not match the verified apt index: {path}")
            temporary.rename(target)
        if target.stat().st_size != size or digest(target, "sha256") != expected:
            raise RuntimeError(f"cached Debian package does not match the verified apt index: {path}")
        return {"path": path, "sha256": expected, "size": size}

    with ThreadPoolExecutor(max_workers=6) as executor:
        result = list(executor.map(download, sorted(packages.items())))
    receipt.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    return len(result)


def video_inputs(receipt, input_enabled):
    paths = resolver_inputs()
    packages = json.loads(receipt.read_text(encoding="utf-8"))
    if len(packages) < 10:
        raise RuntimeError("the offline guest requires the resolved Debian packages")
    for package in packages:
        path = PurePosixPath(package["path"])
        if not path.parts or path.is_absolute() or path.parts[0] != "pool" or ".." in path.parts or path.suffix != ".deb":
            raise RuntimeError(f"invalid Debian package path {path}")
        source = MIRROR.joinpath(*path.parts)
        if source.stat().st_size != package["size"] or digest(source, "sha256") != package["sha256"]:
            raise RuntimeError(f"cached Debian package changed: {path}")
        paths[f"mirror/{path}"] = source
    for leaf in ("guest_video.sh", "guest_pixels.py"):
        paths[leaf] = TOOLS / leaf
    if input_enabled:
        paths["guest_input_events.py"] = TOOLS / "guest_input_events.py"
    return paths


RESOLVE = APT_SETUP + (
    "vn_apt --assume-yes --print-uris --download-only --no-install-recommends install "
    + " ".join(APT_TARGETS) + " >/tmp/vn-apt-plan\n"
    "sed -n '/file:.*pool/s/^/VN_GUEST:apt:package:/p' /tmp/vn-apt-plan\n"
    "test \"$(grep -c 'file:.*pool' /tmp/vn-apt-plan)\" -gt 10\n"
    "echo VN_GUEST:resolve:PASS\n"
)
RESOLVE_INPUT = RESOLVE.replace(" >/tmp/vn-apt-plan", " openbox >/tmp/vn-apt-plan").replace(
    "echo VN_GUEST:resolve:PASS", "echo VN_GUEST:resolve-input:PASS",
)


VIDEO = (
    "printf '#!/bin/sh\nexit 101\n' >/usr/sbin/policy-rc.d\n"
    "chmod 755 /usr/sbin/policy-rc.d\n"
    "export DEBIAN_FRONTEND=noninteractive\n"
    "vn_apt --assume-yes --no-install-recommends install "
    + " ".join(APT_TARGETS) + " >/tmp/vn-apt-install 2>&1 || { tail -n 30 /tmp/vn-apt-install; exit 1; }\n"
    "echo VN_GUEST:apt:offline-installed\n"
    "__INPUT_SETUP__\n"
    "dpkg-query -W -f='VN_GUEST:upstream:${Package} ${Version}\\n' sunshine\n"
    "runtime=$(runuser -u debian -- mktemp -d /home/debian/vn-loopback.XXXXXXXX)\n"
    "echo \"VN_GUEST:profile:$runtime\"\n"
    "runuser -u debian -- env VN_GUEST_MOUSE=__MOUSE__ sh -c 'cd \"$1\" && exec sh /mnt/vn-seed/guest_video.sh' sh \"$runtime\"\n"
)


SETUP_INPUT = """cat >/etc/udev/rules.d/99-vn-guest-mouse.rules <<'EOF'
SUBSYSTEM=="misc", KERNEL=="uinput", GROUP="debian", MODE="0660"
SUBSYSTEM=="input", KERNEL=="event*", ATTRS{name}=="libvirtualhid Mouse", GROUP="debian", MODE="0640"
SUBSYSTEM=="input", KERNEL=="event*", ATTRS{name}=="libvirtualhid Mouse (Absolute)", GROUP="debian", MODE="0640"
EOF
udevadm control --reload
modprobe uinput
modprobe evdev
test -c /dev/uinput
udevadm trigger --subsystem-match=misc --sysname-match=uinput --action=change
udevadm settle --timeout=8
runuser -u debian -- sh -c 'test -r /dev/uinput && test -w /dev/uinput'
echo VN_GUEST:input:only-guest-virtual-devices-accessible
"""


CLOSURE = """#!/bin/sh
exec >/dev/ttyS0 2>&1
set -eu
test "$(ls -1 /sys/class/net)" = lo
test -z "$(ip route show default)"
root=__PROFILE__/receiver/squashfs-root
test -x "$root/usr/bin/moonlight"
test -d "$root/usr/lib"
export LD_LIBRARY_PATH="$root/usr/lib"
for file in "$root/usr/bin/moonlight" $(find "$root" -name libqxcb.so -o -name libSDL2.so -o -name libqxcb-glx-integration.so); do
    echo "VN_GUEST:ldd:binary:${file#"$root/"}"
    ldd "$file" | sed -n '/not found/s/^/VN_GUEST:ldd:missing:/p'
done
echo VN_GUEST:closure:PASS
"""


def earlier_video(evidence, stage):
    evidence = evidence.resolve(strict=True)
    if evidence.drive.casefold() != "e:" or evidence.name != "result.json" or not evidence.is_relative_to(WORKSPACE / "work"):
        raise RuntimeError("the completed video evidence must be in the E-drive work directory")
    earlier = json.loads(evidence.read_text(encoding="utf-8"))
    if (earlier["stage"] != stage or earlier["qemu_exit_code"] != 0 or earlier["guest_nic"]
            or "VN_GUEST:apt:offline-installed" not in earlier["serial_markers"]):
        raise RuntimeError("earlier guest must have powered off after offline dependencies were installed")
    profile = next((line.removeprefix("VN_GUEST:profile:") for line in earlier["serial_markers"]
                    if line.startswith("VN_GUEST:profile:")), "/home/debian/vn-loopback")
    if not re.fullmatch(r"/home/debian/vn-loopback(\.[A-Za-z0-9]{8})?", profile):
        raise RuntimeError("unrecognized isolated Moonlight profile directory")
    return (evidence.parent / "guest.qcow2").resolve(strict=True), profile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--phase", choices=("preflight", "resolve", "resolve-input", "fetch", "video", "closure", "input-preflight", "input"),
                        default="preflight")
    parser.add_argument("--resolve-result", type=Path)
    parser.add_argument("--package-receipt", type=Path)
    parser.add_argument("--video-result", type=Path, help="use the completed guest as read-only backing for closure or a faster video rerun")
    args = parser.parse_args()
    folder = args.work.resolve()
    if folder.drive.casefold() != "e:" or "," in str(folder):
        parser.error("work directory must be a fresh absolute local E-drive path without commas")
    if args.phase == "fetch":
        if args.resolve_result is None:
            parser.error("--phase fetch requires the guest's --resolve-result")
        evidence = args.resolve_result.resolve(strict=True)
        if evidence.drive.casefold() != "e:":
            parser.error("the resolver evidence must be on E:")
        folder.mkdir(parents=True, exist_ok=False)
        count = fetch_packages(evidence, folder / "packages.json")
        print(f"Verified {count} Debian packages. Evidence: {folder / 'packages.json'}")
        return 0
    using_input_image = args.phase in ("input", "input-preflight", "resolve-input")
    base = GENERIC if using_input_image else DEBIAN
    backing = base
    if args.phase == "closure":
        if args.video_result is None:
            parser.error("--phase closure requires --video-result from the guest lab")
        backing, profile = earlier_video(args.video_result, "video")
        script, payload, timeout = CLOSURE.replace("__PROFILE__", profile), {}, 180
    elif args.phase in ("video", "input"):
        if args.package_receipt is None:
            parser.error(f"--phase {args.phase} requires --package-receipt from a completed fetch")
        receipt = args.package_receipt.resolve(strict=True)
        if receipt.drive.casefold() != "e:":
            parser.error("the package receipt must be on E:")
        if args.video_result is not None:
            backing, _ = earlier_video(args.video_result, args.phase)
        input_enabled = args.phase == "input"
        phases = VIDEO.replace("__MOUSE__", "enabled" if input_enabled else "disabled")
        phases = phases.replace("__INPUT_SETUP__", SETUP_INPUT if input_enabled else "")
        if input_enabled:
            phases = phases.replace(" >/tmp/vn-apt-install", " openbox >/tmp/vn-apt-install")
        script = APT_SETUP + phases
        payload, timeout = video_inputs(receipt, input_enabled), 510
    elif args.phase == "resolve":
        script, payload, timeout = RESOLVE, resolver_inputs(), 300
    elif args.phase == "resolve-input":
        script, payload, timeout = RESOLVE_INPUT, resolver_inputs(), 300
    elif args.phase == "input-preflight":
        script, payload, timeout = INPUT_PREFLIGHT, {}, 180
    else:
        script, payload, timeout = PREFLIGHT, {}, 180
    result = run_guest(folder, args.phase, script, payload, timeout, backing, base)
    print(f"{result['status']} ({result['elapsed_s']} seconds). Evidence: {folder / 'result.json'}")
    return result["status"] != "pass"


if __name__ == "__main__":
    sys.exit(main())
