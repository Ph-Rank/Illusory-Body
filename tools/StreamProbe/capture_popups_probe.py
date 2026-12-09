"""Verify detached popup capture using only the project's owned palette windows."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

from run_fixture import (
    CONTROL_CLASS, CREATE_NO_WINDOW, PROJECT_ROOT, artifact, close_ours, find_window, foreground_window,
    is_visible, manifest_metadata, ready_event, wait_for, window_pid,
)


PRIMARY = [44, 82, 126]
OWNED_POPUP = [214, 54, 81]
SAME_PROCESS_POPUP = [173, 98, 224]


def serve(fixture_image, layout, root):
    log = root / f"{layout}.jsonl"
    with log.open("wb") as stdout, (root / f"{layout}.stderr").open("wb") as stderr:
        fixture = subprocess.Popen([str(fixture_image), "--serve", layout], cwd=root, stdout=stdout, stderr=stderr,
                                   creationflags=CREATE_NO_WINDOW)
    try:
        event = wait_for(lambda: ready_event(log, fixture.pid), "own original popup fixture")
        if window_pid(event["hwnd"]) != fixture.pid:
            raise RuntimeError("Popup fixture reported an unexpected source owner")
        return fixture, event["hwnd"]
    except BaseException:
        close_ours(None, fixture)
        raise


def capture(root, scaler, reader, source, label, include):
    manifest = root / f"{label}.vns"
    process = control = None
    try:
        command = [str(scaler), "--window", str(source), "--wgc", "--lanczos", "--render-only", "640x400",
                   "--share-texture", str(manifest)]
        if include:
            command.append("--capture-popups")
        process = subprocess.Popen(command, cwd=scaler.parent, creationflags=CREATE_NO_WINDOW)

        def find_control():
            window = find_window(CONTROL_CLASS, None)
            return window if window and window_pid(window) == process.pid else None

        control = wait_for(find_control, "exact hidden popup scaler")
        if is_visible(control):
            raise RuntimeError("Popup capture opened a visible scaler control")
        wait_for(lambda: manifest_metadata(manifest), "owned shared palette", 16)
        captured = subprocess.run([str(reader), "--read-palette", str(manifest)], cwd=root, capture_output=True,
                                  timeout=12, check=True)
        frame = json.loads(captured.stdout)
        if (frame["producer_pid"], frame["width"], frame["height"]) != (process.pid, 640, 400):
            raise RuntimeError("Popup opt-in changed its source geometry or process")
    finally:
        close_ours(control, process)
    log = scaler.parent / "logs/vn-upscaler.log"
    trace = log.read_text(encoding="utf-8")
    log.rename(root / f"{label}.log")
    present = "WGC secondary windows explicitly enabled for detached output" in trace
    if include != present or manifest.exists():
        raise RuntimeError("The capture log or shared texture cleanup did not match the flag")
    palette = frame["palette_rgba"]
    return {"anchor_rgb": palette[6][:3], "owned_rgb": palette[7][:3], "unowned_rgb": palette[9][:3],
            "frame_rgb_hash": frame["frame_rgb_hash"]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler", required=True)
    parser.add_argument("--fixture", required=True)
    parser.add_argument("--reader", required=True)
    args = parser.parse_args()
    candidate = artifact(args.scaler, "VnUpscaler.exe")
    fixture_image = artifact(args.fixture, "WgcSecondaryWindows.exe")
    reader = artifact(args.reader, "SharedTextureCheck.exe")
    root = Path(tempfile.mkdtemp(prefix="native-popups-", dir=PROJECT_ROOT / "work"))
    print(root, flush=True)
    report = {"status": "failed", "scaler_sha256": hashlib.sha256(candidate.read_bytes()).hexdigest(), "captures": {}}
    fixture = source = None
    try:
        if find_window(CONTROL_CLASS, None) or not (foreground := foreground_window()):
            raise RuntimeError("A separate foreground window and available native instance are required")
        runtime = root / "candidate"
        runtime.mkdir()
        shutil.copytree(candidate.parent / "effects", runtime / "effects")
        scaler = Path(shutil.copyfile(candidate, runtime / candidate.name))
        fixture, source = serve(fixture_image, "same-process", root)
        normal = report["captures"]["default"] = capture(root, scaler, reader, source, "ordinary", False)
        enabled = report["captures"]["same_process"] = capture(root, scaler, reader, source, "same-process-allow", True)
        close_ours(source, fixture)
        fixture, source = serve(fixture_image, "different-process", root)
        external = report["captures"]["different_process"] = capture(root, scaler, reader, source, "different-process-allow", True)
        for sample, owned, unowned in ((normal, PRIMARY, PRIMARY), (enabled, OWNED_POPUP, SAME_PROCESS_POPUP),
                                       (external, OWNED_POPUP, PRIMARY)):
            if [sample["anchor_rgb"], sample["owned_rgb"], sample["unowned_rgb"]] != [PRIMARY, owned, unowned]:
                raise RuntimeError("Observed popup colors did not match the expected process and flag combination")
        if foreground_window() != foreground:
            raise RuntimeError("The popup fixture or detached output changed foreground")
        invalid = subprocess.run([str(scaler), "--capture-popups"], cwd=root, creationflags=CREATE_NO_WINDOW, timeout=5)
        if invalid.returncode != 2:
            raise RuntimeError("Popup capture was accepted without an explicitly detached output")
        report["invalid_interactive_exit_code"] = invalid.returncode
        report["status"] = "pass"
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        report["error"] = str(error)
        if isinstance(error, subprocess.CalledProcessError) and error.stderr:
            report["stderr"] = error.stderr.decode("utf-8", errors="replace")
    finally:
        close_ours(source, fixture)
        (root / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(json.dumps({"status": report["status"], "error": report.get("error")}))
    return int(report["status"] != "pass")


if __name__ == "__main__":
    raise SystemExit(main())
