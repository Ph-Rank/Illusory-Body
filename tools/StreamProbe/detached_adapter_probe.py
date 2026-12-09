"""Validate exact DXGI selection and the lifetime of an explicit detached window."""

import argparse
import csv
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

from attach_probe import launch_fixture
from run_fixture import (
    CONTROL_CLASS, CREATE_NO_WINDOW, PROJECT_ROOT, WM_HOTKEY, WM_KEYDOWN, artifact, close_ours, find_window,
    foreground_window, is_visible, manifest_metadata, post_message, wait_for, window_pid,
)
from stream_probe import cursor_position


def start(exe, cmd, root):
    return subprocess.Popen([str(exe), *cmd], cwd=root, creationflags=CREATE_NO_WINDOW)


def assert_status(exe, args, root, expected):
    status = subprocess.run([str(exe), *args], cwd=root, creationflags=CREATE_NO_WINDOW, timeout=8).returncode
    if status != expected:
        raise RuntimeError(f"Expected CLI exit code {expected}, got {status}")


def record_adapters(exe, reader, root):
    tsv = root / "adapters.tsv"
    assert_status(exe, ["--list-gpus", str(tsv)], root, 0)
    original_bytes = tsv.read_bytes()
    with tsv.open(encoding="utf-8", newline="") as file:
        rows = list(csv.DictReader(file, dialect="excel-tab"))
    assert_status(exe, ["--list-gpus", str(tsv)], root, 4)
    assert_status(exe, ["--list-gpus", str(tsv), "--hidden"], root, 2)
    if not rows or tsv.read_bytes() != original_bytes:
        raise RuntimeError("DXGI inventory was empty or overwrote an existing report")
    raw = subprocess.run([str(reader), "--adapters"], capture_output=True, check=True, timeout=6).stdout
    reference = json.loads(raw)["adapters"]
    exact = [(f'{item["low_luid"]},{item["high_luid"]}', item["index"], item["vendor"], item["device"], item["software"])
             for item in reference]
    observed = [(item["LUID"], int(item["DXGI index"]), int(item["Vendor"], 16), int(item["Device"], 16),
                 item["Type"] == "software") for item in rows]
    if exact != observed or len({item[0] for item in observed}) != len(observed):
        raise RuntimeError("The product and independent DXGI inventories disagreed")
    return rows


def run_device(root, exe, fixture, reader, target, failure=False):
    root.mkdir()
    manifest = root / "out.vns"
    source = native = event = panel = None
    log = exe.parent / "logs/vn-upscaler.log"
    try:
        source, event = launch_fixture(fixture, root, root / "original.jsonl", 280, activate=False)
        command = ["--window", str(event["hwnd"]), "--lanczos", "--render-only", "1600x1080",
                   "--share-texture", str(manifest), "--gpu-luid", target, "--wgc"]
        native = start(exe, command, root)
        if failure:
            code = native.wait(timeout=8)
            if code != 6 or manifest.exists():
                raise RuntimeError("Missing adapter did not exit 6 and clean up the shared manifest")
            trace = log.read_text(encoding="utf-8")
            if f"Specified DXGI adapter LUID {target} is unavailable" not in trace:
                raise RuntimeError("Did not fail at exact adapter lookup")
            return {"expected_exit": 6, "actual_exit": code, "luid": target}

        def temporary_panel():
            hwnd = find_window(CONTROL_CLASS, None)
            return hwnd if hwnd and window_pid(hwnd) == native.pid else None

        panel = wait_for(temporary_panel, "hidden exact-adapter control")
        if is_visible(panel):
            raise RuntimeError("Explicit detached mode showed its control panel")
        raw = wait_for(lambda: manifest_metadata(manifest), "exact graphics adapter output", 15).decode("ascii").splitlines()
        if raw[3].replace(" ", ",") != target or int(raw[4]) != native.pid:
            raise RuntimeError("The detached manifest didn't come from the requested adapter and process")
        sample = [str(reader), "--read-manifest", str(manifest)]
        first = json.loads(subprocess.run(sample, cwd=root, capture_output=True, check=True, timeout=12).stdout)
        if (first["width"], first["height"], first["producer_pid"]) != (1440, 1080, native.pid) or first["color_samples"] < 20:
            raise RuntimeError("The exact output adapter failed to export the original pixels")
        if not post_message(panel, WM_HOTKEY, 201, 0) or not post_message(event["hwnd"], WM_KEYDOWN, 0x71, 0):
            raise RuntimeError("Could not post the scoped hotkey guard and original motion command")
        time.sleep(0.3)
        further = json.loads(subprocess.run(sample, cwd=root, capture_output=True, check=True, timeout=12).stdout)
        if further["generation"] != first["generation"] or further["frame_rgb_hash"] == first["frame_rgb_hash"]:
            raise RuntimeError("The detached control switched generation or stopped on its posted hotkey")
        close_ours(event["hwnd"], source)
        code = native.wait(timeout=8)
        if code or manifest.exists() or find_window(CONTROL_CLASS, None):
            raise RuntimeError("Closing just the original source did not retire the exporter cleanly")
        return {"expected_exit": 0, "actual_exit": code, "luid": target, "motion_stayed_same_generation": True}
    finally:
        close_ours(panel, native)
        close_ours(event["hwnd"] if event else None, source)
        if log.exists():
            log.rename(root / "scaler.log")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for binary in ("scaler", "fixture", "reader"):
        parser.add_argument(f"--{binary}", required=True)
    args = parser.parse_args()
    candidate = artifact(args.scaler, "VnUpscaler.exe")
    fixture = artifact(args.fixture, "VnEngineFixture.exe")
    reader = artifact(args.reader, "SharedTextureCheck.exe")
    root = Path(tempfile.mkdtemp(prefix="detached-adapters-", dir=PROJECT_ROOT / "work"))
    print(root, flush=True)
    report = {"status": "failed", "scaler_sha256": hashlib.sha256(candidate.read_bytes()).hexdigest(), "available_cases": []}
    try:
        foreground, cursor = foreground_window(), cursor_position()
        if not foreground or find_window(CONTROL_CLASS, None):
            raise RuntimeError("Need an idle native session and a separate foreground window")
        runtime = root / "candidate"
        runtime.mkdir()
        shutil.copytree(candidate.parent / "effects", runtime / "effects")
        exe = Path(shutil.copyfile(candidate, runtime / candidate.name))
        rows = record_adapters(exe, reader, root)
        bad = next(value for value in ("4294967295,-2147483648", "0,0") if value not in {item["LUID"] for item in rows})
        for value in ("4294967296,0", "0,2147483648", "0,-2147483649", "1,+2", "1, 2", "1,2x", "-1,0"):
            assert_status(exe, ["--gpu-luid", value], root, 2)
        assert_status(exe, ["--gpu-luid", bad, "--gpu", "auto"], root, 2)
        report["missing_adapter"] = run_device(root / "unavailable", exe, fixture, reader, bad, failure=True)
        for item in rows:
            if item["Type"] == "hardware":
                report["available_cases"].append(run_device(root / f'adapter-{item["DXGI index"]}', exe, fixture, reader, item["LUID"]))
        if foreground_window() != foreground or cursor_position() != cursor:
            raise RuntimeError("The requested exact source test altered focus or the physical mouse")
        report["status"] = "pass"
    except (OSError, RuntimeError, ValueError, KeyError, StopIteration, subprocess.SubprocessError) as error:
        report["error"] = str(error)
    finally:
        (root / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(json.dumps({"status": report["status"], "error": report.get("error")}))
    return int(report["status"] != "pass")


if __name__ == "__main__":
    raise SystemExit(main())
