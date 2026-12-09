"""Exercise only the detached scaler, passive texture bridge and exact WGC window."""

import argparse
from contextlib import ExitStack
import json
from pathlib import Path
import subprocess
import sys
import time

from verify_native_host import (
    KNOWN_DETACHED_SCALER, WORKSPACE, create_source, digest, foreground, pointer_position, scoped_executable,
)
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "StreamProbe"))
from run_fixture import manifest_metadata


def sampling(source, capture, folder, process, hwnd):
    result = subprocess.run(
        [str(capture), "--sample-lab-sunshine", str(hwnd), str(process.pid), str(source)],
        cwd=folder, stdin=subprocess.DEVNULL, capture_output=True, timeout=6,
        creationflags=subprocess.CREATE_NO_WINDOW,
    )
    if result.returncode != 0:
        raise RuntimeError(f"own passive bridge WGC sample failed: {result.stderr.decode(errors='replace').strip()}")
    sample = json.loads(result.stdout)
    if (sample["width"], sample["height"], sample["colored"]) != (640, 480, 256):
        raise RuntimeError("unexpected detached picture size or nonblack coverage")
    return sample


def run(folder, source, scaler, capture, report):
    before_focus, before_cursor = foreground()[0], pointer_position()
    expected = {"R": (219, 47, 47), "G": (47, 219, 47), "B": (47, 47, 219)}
    with ExitStack() as cleanup:
        process, hwnd, _ = create_source(folder, source, cleanup, scaler, report)
        rows = []
        generations = []
        for tint in "RGBR":
            (folder / "source-color.txt").write_text(tint + "\n", encoding="ascii")
            deadline = time.monotonic() + 3
            while time.monotonic() < deadline:
                sample = sampling(source, capture, folder, process, hwnd)
                if all(abs(pixel - original) <= 2 for pixel, original in zip(sample["center_rgb"], expected[tint], strict=True)):
                    rows.append(sample)
                    lines = manifest_metadata(folder / "bridge-source.vns").decode("ascii").splitlines()
                    if len(lines) != 5 or lines[0] != "vn-shared-texture 1" or lines[2].split()[:2] != ["640", "480"]:
                        raise RuntimeError("unexpected shared export size or manifest generation format")
                    generations.append({"resource": lines[1], "producer_pid": int(lines[4]), "format": int(lines[2].split()[2])})
                    break
            else:
                raise RuntimeError(f"the detached source did not advance to {tint}")
            if foreground()[0] != before_focus or pointer_position() != before_cursor:
                raise RuntimeError("physical cursor or foreground changed during a passive sample")
        hits = [row["sample_hash"] for row in rows]
        if len(set(hits)) != 3 or hits[0] != hits[3]:
            raise RuntimeError("the passive bridge did not retain the original fixture sequence")
        report["samples"] = rows
        report["manifest_generations"] = generations
        report["one_manifest_generation_for_all_samples"] = all(item == generations[0] for item in generations)
        report["foreground_and_cursor_preserved"] = True
    if (folder / "bridge-source.vns").exists():
        raise RuntimeError("scaler did not release the session manifest")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--source-sha256", required=True)
    parser.add_argument("--capture-sha256", required=True)
    parser.add_argument("--scaler", type=Path, required=True)
    args = parser.parse_args()
    folder = args.work.resolve()
    if folder.parent != WORKSPACE / "work" or not folder.name.startswith("sunshine-windows-host-") or folder.exists():
        parser.error("use a fresh E-drive Sunshine source test directory")
    source = scoped_executable(WORKSPACE / "artifacts" / "sunshine-source" / "VnSunshineSource.exe",
                               "VnSunshineSource.exe", args.source_sha256.lower())
    capture = scoped_executable(WORKSPACE / "artifacts" / "sunshine-source" / "OutputCapture.exe",
                                "OutputCapture.exe", args.capture_sha256.lower())
    scaler = scoped_executable(args.scaler, "VnUpscaler.exe", KNOWN_DETACHED_SCALER)
    folder.mkdir(exist_ok=False)
    report = {
        "status": "fail", "network_started": False,
        "source_sha256": digest(source, "sha256"), "capture_sha256": digest(capture, "sha256"),
        "scaler_sha256": KNOWN_DETACHED_SCALER,
    }
    try:
        run(folder, source, scaler, capture, report)
        report["status"] = "pass"
    except Exception as error:
        report["error"] = str(error)
    (folder / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(report["status"], report.get("error", folder))
    return 0 if report["status"] == "pass" else 1


if __name__ == "__main__":
    raise SystemExit(main())
