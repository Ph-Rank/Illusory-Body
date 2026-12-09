"""Time an owned Win32 fixture message through GDI, WGC and one shared-texture reader."""

import argparse
import ctypes as C
import hashlib
import json
import math
from pathlib import Path
from queue import Empty, Queue
import random
import shutil
import statistics
import subprocess
import tempfile
from threading import Thread
import time

from attach_probe import launch_fixture
from capture_latency_probe import EFFECTS
from run_fixture import (
    CONTROL_CLASS, CREATE_NO_WINDOW, PROJECT_ROOT, artifact, close_ours, find_window,
    foreground_window, is_visible, manifest_metadata, post_message, wait_for, window_pid,
)
from stream_probe import cursor_position


MARKER_MESSAGE = 0x8032
KERNEL = C.WinDLL("kernel32", use_last_error=True)
for counter_function in (KERNEL.QueryPerformanceCounter, KERNEL.QueryPerformanceFrequency):
    counter_function.argtypes = (C.POINTER(C.c_longlong),)
    counter_function.restype = C.c_int


def query(function):
    value = C.c_longlong()
    if not function(C.byref(value)):
        raise C.WinError(C.get_last_error())
    return value.value


def reader_lines(sink, path, queue):
    with path.open("w", encoding="ascii") as archive:
        for row in sink.stdout:
            archive.write(row)
            archive.flush()
            queue.put(row)
    queue.put(None)


def next_reader_value(queue, description):
    try:
        raw = queue.get(timeout=5)
    except Empty as error:
        raise RuntimeError(f"Timed out waiting for {description}") from error
    if raw is None:
        raise RuntimeError(f"Texture reader exited before {description}")
    return json.loads(raw)


def summarize(samples):
    ordered = sorted(samples)
    return {"min_ms": round(ordered[0], 3), "p50_ms": round(statistics.median(ordered), 3),
            "p95_ms": round(ordered[math.ceil(len(ordered) * 0.95) - 1], 3), "max_ms": round(ordered[-1], 3)}


def correlate(log, pid, samples, frequency):
    stages = {"timing-dispatched": {}, "timing-drawn": {}}
    for row in map(json.loads, log.read_text(encoding="utf-8").splitlines()):
        if row["event"] in stages and row["pid"] == pid:
            stage = stages[row["event"]]
            if row["marker"] in stage:
                raise RuntimeError("Original fixture recorded the same marker twice")
            stage[row["marker"]] = row["qpc"]
    expected = {item["marker"] for item in samples}
    if any(set(values) != expected for values in stages.values()):
        raise RuntimeError("Source dispatch and draw markers did not match the reader")
    phases = {"post_to_dispatch": [], "dispatch_to_gdi_flush": [], "gdi_flush_to_readback": [], "post_to_readback": []}
    for item in samples:
        marker = item["marker"]
        before = item["pre_post_qpc"]
        dispatch = item["dispatch_qpc"] = stages["timing-dispatched"][marker]
        drawn = item["gdi_flush_qpc"] = stages["timing-drawn"][marker]
        receive = item["reader_qpc"]
        if not before <= dispatch <= drawn <= receive:
            raise RuntimeError(f"QPC phase ordering was out of sequence for marker {marker}")
        for name, difference in zip(phases, (dispatch - before, drawn - dispatch, receive - drawn, receive - before), strict=True):
            phases[name].append(difference * 1000 / frequency)
    return {name: summarize(values) for name, values in phases.items()}


def run(work, args, candidate, fixture, reader, mode, effect, frequency):
    work.mkdir()
    runtime = work / "candidate"
    runtime.mkdir()
    shutil.copytree(candidate.parent / "effects", runtime / "effects")
    scaler = Path(shutil.copyfile(candidate, runtime / candidate.name))
    output = work / "capture.vns"
    original_log = work / "original.jsonl"
    report = {"status": "failed", "mode": mode, "effect": effect, "samples": []}
    source = event = process = control = sink = drain = None
    try:
        foreground, cursor = foreground_window(), cursor_position()
        if find_window(CONTROL_CLASS, None) or not foreground:
            raise RuntimeError("Need an unused scaler slot and a separate foreground window")
        source, event = launch_fixture(fixture, work, original_log, 260, activate=False, timing_marker=True)
        flags = ("--window", str(event["hwnd"]), "--wgc", "--render-only", "1600x1080", "--share-texture", str(output),
                 "--gpu", args.gpu, "--max-fps", str(args.max_fps), EFFECTS[effect])
        process = subprocess.Popen([str(scaler), *flags], cwd=runtime, creationflags=CREATE_NO_WINDOW)

        def owned_control():
            window = find_window(CONTROL_CLASS, None)
            return window if window and window_pid(window) == process.pid else None

        control = wait_for(owned_control, "hidden timing control")
        if is_visible(control):
            raise RuntimeError("The timing route showed the control window")
        info = wait_for(lambda: manifest_metadata(output), "owned startup texture", 18).decode("ascii").splitlines()
        width, height, _ = map(int, info[2].split())
        if (width, height, int(info[4])) != (1440, 1080, process.pid):
            raise RuntimeError("Unexpected live texture dimensions or PID")
        report["adapter_luid"] = [int(value) for value in info[3].split()]
        with (work / "reader-stderr.txt").open("w", encoding="utf-8") as errors:
            sink = subprocess.Popen([str(reader), "--watch-markers", str(output), mode, str(args.samples + 1)], cwd=work,
                                    stdout=subprocess.PIPE, stderr=errors, encoding="ascii", creationflags=CREATE_NO_WINDOW)
            queue = Queue()
            drain = Thread(target=reader_lines, args=(sink, work / "reader.jsonl", queue), daemon=True)
            drain.start()
            initial = next_reader_value(queue, "marker zero")
            if initial["marker"] != 0 or initial["producer_pid"] != process.pid:
                raise RuntimeError("Wrong initial marker on the shared stream")
            time.sleep(2.0)  # Remove the original scene's initial typewriter motion from measured samples.
            rng = random.Random(args.seed)
            for marker in rng.sample(range(1, 512), args.samples):
                time.sleep(rng.uniform(0.065, 0.145))
                if window_pid(event["hwnd"]) != source.pid:
                    raise RuntimeError("The marker window no longer belongs to the started fixture")
                before = query(KERNEL.QueryPerformanceCounter)
                if not post_message(event["hwnd"], MARKER_MESSAGE, marker, 0):
                    raise C.WinError(C.get_last_error())
                entry = next_reader_value(queue, f"marker {marker}")
                if entry["marker"] != marker or entry["producer_pid"] != process.pid:
                    raise RuntimeError(f"The owned texture did not deliver marker {marker} in order: {entry}")
                report["samples"].append({"marker": marker, "pre_post_qpc": before, "reader_qpc": entry["qpc"], "rgb": entry["rgb"]})
            report["reader"] = next_reader_value(queue, "reader summary")
            if sink.wait(timeout=3) or report["reader"]["changes"] != args.samples + 1:
                raise RuntimeError("Shared-texture reader did not finish every marker")
        if foreground_window() != foreground or cursor_position() != cursor:
            raise RuntimeError("Foreground or physical cursor changed during the sample")
        report["timings"] = correlate(original_log, source.pid, report["samples"], frequency)
        report["status"] = "pass"
    finally:
        if sink is not None and sink.poll() is None:
            sink.terminate()
            sink.wait(timeout=3)
        if drain is not None:
            drain.join(timeout=3)
        close_ours(control, process)
        close_ours(event["hwnd"] if event else None, source)
        if output.exists():
            report["status"] = "failed"
            raise RuntimeError("The owned texture manifest was not removed")
        (work / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for flag in ("scaler", "fixture", "reader"):
        parser.add_argument(f"--{flag}", required=True)
    parser.add_argument("--case", action="append", default=[], metavar="EFFECT:MODE",
                        help="run an effect and either poll or event, in the supplied order")
    parser.add_argument("--samples", type=int, default=32)
    parser.add_argument("--max-fps", type=int, default=60)
    parser.add_argument("--seed", type=int, default=462801)
    parser.add_argument("--gpu", choices=("auto", "min-power", "high-performance"), default="auto")
    args = parser.parse_args()
    cases = [item.split(":") for item in (args.case or ["cunny:poll", "cunny:event", "cunny:event", "cunny:poll"])]
    if any(len(case) != 2 or case[0] not in EFFECTS or case[1] not in ("event", "poll") for case in cases):
        parser.error("Choose cases like cunny:poll and lanczos:event")
    if not 3 <= args.samples <= 128 or not 12 <= args.max_fps <= 1000:
        parser.error("Choose 3–128 turns and an effect cap of 12–1000 fps")
    binaries = [artifact(path, name) for path, name in ((args.scaler, "VnUpscaler.exe"),
                (args.fixture, "VnEngineFixture.exe"), (args.reader, "SharedTextureCheck.exe"))]
    root = Path(tempfile.mkdtemp(prefix="input-to-texture-", dir=PROJECT_ROOT / "work"))
    print(root, flush=True)
    result = {"status": "failed", "sample_count_per_case": args.samples, "max_fps": args.max_fps,
              "seed": args.seed, "cases": args.case, "qpc_frequency": query(KERNEL.QueryPerformanceFrequency),
              "binaries_sha256": {path.name: hashlib.sha256(path.read_bytes()).hexdigest() for path in binaries}, "runs": []}
    try:
        for index, (effect, mode) in enumerate(cases, 1):
            case = run(root / f"{index}-{effect}-{mode}", args, *binaries, mode, effect, result["qpc_frequency"])
            result["runs"].append(case)
        result["status"] = "pass"
    except (OSError, RuntimeError, ValueError, KeyError, subprocess.SubprocessError) as error:
        result["error"] = str(error)
    finally:
        (root / "result.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
        print(json.dumps({"status": result["status"], "runs": len(result["runs"]), "error": result.get("error")}))
    return int(result["status"] != "pass")


if __name__ == "__main__":
    raise SystemExit(main())
