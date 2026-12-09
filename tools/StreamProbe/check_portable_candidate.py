"""Verify and exercise the exact portable package on scoped original Windows fixtures."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from zipfile import ZipFile

from run_fixture import PROJECT_ROOT, artifact


sys.path.insert(0, str(PROJECT_ROOT / "tools/build"))
from package_native import verify_release


PROBES = Path(__file__).resolve().parent


def extract_verified_runtime(package, receipt, target):
    target.mkdir()
    archive = package / f"VN-Upscaler-{receipt['revision'][:12]}-x64.zip"
    with archive.open("rb") as stream:
        if hashlib.file_digest(stream, "sha256").hexdigest() != receipt["runtime_sha256"]:
            raise ValueError("the package changed between verification and extraction")
        stream.seek(0)
        with ZipFile(stream) as runtime:
            for entry in runtime.infolist():
                output = target / entry.filename
                if not output.resolve().is_relative_to(target):
                    raise ValueError("the verified runtime member escaped the new output folder")
                output.parent.mkdir(parents=True, exist_ok=True)
                with runtime.open(entry) as source, output.open("xb") as sink:
                    shutil.copyfileobj(source, sink)
    return target / "VnUpscaler.exe"


def execute_probe(name, file, args, work, expected_hash):
    trace = work / f"{name}.log"
    command = [sys.executable, "-B", str(PROBES / file), *map(str, args)]
    try:
        with trace.open("xb") as output:
            child = subprocess.run(command, cwd=PROJECT_ROOT, stdout=output, stderr=subprocess.STDOUT,
                                   timeout=185 if file == "isolated_player_probe.py" else 105)
    except subprocess.TimeoutExpired:
        return {"stage": name, "status": "failed", "log": str(trace), "error": "isolated probe timed out"}
    result = {"stage": name, "status": "failed", "exit_code": child.returncode, "log": str(trace)}
    try:
        lines = trace.read_text(encoding="utf-8", errors="replace").splitlines()
        report = Path(lines[0]).resolve(strict=True) / "result.json"
        if not report.is_relative_to(PROJECT_ROOT / "work"):
            raise ValueError("probe reported an unexpected directory")
        evidence = json.loads(report.read_text(encoding="utf-8"))
        if (evidence.get("sha256") or evidence.get("scaler_sha256")) != expected_hash:
            raise ValueError("probe did not run the exact extracted app")
        result["result"] = str(report)
        if child.returncode or evidence.get("status") != "pass":
            raise ValueError(str(evidence.get("error", "the fixture probe did not pass")))
        result["status"] = "pass"
    except (OSError, IndexError, ValueError) as error:
        result["error"] = str(error)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--package", type=Path, required=True)
    parser.add_argument("--fixture", type=Path, required=True)
    parser.add_argument("--shared-reader", type=Path)
    parser.add_argument("--desktop-sampler", type=Path, help="opt in to the three scoped desktop marker pixels")
    args = parser.parse_args()
    package = args.package.resolve(strict=True)
    if not package.is_relative_to(PROJECT_ROOT / "artifacts"):
        parser.error("use the packaged candidate under the E-drive project artifacts directory")
    fixture = artifact(args.fixture, "VnEngineFixture.exe")
    sampler = artifact(args.desktop_sampler, "OutputCapture.exe") if args.desktop_sampler else None
    receipt = verify_release(package)
    work = Path(tempfile.mkdtemp(prefix="portable-release-check-", dir=PROJECT_ROOT / "work"))
    print(work, flush=True)
    runtime = extract_verified_runtime(package, receipt, work / "unpacked")
    with runtime.open("rb") as executable:
        expected = hashlib.file_digest(executable, "sha256").hexdigest()
    manifest = json.loads((runtime.parent / "BUILD-MANIFEST.json").read_text(encoding="utf-8"))
    if manifest.get("runtime_isolation") == "Win32 app isolation":
        from isolated_player_probe import registered_location
        registered = registered_location()
        for name, checksum in manifest["files"].items():
            if name in ("AppxManifest.xml", "Logo.png", "VnUpscaler.exe") or name.startswith(("ui/", "effects/")):
                with (registered / name).open("rb") as installed:
                    if hashlib.file_digest(installed, "sha256").hexdigest() != checksum:
                        raise ValueError(f"Registered runtime differs from the verified package: {name}")
        flags = ["--fixture", fixture, "--expected-sha256", expected]
        if sampler:
            flags.extend(("--sampler", sampler))
        check = execute_probe("isolated-player", "isolated_player_probe.py", flags, work, expected)
        report = {"status": check["status"], "release": receipt, "scaler_sha256": expected, "checks": [check]}
        (work / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(check["status"], check.get("error", ""), flush=True)
        return int(check["status"] != "pass")
    if not args.shared_reader:
        parser.error("the historical portable package tests require --shared-reader")
    reader = artifact(args.shared_reader, "SharedTextureCheck.exe")
    base = ("--scaler", runtime, "--fixture", fixture)
    checks = [
        ("default-play", "default_play_probe.py", base),
        ("calibration", "remote_input_check_probe.py", ("--scaler", runtime)),
        ("window-persistence", "window_persistence_probe.py", base),
        ("background-window-replacement", "uu_attach_probe.py", base),
        ("cropped-coordinates", "uu_aligned_probe.py", (*base, "--crop")),
        ("native-96-dpi-source", "uu_aligned_probe.py", (*base, "--legacy-dpi", "--crop")),
        ("owned-root-modal", "uu_aligned_probe.py", (*base, "--root-modal")),
        ("owned-child-modal", "uu_aligned_probe.py", (*base, "--child-modal")),
        ("other-app-stacking", "uu_aligned_probe.py", (*base, "--stacking")),
        ("other-topmost-app-stacking", "uu_aligned_probe.py", (*base, "--topmost-stacking")),
        ("obs-publication", "gui_publication_probe.py", (*base, "--reader", reader)),
    ]
    if sampler:
        checks.append(("desktop-video", "aligned_desktop_capture_probe.py", ("--scaler", runtime, "--sampler", sampler, "--occluder")))
    report = {"status": "failed", "release": receipt, "scaler_sha256": expected, "checks": []}
    for name, file, flags in checks:
        outcome = execute_probe(name, file, flags, work, expected)
        report["checks"].append(outcome)
        print(name, outcome["status"], flush=True)
        (work / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    report["status"] = "pass" if all(item["status"] == "pass" for item in report["checks"]) else "failed"
    (work / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return 0 if report["status"] == "pass" else 1


if __name__ == "__main__":
    raise SystemExit(main())
