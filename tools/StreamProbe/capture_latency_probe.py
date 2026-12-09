"""Measure Windows compositor to scaler-fence timing while an owned fixture sends live frames."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time

from attach_probe import launch_fixture
from run_fixture import (
    CONTROL_CLASS, CREATE_NO_WINDOW, PROJECT_ROOT, WM_KEYDOWN, artifact, close_ours, find_window,
    foreground_window, is_visible, manifest_metadata, post_message, wait_for, window_pid,
)


EFFECTS = {"cunny": "--cunny", "hybrid": "--ravu-cunny-dialogue", "ravu": "--ravu-lite", "lanczos": "--lanczos"}
COUNTERS = re.compile(r"VN WGC (compositor|dequeued)-to-fence: (.+)")


def run(work, candidate, fixture, reader, preset, duration, max_rate):
    work.mkdir()
    runtime = work / "candidate"
    runtime.mkdir()
    shutil.copytree(candidate.parent / "effects", runtime / "effects")
    scaler = Path(shutil.copyfile(candidate, runtime / candidate.name))
    manifest = work / "capture.vns"
    source = event = process = control = sink = None
    try:
        if find_window(CONTROL_CLASS, None) or not (foreground := foreground_window()):
            raise RuntimeError("Need a free native slot and a separate stable foreground")
        source, event = launch_fixture(fixture, work, work / "original.jsonl", 260, activate=False)
        time.sleep(2.3)  # Exclude the fixture's initial typewriter animation before starting the run.
        flags = ("--window", str(event["hwnd"]), "--wgc", "--hidden", "--render-only", "1600x1080",
                 "--share-texture", str(manifest), "--measure", "--max-fps", str(max_rate), EFFECTS[preset])
        process = subprocess.Popen([str(scaler), *flags], cwd=work, creationflags=CREATE_NO_WINDOW)

        def owned_control():
            window = find_window(CONTROL_CLASS, None)
            return window if window and window_pid(window) == process.pid else None

        control = wait_for(owned_control, "hidden timing control")
        if is_visible(control):
            raise RuntimeError("Timing check did not stay in background mode")
        wait_for(lambda: manifest_metadata(manifest), "first live texture metadata", 18)
        ready = [str(reader), "--drain-manifest", str(manifest), str(duration)]
        sink = subprocess.Popen(ready, cwd=work, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                creationflags=CREATE_NO_WINDOW)
        time.sleep(0.35)
        if not post_message(event["hwnd"], WM_KEYDOWN, 0x71, 0):
            raise RuntimeError("Could not start the scoped fixture's animation")
        output, errors = sink.communicate(timeout=(duration / 1000) + 12)
        if sink.returncode:
            raise RuntimeError(f"Continuous texture reader reported {sink.returncode}: {errors.decode(errors='replace')}")
        diagnostic = json.loads(output)
        if (diagnostic["producer_pid"], diagnostic["width"], diagnostic["height"]) != (process.pid, 1440, 1080):
            raise RuntimeError("Read timing from an unexpected image or process")
        if foreground_window() != foreground or diagnostic["frames"] < 10:
            raise RuntimeError("Expected live frames throughout the occupied sample with unchanged foreground")
    finally:
        if sink is not None and sink.poll() is None:
            sink.terminate()
            sink.wait(timeout=3)
        close_ours(control, process)
        close_ours(event["hwnd"] if event else None, source)

    trace = (runtime / "logs/vn-upscaler.log").read_text(encoding="utf-8")
    matches = COUNTERS.findall(trace)
    if len(matches) != 2 or {key for key, _ in matches} != {"compositor", "dequeued"}:
        raise RuntimeError("Expected one WGC compositor and one dequeued frame timing series")
    stats = {}
    for phase, values in matches:
        parsed = {key: value for key, value in re.findall(r"(\w+)=([\d,]+)", values)}
        summary = {key: int(value) for key, value in parsed.items() if key != "bins"}
        histogram = [int(value) for value in parsed["bins"].split(",")]
        if sum(histogram) != summary["samples"] or len(histogram) != 9:
            raise RuntimeError("Timing histogram did not account for each sample")
        if phase == "dequeued" and (summary["samples"] < 10 or summary["invalid"]):
            raise RuntimeError("No valid dequeued-to-fence series arrived")
        stats[phase] = {**summary, "bins": histogram}
    return {"preset": preset, "drain": diagnostic, "timings": stats}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler", required=True)
    parser.add_argument("--fixture", required=True)
    parser.add_argument("--reader", required=True)
    parser.add_argument("--presets", nargs="+", choices=tuple(EFFECTS), default=("cunny", "hybrid", "hybrid", "cunny"))
    parser.add_argument("--duration", type=int, default=5500)
    parser.add_argument("--max-fps", type=int, default=30)
    args = parser.parse_args()
    if not 3000 <= args.duration <= 60000 or not 12 <= args.max_fps <= 1000:
        parser.error("Choose a 3000–60000 ms duration and an effect cap of 12–1000 fps")
    candidate = artifact(args.scaler, "VnUpscaler.exe")
    fixture = artifact(args.fixture, "VnEngineFixture.exe")
    reader = artifact(args.reader, "SharedTextureCheck.exe")
    root = Path(tempfile.mkdtemp(prefix="capture-latency-", dir=PROJECT_ROOT / "work"))
    print(root, flush=True)
    result = {"status": "failed", "candidate": str(candidate), "sha256": hashlib.sha256(candidate.read_bytes()).hexdigest(),
              "duration_ms": args.duration, "max_fps": args.max_fps, "runs": []}
    try:
        for index, effect in enumerate(args.presets, 1):
            result["runs"].append(run(root / f"{index}-{effect}", candidate, fixture, reader,
                                      effect, args.duration, args.max_fps))
        result["status"] = "pass"
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        result["error"] = str(error)
    finally:
        (root / "result.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
        print(json.dumps({"status": result["status"], "runs": len(result["runs"]), "error": result.get("error")}))
    return int(result["status"] != "pass")


if __name__ == "__main__":
    raise SystemExit(main())
