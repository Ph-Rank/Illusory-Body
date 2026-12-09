"""Prepare or run an original scene on the pinned Godot Windows engine."""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import tempfile
import zipfile
from pathlib import Path

FIXTURES = Path(__file__).resolve().parent
WORK = FIXTURES.parents[1] / "work"
ROOT = WORK / "godot-sdk"
RUNTIME = ROOT / "4.7.2"
EXECUTABLE = "Godot_v4.7.2-stable_win64.exe"
ARCHIVE = EXECUTABLE + ".zip"
RELEASE = "https://github.com/godotengine/godot-builds/releases/tag/4.7.2-stable"
RELEASE_FILES = "https://github.com/godotengine/godot-builds/releases/download/4.7.2-stable/"
ARCHIVE_SHA256 = "731980f9608d61333e5baf54a2ef17210acc7a538446c0cb9969f002aca1e953"
CHECKSUMS_SHA256 = "b8bdff6704f833e7a021df16ec08e1478edd5a285c1f894929b91a7f74a5c7c0"
EXE_SHA256 = "ab1824f85bfd8e0e4128182c000c4003a3e042245b2967848d089b2a04b22424"
DRIVERS = {
    "vulkan": ("forward_plus", "vulkan"),
    "d3d12": ("forward_plus", "d3d12"),
    "opengl": ("gl_compatibility", "opengl3"),
}


def digest(path, algorithm):
    if not path.is_file():
        raise SystemExit(f"Missing file {path}")
    with path.open("rb") as source:
        return hashlib.file_digest(source, algorithm).hexdigest()


def prepare():
    archive = ROOT / ARCHIVE
    checksums = ROOT / "SHA512-SUMS.txt"
    if digest(checksums, "sha256") != CHECKSUMS_SHA256 or digest(archive, "sha256") != ARCHIVE_SHA256:
        raise SystemExit("Unexpected SHA-256 for the Godot archive or release checksums")
    expected_sha512 = next(
        (line.split()[0] for line in checksums.read_text(encoding="ascii").splitlines()
         if line.endswith("  " + ARCHIVE)), None
    )
    if digest(archive, "sha512") != expected_sha512:
        raise SystemExit("Unexpected SHA-512 for the Godot archive")
    RUNTIME.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(archive) as release:
        release.extract(EXECUTABLE, RUNTIME)
    if digest(RUNTIME / EXECUTABLE, "sha256") != EXE_SHA256:
        raise SystemExit("Unexpected Godot executable after extraction")
    (ROOT / "origin.json").write_text(json.dumps({
        "version": "4.7.2-stable", "release": RELEASE,
        "archive": RELEASE_FILES + ARCHIVE, "archive_sha256": ARCHIVE_SHA256,
        "archive_sha512": expected_sha512, "checksums": RELEASE_FILES + checksums.name,
        "checksums_sha256": CHECKSUMS_SHA256, "executable_sha256": EXE_SHA256,
    }, indent=2) + "\n", encoding="utf-8")
    print(RUNTIME)


def launch(args):
    executable = RUNTIME / EXECUTABLE
    if digest(executable, "sha256") != EXE_SHA256:
        raise SystemExit("Unexpected runtime bytes. Run run-godot.py --prepare")
    runs = WORK / "godot-fixture"
    runs.mkdir(parents=True, exist_ok=True)
    run = Path(tempfile.mkdtemp(prefix="run-", dir=runs))
    project = run / "scene"
    shutil.copytree(FIXTURES / "godot", project)
    env = dict(os.environ)
    for variable, subdir in (("APPDATA", "appdata"), ("LOCALAPPDATA", "localappdata"), ("TEMP", "temp"), ("TMP", "temp")):
        directory = run / subdir
        directory.mkdir(exist_ok=True)
        env[variable] = str(directory)
    events = run / "events.jsonl"
    log = run / "engine.log"
    command = [str(executable), "--path", str(project), "--audio-driver", "Dummy", "--log-file", str(log)]
    if args.headless:
        command.extend(("--headless", "--quit-after", "3"))
    else:
        method, driver = DRIVERS[args.driver]
        command.extend(("--rendering-method", method, "--rendering-driver", driver))
    command.extend(("--", f"--trace={events}", f"--duration={args.duration}"))
    if args.motion:
        command.append("--motion")
    child = subprocess.Popen(command, cwd=run, env=env, creationflags=subprocess.CREATE_NO_WINDOW)
    print(json.dumps({
        "version": "4.7.2-stable", "pid": child.pid, "executable": str(executable),
        "work": str(run), "events": str(events), "engine_log": str(log),
        "driver": "headless" if args.headless else args.driver,
    }), flush=True)
    if args.wait or args.headless:
        try:
            result = child.wait(timeout=args.duration + 15 if args.duration or args.headless else None)
        except subprocess.TimeoutExpired:
            child.terminate()
            child.wait(timeout=5)
            raise SystemExit(f"Fixture did not exit on time. See {run}")
        if args.headless and result == 0:
            records = (json.loads(line) for line in events.read_text(encoding="utf-8").splitlines()) if events.is_file() else ()
            if not any(record["event"] == "ready" for record in records):
                raise SystemExit(f"Godot did not initialize the original scene. See {log}")
        return result
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prepare", action="store_true")
    parser.add_argument("--driver", choices=DRIVERS, default="vulkan")
    parser.add_argument("--duration", default=0, type=int, metavar="SECONDS")
    parser.add_argument("--motion", action="store_true")
    parser.add_argument("--headless", action="store_true")
    parser.add_argument("--wait", action="store_true")
    args = parser.parse_args()
    if not 0 <= args.duration <= 3600:
        parser.error("--duration must be between 0 and 3600 seconds")
    if args.prepare:
        prepare()
        return 0
    return launch(args)


if __name__ == "__main__":
    raise SystemExit(main())
