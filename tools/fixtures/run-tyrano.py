"""Prepare or run the original TyranoScript scene on pinned portable NW.js."""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import tempfile
import zipfile
from pathlib import Path

FIXTURES = Path(__file__).resolve().parent
WORK = FIXTURES.parents[1] / "work"
NW_ROOT = WORK / "nwjs-sdk"
NW_VERSION = "0.121.0"
NW_NAME = f"nwjs-v{NW_VERSION}-win-x64"
NW_ARCHIVE = NW_NAME + ".zip"
NW_SHA256 = "3b211cec7b6bb487a4cff75599eefd7a4bcdb012b0a2688d533fcf3b3ffea05d"
NW_CHECKSUMS = "0570f2336df15ccb7f1fea760f60e26461dba8b664d2f2cfdfeaee12ac18eb98"
NW_EXE_SHA256 = "37ae7cb15637a72a0f9dbc45afce67970f9178c9c33ad6a7f958856ec79cc1ff"
TYRANO_ROOT = WORK / "tyrano-sdk"
TYRANO_NAME = "tyranoscript_v603b"
TYRANO_ARCHIVE = TYRANO_NAME + ".zip"
TYRANO_SHA256 = "87b2bc79f9d14ad471a0d20f81ae4abf9db38892e581209fdddc0b1326ccff81"
TYRANO_RUNTIME = TYRANO_ROOT / "runtime"
TYRANO_ENGINE_CONFIG = ("data/system/Config.tjs", "data/system/KeyConfig.js", "readme.txt")


def digest(file):
    if not file.is_file():
        raise SystemExit(f"Missing file {file}")
    with file.open("rb") as data:
        return hashlib.file_digest(data, "sha256").hexdigest()


def prepare_nw():
    checks = NW_ROOT / "SHASUMS256.txt"
    chromium = NW_ROOT / NW_ARCHIVE
    if digest(checks) != NW_CHECKSUMS or digest(chromium) != NW_SHA256:
        raise SystemExit("Unexpected SHA-256 for upstream NW.js files")
    if [NW_SHA256, NW_ARCHIVE] not in [line.split() for line in checks.read_text(encoding="ascii").splitlines()]:
        raise SystemExit("The NW.js archive digest does not match the release manifest")
    with zipfile.ZipFile(chromium) as release:
        release.extractall(NW_ROOT)
    executable = NW_ROOT / NW_NAME / "nw.exe"
    if digest(executable) != NW_EXE_SHA256:
        raise SystemExit("Unexpected NW.js executable after extraction")
    return executable


def prepare():
    tyrano = TYRANO_ROOT / TYRANO_ARCHIVE
    if digest(tyrano) != TYRANO_SHA256:
        raise SystemExit("Unexpected SHA-256 for the official TyranoScript archive")
    prepare_nw()
    TYRANO_RUNTIME.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(tyrano) as release:
        for item in release.infolist():
            relative = item.filename.removeprefix(TYRANO_NAME + "/")
            if item.is_dir() or (not relative.startswith("tyrano/") and relative not in TYRANO_ENGINE_CONFIG):
                continue
            output = TYRANO_RUNTIME / relative
            output.parent.mkdir(parents=True, exist_ok=True)
            with release.open(item) as data, output.open("wb") as installed:
                shutil.copyfileobj(data, installed)
    (TYRANO_ROOT / "origin.json").write_text(json.dumps({
        "tyrano_version": "V603b",
        "tyrano_archive": "https://tyrano.jp/download/studio/tyranoscript_v603b.zip",
        "tyrano_archive_sha256": TYRANO_SHA256,
        "nw_version": NW_VERSION,
        "nw_archive": f"https://dl.nwjs.io/v{NW_VERSION}/{NW_ARCHIVE}",
        "nw_archive_sha256": NW_SHA256,
        "nw_checksums_sha256": NW_CHECKSUMS,
        "nw_executable_sha256": NW_EXE_SHA256,
    }, indent=2) + "\n", encoding="utf-8")
    print(TYRANO_RUNTIME)


def configure_scene(app):
    config = app / "data" / "system" / "Config.tjs"
    text = config.read_text(encoding="utf-8")
    settings = {
        "System.title": '"VN Engine Fixture [TyranoScript]"',
        "projectID": "vnupscalerfixture",
        "scWidth": "800",
        "scHeight": "600",
        "configVisible": "false",
        "configThumbnail": "false",
        "patch_apply_auto": "false",
    }
    for name, value in settings.items():
        key = re.compile(r"^[ \t]*;" + re.escape(name) + r"[ \t]*=[^\n]*", re.MULTILINE)
        text, replacements = key.subn(f";{name} = {value};", text)
        if replacements != 1:
            raise SystemExit(f"Unexpected engine config field {name}")
    config.write_text(text, encoding="utf-8")


def launch(args):
    executable = NW_ROOT / NW_NAME / "nw.exe"
    if digest(executable) != NW_EXE_SHA256 or not (TYRANO_RUNTIME / "tyrano" / "tyrano.js").is_file():
        raise SystemExit("Prepare the verified portable engine with run-tyrano.py --prepare")
    runs = WORK / "tyrano-fixture"
    runs.mkdir(parents=True, exist_ok=True)
    run = Path(tempfile.mkdtemp(prefix="run-", dir=runs))
    app = run / "scene"
    shutil.copytree(FIXTURES / "tyrano", app)
    shutil.copytree(TYRANO_RUNTIME, app, dirs_exist_ok=True)
    configure_scene(app)
    if args.native_frame:
        manifest = app / "package.json"
        package = json.loads(manifest.read_text(encoding="utf-8"))
        package["window"]["frame"] = True
        manifest.write_text(json.dumps(package, indent=2) + "\n", encoding="utf-8")

    profile = run / "profile"
    profile.mkdir()
    events = run / "events.jsonl"
    log = run / "chromium.log"
    env = dict(os.environ, VN_FIXTURE_PROFILE=str(profile), VN_FIXTURE_LOG=str(events),
               VN_FIXTURE_DURATION=str(args.duration))
    for name, leaf in (("APPDATA", "appdata"), ("LOCALAPPDATA", "localappdata"), ("TEMP", "temp"), ("TMP", "temp")):
        location = run / leaf
        location.mkdir(exist_ok=True)
        env[name] = str(location)
    child = subprocess.Popen(
        [str(executable), "--mixed-context", f"--user-data-dir={profile}", "--enable-logging", f"--log-file={log}", str(app)],
        cwd=run, env=env, creationflags=subprocess.CREATE_NO_WINDOW,
    )
    print(json.dumps({
        "version": "V603b", "runtime": f"NW.js {NW_VERSION}", "pid": child.pid, "executable": str(executable),
        "work": str(run), "events": str(events), "engine_log": str(log), "profile": str(profile),
        "native_frame": args.native_frame,
    }), flush=True)
    if args.wait:
        try:
            result = child.wait(timeout=args.duration + 15 if args.duration else None)
        except subprocess.TimeoutExpired:
            child.terminate()
            child.wait(timeout=5)
            raise SystemExit(f"Fixture did not exit on time. See {run}")
        if result == 0:
            records = (json.loads(line) for line in events.read_text(encoding="utf-8").splitlines()) if events.is_file() else ()
            if not any(record["event"] == "ready" for record in records):
                raise SystemExit(f"TyranoScript did not initialize the original scene. See {run}")
        return result
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prepare", action="store_true")
    parser.add_argument("--duration", default=0, type=int, metavar="SECONDS")
    parser.add_argument("--wait", action="store_true")
    parser.add_argument("--native-frame", action="store_true")
    args = parser.parse_args()
    if not 0 <= args.duration <= 3600:
        parser.error("--duration must be between 0 and 3600 seconds")
    if args.prepare:
        prepare()
        return 0
    return launch(args)


if __name__ == "__main__":
    raise SystemExit(main())
