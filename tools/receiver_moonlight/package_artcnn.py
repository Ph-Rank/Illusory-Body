# SPDX-License-Identifier: GPL-3.0-only
"""Audit and archive the normal Windows x64 Moonlight ArtCNN build."""

import argparse
import hashlib
import json
from pathlib import Path
import zipfile

from verify_portable import MANIFEST, manifest_content, sha256, verify


WORKSPACE = Path(__file__).resolve().parents[2]
EDITION = "VN-Moonlight-ArtCNN-6.2.0-x64"


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8-sig"))


def write_json(path, value):
    with path.open("x", encoding="utf-8", newline="\n") as stream:
        json.dump(value, stream, indent=2, ensure_ascii=False)
        stream.write("\n")


def verify_evidence(settings_path, live_path):
    for path in (settings_path, live_path):
        if not path.is_relative_to(WORKSPACE / "work"):
            raise ValueError("provide the isolated project QA evidence on E:")
    settings = read_json(settings_path)
    live = read_json(live_path)
    if (
        settings["status"] != "pass" or live["status"] != "pass"
        or live["receiver_scaling_preference_source"] != "portable Qt INI"
        or live["receiver_scaling_environment_overrides"]
        or "ArtCNN C4F16 doubled decoded luma" not in live["receiver_vulkan_scaling_evidence"]
    ):
        raise ValueError("portable preference and native loopback evidence did not pass")
    live_fields = ("status", "host_sha256", "receiver_sha256", "source_sha256", "decoded_fixture_states",
                   "maximum_rgb_code_error", "receiver_scaling_preference_source",
                   "receiver_scaling_environment_overrides", "receiver_vulkan_scaling_evidence",
                   "original_foreground_preserved", "physical_cursor_preserved",
                   "windows_receiver_stream_exit_code", "host_exit_code", "host_endpoints_closed")
    return {
        "scope": "Linux or LAN connection was outside the Windows loopback test",
        "qml": settings,
        "windows_loopback_variant": {name: live[name] for name in live_fields},
        "qml_raw_sha256": sha256(settings_path),
        "loopback_raw_sha256": sha256(live_path),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", type=Path)
    parser.add_argument("--qml-evidence", type=Path, required=True)
    parser.add_argument("--stream-evidence", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    stage = args.stage.resolve(strict=True)
    out = args.out.resolve()
    artifacts = WORKSPACE / "artifacts"
    if (stage.parent != artifacts or not stage.name.startswith("moonlight-qt-vn-portable-artcnn-")):
        parser.error("use a fresh normal Windows ArtCNN stage in the E-drive artifacts folder")
    if out.parent != artifacts or out.exists():
        parser.error("use a fresh E-drive artifact subdirectory")
    provenance = stage / "provenance"
    build = read_json(provenance / "windows-portable-build.json")
    executable = stage / "Moonlight.exe"
    binary = executable.read_bytes()
    if (build.get("variant") != "portable" or build.get("labTransportGuards") is not False
            or not build.get("artCnnSettings") or sha256(executable) != build["executableSHA256"]
            or (stage / "vn-loopback-profile.dat").exists()
            or any(mark in binary for mark in (b"VN_LOOPBACK:", "VN_LOOPBACK:".encode("utf-16-le")))):
        raise ValueError("normal ArtCNN executable does not match its build provenance")
    if (stage / MANIFEST).exists():
        raise ValueError("use an unarchived normal receiver stage")
    closure = verify(stage)
    if closure["status"] != "pass":
        raise ValueError(f"portable runtime closure did not pass: {closure}")
    evidence = verify_evidence(args.qml_evidence.resolve(strict=True), args.stream_evidence.resolve(strict=True))
    write_json(provenance / "artcnn-runtime-closure.json", closure)
    write_json(provenance / "artcnn-settings-verification.json", evidence)
    contents = manifest_content(stage)
    (stage / MANIFEST).write_text(contents, encoding="utf-8", newline="\n")
    out.mkdir()
    bundle = out / f"{EDITION}.zip"
    with zipfile.ZipFile(bundle, "x", compression=zipfile.ZIP_DEFLATED, compresslevel=5) as archive:
        for file in sorted(stage.rglob("*")):
            if file.is_file():
                archive.write(file, file.relative_to(stage).as_posix())
    entries = dict(row.split("  ", 1)[::-1] for row in contents.splitlines())
    entries[MANIFEST] = sha256(stage / MANIFEST)
    with zipfile.ZipFile(bundle) as archive:
        if sorted(archive.namelist()) != sorted(entries):
            raise ValueError("archive membership diverged from its staged manifest")
        for name, expected in entries.items():
            with archive.open(name) as entry:
                if hashlib.file_digest(entry, "sha256").hexdigest() != expected:
                    raise ValueError(f"archive digest diverged for {name}")
    digest = sha256(bundle)
    (out / MANIFEST).write_text(f"{digest}  {bundle.name}\n", encoding="utf-8", newline="\n")
    print(f"{bundle}\n{digest}\n{len(entries)} verified archive entries")


if __name__ == "__main__":
    main()
