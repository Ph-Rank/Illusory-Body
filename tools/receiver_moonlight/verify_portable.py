"""Verify a portable Moonlight bundle without executing any binaries."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import sys


MANIFEST = "SHA256SUMS.txt"
REQUIRED_FILES = (
    "Moonlight.exe",
    "AntiHooking.dll",
    "SDL2.dll",
    "SDL3.dll",
    "libplacebo-387.dll",
    "avcodec-63.dll",
    "libssl-3-x64.dll",
    "libcrypto-3-x64.dll",
    "Qt6Core.dll",
    "Qt6Quick.dll",
    "platforms/qwindows.dll",
    "tls/qopensslbackend.dll",
    "qml/QtQuick/Controls/Material/qmldir",
    "qml/QtQuick/Controls/Basic/qmldir",
    "qml/QtQuick/Layouts/qmldir",
    "qml/QtQuick/Window/qmldir",
    "gamecontrollerdb.txt",
    "portable.dat",
    "qt.conf",
)


def pe_import_names(file):
    data = file.read_bytes()

    def unpack(layout, offset):
        return struct.unpack_from("<" + layout, data, offset)

    if data[:2] != b"MZ":
        raise ValueError("missing MZ header")
    header, = unpack("I", 0x3C)
    if data[header:header + 4] != b"PE\0\0":
        raise ValueError("missing PE header")
    machine, section_count, _, _, _, optional_size, _ = unpack("HHIIIHH", header + 4)
    if machine != 0x8664:
        raise ValueError(f"unexpected non-x64 machine 0x{machine:04x}")
    optional = header + 24
    if unpack("H", optional)[0] != 0x20B:
        raise ValueError("expected PE32+ optional header")
    image_base, = unpack("Q", optional + 24)
    headers_size, = unpack("I", optional + 60)
    directory_count, = unpack("I", optional + 108)
    section_table = optional + optional_size
    sections = [
        unpack("IIII", section_table + 40 * index + 8)
        for index in range(section_count)
    ]

    def offset_for(rva):
        if 0 < rva < headers_size:
            return rva
        for virtual_size, virtual_address, raw_size, raw_pointer in sections:
            section_offset = rva - virtual_address
            if 0 <= section_offset < max(raw_size, virtual_size) and section_offset < raw_size:
                return raw_pointer + section_offset
        raise ValueError(f"invalid file RVA 0x{rva:x}")

    def string_for(rva):
        start = offset_for(rva)
        end = data.index(b"\0", start)
        return data[start:end].decode("ascii").casefold()

    names = set()
    for directory, layout, name_index in ((1, "5I", 3), (13, "8I", 1)):
        if directory >= directory_count:
            continue
        address, size = unpack("II", optional + 112 + 8 * directory)
        if not address or not size:
            continue
        descriptor_size = struct.calcsize("<" + layout)
        begin = offset_for(address)
        for offset in range(begin, begin + size - descriptor_size + 1, descriptor_size):
            descriptor = unpack(layout, offset)
            name = descriptor[name_index]
            if not name:
                break
            if directory == 13 and not (descriptor[0] & 1):
                name -= image_base
            names.add(string_for(name))
    return names


def sha256(file):
    with file.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def manifest_content(root):
    files = sorted(
        (file for file in root.rglob("*") if file.is_file() and file.name != MANIFEST),
        key=lambda file: file.relative_to(root).as_posix(),
    )
    return "".join(f"{sha256(file)}  {file.relative_to(root).as_posix()}\n" for file in files)


def verify(root):
    system = Path(os.environ["SYSTEMROOT"]) / "System32"
    imports = {"bundled": set(), "windows_system32": set(), "windows_api_set": set()}
    missing = {}
    errors = {}
    binaries = sorted(
        file for file in root.rglob("*")
        if file.is_file() and file.suffix.casefold() in (".exe", ".dll")
    )
    for file in binaries:
        relative = file.relative_to(root).as_posix()
        try:
            for name in pe_import_names(file):
                if (root / name).is_file() or (file.parent / name).is_file():
                    imports["bundled"].add(name)
                elif name.startswith(("api-ms-win-", "ext-ms-win-")):
                    imports["windows_api_set"].add(name)
                elif (system / name).is_file():
                    imports["windows_system32"].add(name)
                else:
                    missing.setdefault(name, []).append(relative)
        except (OSError, ValueError, struct.error) as error:
            errors[relative] = str(error)
    mandatory = [name for name in REQUIRED_FILES if not (root / name).is_file()]
    return {
        "status": "fail" if missing or mandatory or errors else "pass",
        "pe_x64_files_checked": len(binaries),
        "standard_and_delay_imports_checked": True,
        "imports": {kind: sorted(names) for kind, names in imports.items()},
        "missing_imports": missing,
        "missing_required_runtime_files": mandatory,
        "unreadable_binaries": errors,
        "system_vulkan_loader": (system / "vulkan-1.dll").is_file(),
        "executed_portable_binary": False,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    manifest = parser.add_mutually_exclusive_group()
    manifest.add_argument("--write-manifest", action="store_true")
    manifest.add_argument("--check-manifest", action="store_true")
    args = parser.parse_args()
    root = args.directory.resolve(strict=True)
    if root.drive.casefold() != "e:" or not root.is_dir():
        parser.error("provide a portable directory on E:")
    report = verify(root)
    manifest_file = root / MANIFEST
    if args.write_manifest and report["status"] == "pass":
        manifest_file.write_text(manifest_content(root), encoding="utf-8", newline="\n")
    if args.check_manifest:
        identity = manifest_file.is_file() and manifest_file.read_text(encoding="utf-8") == manifest_content(root)
        report["manifest_matches"] = identity
        if not identity:
            report["status"] = "fail"
    print(json.dumps(report, indent=2))
    return report["status"] != "pass"


if __name__ == "__main__":
    sys.exit(main())
