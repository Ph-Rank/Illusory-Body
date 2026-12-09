"""Verify the normal and explicit FP16 window routes from the same original palette."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

import numpy as np

from verify_scrgb import convert_reference

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "StreamProbe"))
from run_fixture import (
    CONTROL_CLASS, CREATE_NO_WINDOW, PROJECT_ROOT, artifact, close_ours, find_window, foreground_window,
    is_visible, manifest_metadata, ready_event, wait_for, window_pid,
)


def capture(root, scaler, reader, fixture_hwnd, label, flags):
    manifest = root / f"{label}.vns"
    process = control = None
    try:
        command = [str(scaler), "--window", str(fixture_hwnd), "--wgc", "--lanczos", "--render-only", "768x432",
                   "--share-texture", str(manifest), *flags]
        process = subprocess.Popen(command, cwd=scaler.parent, creationflags=CREATE_NO_WINDOW)

        def current_control():
            window = find_window(CONTROL_CLASS, None)
            return window if window and window_pid(window) == process.pid else None

        control = wait_for(current_control, "exact scRGB host control")
        if is_visible(control):
            raise RuntimeError("Explicit background capture displayed a settings window")
        wait_for(lambda: manifest_metadata(manifest), "scRGB output palette metadata", 18)
        readback = subprocess.run([str(reader), "--read-palette", str(manifest)], cwd=root, capture_output=True,
                                  timeout=12, check=True)
        result = json.loads(readback.stdout)
        if (result["producer_pid"], result["width"], result["height"]) != (process.pid, 768, 432):
            raise RuntimeError("The received SDR palette came from an unexpected texture")
    finally:
        close_ours(control, process)
    log = scaler.parent / "logs/vn-upscaler.log"
    trace = log.read_text(encoding="utf-8")
    log.rename(root / f"{label}.log")
    active = [line for line in trace.splitlines() if "Explicit scRGB window capture maps reference white" in line]
    if bool(active) != bool(flags) or manifest.exists():
        raise RuntimeError("The rendering trace or cleanup did not match the requested color mode")
    return result


def check_layered_rejected(root, scaler, image):
    source = event = None
    manifest = root / "layered.vns"
    events = root / "layered-fixture.jsonl"
    try:
        source = subprocess.Popen([str(image), "--layered", "per-pixel", "--no-activate", "--x", "45", "--y", "75",
                                   "--log", str(events)], cwd=root, creationflags=CREATE_NO_WINDOW)
        event = wait_for(lambda: ready_event(events, source.pid), "owned translucent fixture")
        command = [str(scaler), "--attach", str(image), "--wait-seconds", "5", "--scrgb-white", "80",
                   "--render-only", "768x432", "--share-texture", str(manifest)]
        result = subprocess.run(command, cwd=root, creationflags=CREATE_NO_WINDOW, timeout=12)
        trace = (scaler.parent / "logs/vn-upscaler.log").read_text(encoding="utf-8")
        if (result.returncode != 6 or manifest.exists() or "Explicit scRGB mapping needs an opaque source" not in trace
                or "GDIFrameSource 初始化完成" in trace):
            raise RuntimeError("Explicit scRGB unexpectedly ran or fell back on a per-pixel transparent source")
        return result.returncode
    finally:
        close_ours(event["hwnd"] if event else None, source)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler", required=True)
    parser.add_argument("--source", required=True)
    parser.add_argument("--reader", required=True)
    parser.add_argument("--reference", type=Path, required=True)
    parser.add_argument("--layered-fixture")
    args = parser.parse_args()
    candidate = artifact(args.scaler, "VnUpscaler.exe")
    source_image = artifact(args.source, "HdrWindowCapture.exe")
    reader = artifact(args.reader, "SharedTextureCheck.exe")
    root = Path(tempfile.mkdtemp(prefix="live-scrgb-", dir=PROJECT_ROOT / "work"))
    print(root, flush=True)
    report = {"status": "failed", "sha256": hashlib.sha256(candidate.read_bytes()).hexdigest(),
              "reference": str(args.reference), "captures": {}}
    fixture = event = None
    try:
        if find_window(CONTROL_CLASS, None) or not (foreground := foreground_window()):
            raise RuntimeError("A separate foreground window and free native instance are required")
        runtime = root / "candidate"
        runtime.mkdir()
        shutil.copytree(candidate.parent / "effects", runtime / "effects")
        scaler = Path(shutil.copyfile(candidate, runtime / candidate.name))
        stdout = root / "source.jsonl"
        with stdout.open("wb") as out, (root / "source-stderr.txt").open("wb") as err:
            fixture = subprocess.Popen([str(source_image), "--serve", "60000"], cwd=root, stdout=out, stderr=err,
                                       creationflags=CREATE_NO_WINDOW)
        event = wait_for(lambda: ready_event(stdout, fixture.pid), "owned scRGB swapchain fixture")
        if foreground_window() != foreground or window_pid(event["hwnd"]) != fixture.pid:
            raise RuntimeError("The scRGB fixture changed foreground or did not own its source HWND")
        baseline = json.loads(args.reference.read_text(encoding="utf-8-sig"))["patches"]
        linear = np.asarray([(*row["expected_linear"], 1) for row in baseline], dtype=np.float16)
        ordinary = np.asarray([(*row["captured_sdr"], 255) for row in baseline], dtype=np.int16)
        for label, white, curve in (("ordinary", None, None), ("clip80", 80, "clip"), ("shoulder80", 80, None),
                                    ("shoulder203", 203, "shoulder")):
            flags = ["--scrgb-white", str(white)] if white else []
            if curve:
                flags.extend(("--scrgb-curve", curve))
            result = capture(root, scaler, reader, event["hwnd"], label, flags)
            expected = ordinary if white is None else convert_reference(linear[None, ...], white, curve or "shoulder")[0]
            observed = np.asarray(result["palette_rgba"], dtype=np.int16)
            delta = np.abs(observed - np.asarray(expected, dtype=np.int16))
            result.update(max_code_delta=int(delta.max()), exact_channels=int(np.count_nonzero(delta == 0)),
                          expected_rgba=np.asarray(expected, dtype=int).tolist())
            report["captures"][label] = result
            if delta.max() > 1 or foreground_window() != foreground:
                raise RuntimeError(f"{label} deviated beyond one code value or changed the foreground")
        shoulder = report["captures"]["shoulder80"]["palette_rgba"]
        if not shoulder[3][0] < shoulder[4][0] < shoulder[5][0]:
            raise RuntimeError("The explicit shoulder did not preserve the order of three distinct highlights")

        for wrong in (("--scrgb-curve", "clip"), ("--gdi", "--scrgb-white", "80")):
            trial = subprocess.run([str(scaler), *wrong], cwd=root, creationflags=CREATE_NO_WINDOW, timeout=5)
            if trial.returncode != 2:
                raise RuntimeError("Invalid scRGB flag combinations did not fail before startup")
        report["invalid_flags_exit_code"] = 2
        if args.layered_fixture:
            layered = artifact(args.layered_fixture, "VnEngineFixture.exe")
            report["layered_capture_exit_code"] = check_layered_rejected(root, scaler, layered)
        report["status"] = "pass"
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        report["error"] = str(error)
        if isinstance(error, subprocess.CalledProcessError) and error.stderr:
            report["stderr"] = error.stderr.decode(errors="replace")
    finally:
        close_ours(event["hwnd"] if event else None, fixture)
        (root / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(json.dumps({"status": report["status"], "error": report.get("error")}))
    return int(report["status"] != "pass")


if __name__ == "__main__":
    raise SystemExit(main())
