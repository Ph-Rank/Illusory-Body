"""Prepare or run the original scene on the pinned KirikiriZ Windows engine."""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import tempfile
from pathlib import Path

FIXTURES = Path(__file__).resolve().parent
WORK = FIXTURES.parents[1] / "work"
RELEASE = WORK / "kirikiri-sdk"
ARCHIVE = RELEASE / "krkrz_20171225r2.7z"
RUNTIME = RELEASE / "krkrz_20171225"
ARCHIVE_SHA256 = "a58da24a2e14eac102f0fd8bf66106b22ad238d17a317b8d44b65d68efb574df"
EXE_SHA256 = "9228f50103b2a7bf95c241bef945fa254750840fd1ce4d4ff0b9a5078724175f"
ENGINE_FILES = ("tvpwin32.exe", "license.txt", "readme.txt")


def verified(path, digest):
    if not path.is_file():
        return False
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest() == digest


def prepare():
    if not verified(ARCHIVE, ARCHIVE_SHA256):
        raise SystemExit(f"Missing or incorrect SHA-256 for pinned release {ARCHIVE}")
    tar = Path(os.environ["SystemRoot"]) / "System32" / "tar.exe"
    RUNTIME.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        [str(tar), "-xf", str(ARCHIVE), "-C", str(RUNTIME), "--strip-components", "1",
         *(f"{RUNTIME.name}/{filename}" for filename in ENGINE_FILES)],
        check=True,
        cwd=RELEASE,
    )
    if not verified(RUNTIME / ENGINE_FILES[0], EXE_SHA256):
        raise SystemExit("Unexpected KirikiriZ executable after extraction")
    print(RUNTIME)


def launch(duration, use_message_wheel, wait):
    executable = RUNTIME / ENGINE_FILES[0]
    if not verified(executable, EXE_SHA256) or not (RUNTIME / ENGINE_FILES[1]).is_file():
        raise SystemExit("Prepare the pinned engine with run-kirikiri.py --prepare")
    runs = WORK / "kirikiri-fixture"
    runs.mkdir(parents=True, exist_ok=True)
    run = Path(tempfile.mkdtemp(prefix="run-", dir=runs))
    data = run / "data"
    data.mkdir()
    save = run / "save"
    save.mkdir()
    for filename in ENGINE_FILES:
        shutil.copyfile(RUNTIME / filename, run / filename)
    shutil.copyfile(FIXTURES / "kirikiri" / "startup.tjs", data / "startup.tjs")

    command = [str(run / ENGINE_FILES[0]), f"-datapath={save}", f"-fixture-duration={duration}"]
    if use_message_wheel:
        command.append("-wheel=message")
    child = subprocess.Popen(command, cwd=run)
    events = save / "krkr.console.log"
    print(json.dumps({
        "version": "1.4.0r2",
        "pid": child.pid,
        "executable": command[0],
        "work": str(run),
        "events": str(events),
        "wheel": "message" if use_message_wheel else "engine default",
    }), flush=True)
    if wait:
        try:
            return child.wait(timeout=duration + 15 if duration else None)
        except subprocess.TimeoutExpired:
            child.terminate()
            child.wait(timeout=5)
            raise SystemExit(f"Fixture did not exit on time. See {run}")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prepare", action="store_true")
    parser.add_argument("--duration", default=0, type=int, metavar="SECONDS")
    parser.add_argument("--message-wheel", action="store_true")
    parser.add_argument("--wait", action="store_true")
    args = parser.parse_args()
    if not 0 <= args.duration <= 3600:
        parser.error("--duration must be between 0 and 3600 seconds")
    if args.prepare:
        prepare()
        return 0
    return launch(args.duration, args.message_wheel, args.wait)


if __name__ == "__main__":
    raise SystemExit(main())
