"""Run paired CPU/GPU-engine measurements with the original local VN fixture."""

import argparse
import ctypes as C
import ctypes.wintypes as W
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/StreamProbe"))
from run_fixture import (
    CONTROL_CLASS, CREATE_NO_WINDOW, TITLE, artifact, close_ours, find_window,
    foreground_window, get_property, post_message, ready_event, visible_scaler, wait_for, window_pid,
)

GPU_SAMPLER = r"""
$targetPid = [int]$env:VN_PERF_TARGET_PID
$limit = [int]$env:VN_PERF_SAMPLE_COUNT
$prefix = "pid_$($targetPid)_"
$filter = "Name LIKE '$($prefix)%'"
$samples = @()
for ($sampleIndex = 0; $sampleIndex -lt $limit; $sampleIndex++) {
  $rows = @(Get-CimInstance -ClassName Win32_PerfRawData_GPUPerformanceCounters_GPUEngine -Filter $filter -ErrorAction Stop |
    Where-Object { $_.Name.StartsWith($prefix) } |
    Select-Object Name,RunningTime,Timestamp_Sys100NS,Frequency_Sys100NS)
  $samples += [pscustomobject]@{ Stamp = [DateTimeOffset]::UtcNow.ToString('o'); Engines = $rows }
  if ($sampleIndex + 1 -lt $limit) { Start-Sleep -Milliseconds 900 }
}
ConvertTo-Json -InputObject $samples -Depth 4 -Compress
"""
DIRTY = re.compile(
    r"VN dirty frames: full (\d+), partial (\d+), unchanged (\d+), comparison timeouts (\d+)"
)
BACKEND = re.compile(r"VN backend metrics: ([\w= ]+)")
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
WM_KEYDOWN = 0x0100
WM_KEYUP = 0x0101
VK_RETURN = 0x0D


def process_ticks(pid: int) -> tuple[int, int]:
    kernel = C.WinDLL("kernel32", use_last_error=True)
    kernel.OpenProcess.argtypes = [W.DWORD, W.BOOL, W.DWORD]
    kernel.OpenProcess.restype = W.HANDLE
    kernel.CloseHandle.argtypes = [W.HANDLE]
    kernel.CloseHandle.restype = W.BOOL
    kernel.GetProcessTimes.argtypes = [W.HANDLE] + [C.POINTER(W.FILETIME)] * 4
    kernel.GetProcessTimes.restype = W.BOOL

    handle = kernel.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if not handle:
        raise OSError(C.get_last_error(), "Cannot query fixture scaler CPU time")
    try:
        times = [W.FILETIME() for _ in range(4)]
        if not kernel.GetProcessTimes(handle, *(C.byref(value) for value in times)):
            raise OSError(C.get_last_error(), "Cannot get scaler CPU times")
        return tuple((value.dwHighDateTime << 32) | value.dwLowDateTime for value in times[2:])
    finally:
        kernel.CloseHandle(handle)


def event_count(path: Path, pid: int) -> int:
    count = 0
    for row in path.read_bytes().splitlines():
        try:
            record = json.loads(row)
        except ValueError:
            continue
        if record.get("event") == "advance" and record.get("pid") == pid:
            count += 1
    return count


def aggregate_gpu(samples: list[dict], pid: int) -> dict:
    engine_stats = {}
    for first, second in zip(samples, samples[1:]):
        observed = {value["Name"]: value for value in first["Engines"]}
        for after in second["Engines"]:
            name = after["Name"]
            if not name.startswith(f"pid_{pid}_") or name not in observed:
                continue
            before = observed[name]
            wall = int(after["Timestamp_Sys100NS"]) - int(before["Timestamp_Sys100NS"])
            busy = int(after["RunningTime"]) - int(before["RunningTime"])
            if wall <= 0 or not 0 <= busy <= wall * 2:
                continue
            totals = engine_stats.setdefault(name, {"busy_ticks": 0, "wall_ticks": 0, "slices": 0})
            totals["busy_ticks"] += busy
            totals["wall_ticks"] += wall
            totals["slices"] += 1
    return {"samples": len(samples), "per_engine_ticks": engine_stats}


def run_case(
    scaler_path: Path, fixture_path: Path, target: Path, partial: bool,
    renderer: str, width: int, height: int, seconds: int, capture: str, experiment: str,
) -> dict:
    if find_window(CONTROL_CLASS, TITLE):
        raise RuntimeError("An existing VN Upscaler window owns this desktop")
    target.mkdir(parents=True, exist_ok=False)
    shutil.copytree(scaler_path.parent / "effects", target / "effects")
    local_scaler = target / scaler_path.name
    shutil.copyfile(scaler_path, local_scaler)

    fixture = scaler = sampler = None
    fixture_hwnd = None
    trace = target / "fixture.jsonl"
    sampler_log = target / "gpu-counter-stderr.txt"
    sampler_out = target / "gpu-counter.json"
    captures = {}
    try:
        fixture = subprocess.Popen(
            [str(fixture_path), "--renderer", renderer, "--width", str(width), "--height", str(height),
             "--log", str(trace)],
            cwd=target, creationflags=CREATE_NO_WINDOW,
        )
        event = wait_for(lambda: ready_event(trace, fixture.pid), "VN performance fixture")
        fixture_hwnd = event["hwnd"]
        wait_for(lambda: foreground_window() == fixture_hwnd, "fixture foreground ownership")

        command = [str(local_scaler), "--window", str(fixture_hwnd), "--stream",
                   "--dialogue", "--hidden", "--measure"]
        if partial:
            command.append("--partial-gpu" if experiment == "gpu" else "--partial")
        if capture == "gdi":
            command.append("--gdi")
        scaler = subprocess.Popen(command, cwd=target, creationflags=CREATE_NO_WINDOW)
        output = wait_for(lambda: visible_scaler(fixture_hwnd, scaler.pid),
                          "effect application visible", 25)
        destination = tuple(C.c_ssize_t(get_property(output, f"Magpie.Dest{name}") or 0).value
                            for name in ("Left", "Top", "Right", "Bottom"))
        destination_size = (destination[2] - destination[0], destination[3] - destination[1])
        time.sleep(1.25)
        if window_pid(fixture_hwnd) != fixture.pid:
            raise RuntimeError("Test fixture window belongs to a different process")
        environment = dict(
            os.environ,
            VN_PERF_TARGET_PID=str(scaler.pid),
            VN_PERF_SAMPLE_COUNT=str(max(3, min(seconds - 3, 30))),
        )
        powershell = Path(os.environ["WINDIR"]) / "System32/WindowsPowerShell/v1.0/powershell.exe"
        with sampler_out.open("wb") as output_file, sampler_log.open("wb") as errors:
            sampler = subprocess.Popen(
                [str(powershell), "-NoProfile", "-NonInteractive", "-Command", GPU_SAMPLER],
                cwd=target, creationflags=CREATE_NO_WINDOW, env=environment,
                stdout=output_file, stderr=errors,
            )

        initial_kernel, initial_user = process_ticks(scaler.pid)
        initial_event_count = event_count(trace, fixture.pid)
        start = time.monotonic()
        sent = 0
        for next_second in range(0, seconds - 1, 3):
            while time.monotonic() - start < next_second:
                time.sleep(0.04)
            if (fixture.poll() is not None or scaler.poll() is not None
                or window_pid(fixture_hwnd) != fixture.pid or window_pid(output) != scaler.pid):
                raise RuntimeError("Target fixture or output disappeared during a measurement")
            if not post_message(fixture_hwnd, WM_KEYDOWN, VK_RETURN, 1):
                raise RuntimeError("Could not advance the verified fixture dialogue")
            post_message(fixture_hwnd, WM_KEYUP, VK_RETURN, 0xC0000001)
            sent += 1
        while time.monotonic() - start < seconds:
            time.sleep(0.04)
        end = time.monotonic()
        final_kernel, final_user = process_ticks(scaler.pid)
        advances = event_count(trace, fixture.pid) - initial_event_count
        if advances != sent:
            raise RuntimeError(f"Fixture processed {advances} of {sent} scheduled advances")
        captures.update(
            scaler_pid=scaler.pid, renderer=renderer, capture=capture,
            partial_requested=partial, experiment=experiment,
            source_size=[width, height], output_size=list(destination_size), seconds=round(end - start, 4),
            phase_advances=advances, kernel_100ns_delta=final_kernel - initial_kernel,
            user_100ns_delta=final_user - initial_user,
        )
        try:
            sampler_result = sampler.wait(timeout=4)
        except subprocess.TimeoutExpired:
            sampler_result = None
        if sampler_result == 0:
            payload = sampler_out.read_bytes()
            encoding = "utf-16" if payload.startswith((b"\xff\xfe", b"\xfe\xff")) else "utf-8"
            samples = json.loads(payload.decode(encoding))
            captures["gpu"] = aggregate_gpu(samples, scaler.pid)
        else:
            captures["gpu"] = {"status": "unavailable", "counter_process_status": sampler_result}
    finally:
        if sampler is not None and sampler.poll() is None:
            sampler.terminate()
            sampler.wait(timeout=4)
        close_ours(find_window(CONTROL_CLASS, TITLE), scaler)
        close_ours(fixture_hwnd, fixture)

    host_log = target / "logs/vn-upscaler.log"
    if host_log.is_file():
        text = host_log.read_text(encoding="utf-8", errors="replace")
        captures["vn_dirty_sessions"] = [
            dict(zip(("full", "partial", "unchanged", "timeouts"), map(int, found), strict=True))
            for found in DIRTY.findall(text)
        ]
        captures["partial_graph_enabled"] = "Enabled validated experimental VN dirty-region graph" in text
        captures["backend_sessions"] = [
            {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)}
            for line in BACKEND.findall(text)
        ]
    if not captures.get("backend_sessions"):
        raise RuntimeError(f"Candidate did not emit bounded renderer metrics in {host_log}")
    if partial and experiment == "cpu" and not captures.get("partial_graph_enabled"):
        raise RuntimeError("Requested CPU-planned geometry did not enable the canonical graph")
    if partial and experiment == "gpu" and not any(
        session.get("indirect", 0) > 0 for session in captures["backend_sessions"]
    ):
        raise RuntimeError("Requested GPU plan was not dispatched")
    return captures


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler", required=True)
    parser.add_argument("--fixture", default=ROOT / "work/fixtures/bin/VnEngineFixture.exe")
    parser.add_argument("--renderer", choices=("gdi", "d3d11", "d3d9"), default="gdi")
    parser.add_argument("--capture", choices=("wgc", "gdi"), default="wgc")
    parser.add_argument("--size", nargs=2, type=int, default=(800, 600))
    parser.add_argument("--experiment", choices=("cpu", "gpu"), default="cpu")
    parser.add_argument("--seconds", type=int, default=15)
    parser.add_argument("--rounds", type=int, choices=(1, 2, 3), default=2)
    args = parser.parse_args()
    if not 8 <= args.seconds <= 40:
        parser.error("Measure 8–40 seconds per case")
    try:
        scaler = artifact(args.scaler, "VnUpscaler.exe")
        fixture = artifact(args.fixture, "VnEngineFixture.exe")
        target = ROOT / "work" / f"live-vn-perf-{time.strftime('%Y%m%d-%H%M%S')}-{os.getpid()}"
        target.mkdir()
        print(target, flush=True)
        results = []
        for round_index in range(args.rounds):
            order = (False, True) if round_index % 2 == 0 else (True, False)
            for enabled in order:
                label = "partial" if enabled else "full"
                record = run_case(scaler, fixture, target / f"{round_index + 1}-{label}",
                                  enabled, args.renderer, *args.size, args.seconds, args.capture, args.experiment)
                results.append(record)
                (target / "comparison.json").write_text(json.dumps({
                    "schema": 1,
                    "candidate": str(scaler),
                    "sha256": hashlib.sha256(scaler.read_bytes()).hexdigest(),
                    "description": "Original local test fixture, whole-process CPU time, raw Windows GPU-engine counter deltas. No remote endpoint, discrete-frame latency or comparable GPU process counters guaranteed.",
                    "gpu_busy_units": "Raw Windows RunningTime and Timestamp_Sys100NS deltas per engine; overlapping engines not summed.",
                    "records": results,
                }, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
                print(label, record.get("backend_sessions"), flush=True)
    except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
