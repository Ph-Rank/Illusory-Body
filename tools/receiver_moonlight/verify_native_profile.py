# SPDX-License-Identifier: GPL-3.0-only
"""Run the owned Windows stream using portable Qt preferences alone."""

import os
from pathlib import Path
import re
import sys


sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "sunshine_host_lab"))
import verify_native_host as native


def select_artcnn(profile):
    settings = profile / "Moonlight Game Streaming Project" / "Moonlight VN Loopback Lab.ini"
    if not (profile / "vn-loopback-profile.dat").is_file() or not settings.is_file():
        raise RuntimeError("the paired disposable portable profile is missing")
    original = settings.read_bytes()
    match = re.search(rb"^\[General\]\r?\n(.*?)(?=^\[|\Z)", original, re.M | re.S)
    if not match:
        raise RuntimeError("the paired portable settings have no general section")
    entries = match[1]
    eol = b"\r\n" if b"\r\n" in original else b"\n"
    if entries and not entries.endswith(b"\n"):
        entries += eol
    for preference in (b"receiverlanczos", b"receiverartcnn"):
        pattern = rb"^" + preference + rb"=[^\r\n]*(?:\r?\n|$)"
        entries, count = re.subn(pattern, lambda _: preference + b"=true" + eol, entries, flags=re.M)
        if count > 1:
            raise RuntimeError("duplicate receiver scaling preference")
        if count == 0:
            entries += preference + b"=true" + eol
    temporary = settings.with_suffix(".ini.vn-profile-proof")
    with temporary.open("xb") as output:
        output.write(original[:match.start(1)] + entries + original[match.end(1):])
    os.replace(temporary, settings)


def main():
    start_client = native.launch_client
    run_native = native.run

    def execute(args, report):
        if not args.artcnn or args.preflight_only:
            raise RuntimeError("pass --artcnn for an actual portable profile stream")

        def launch(profile, executable, arguments, log, *, enhance=False, artcnn=False):
            if tuple(arguments) == tuple(native.STREAM):
                if not enhance or not artcnn:
                    raise RuntimeError("the verification expected the ArtCNN stream marker")
                select_artcnn(profile)
                report["receiver_scaling_preference_source"] = "portable Qt INI"
                report["receiver_scaling_environment_overrides"] = False
            return start_client(profile, executable, arguments, log)

        native.launch_client = launch
        run_native(args, report)

    native.run = execute
    return native.main()


if __name__ == "__main__":
    raise SystemExit(main())
