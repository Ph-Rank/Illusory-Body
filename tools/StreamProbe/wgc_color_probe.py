"""Compare actual WGC BGRA8 and FP16 from an original owned source window."""

import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from run_fixture import CREATE_NO_WINDOW, PROJECT_ROOT, artifact, close_ours, ready_event, wait_for


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fixture", default=PROJECT_ROOT / "work/fixtures/bin/VnEngineFixture.exe")
    parser.add_argument("--capture-probe", required=True)
    parser.add_argument("--layered", choices=("uniform", "per-pixel"))
    parser.add_argument("--white", nargs="+", default=["80"], help="Explicit scRGB reference whites in nits")
    args = parser.parse_args()
    fixture = artifact(args.fixture, "VnEngineFixture.exe")
    probe = artifact(args.capture_probe, "OutputCapture.exe")
    work = Path(tempfile.mkdtemp(prefix="wgc-colors-", dir=PROJECT_ROOT / "work"))
    print(work, flush=True)
    logfile = work / "source.jsonl"
    report = {"status": "failed", "fixture": str(fixture), "capture_probe": str(probe), "samples": []}
    process = hwnd = None
    try:
        command = [str(fixture), "--renderer", "gdi", "--x", "300", "--y", "220", "--log", str(logfile)]
        if args.layered:
            command.extend(("--layered", args.layered))
        process = subprocess.Popen(command, cwd=work, creationflags=CREATE_NO_WINDOW)
        event = wait_for(lambda: ready_event(logfile, process.pid), "original WGC fixture ready")
        hwnd = event["hwnd"]
        time.sleep(3)  # Settle the fixture typewriter before the two separate WGC sessions.
        for white in args.white:
            sample = subprocess.run([str(probe), "--compare-native-linear", str(hwnd), str(process.pid),
                                     str(fixture), white], cwd=work, capture_output=True, timeout=12, check=False)
            if sample.returncode:
                raise RuntimeError(sample.stderr.decode("utf-8", errors="replace"))
            report["samples"].append(json.loads(sample.stdout))
        report["status"] = "observed"
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        report["error"] = str(error)
    finally:
        close_ours(hwnd, process)
        result = json.dumps(report, indent=2)
        (work / "result.json").write_text(result + "\n", encoding="utf-8")
        print(result)
    return int(report["status"] != "observed")


if __name__ == "__main__":
    sys.exit(main())
