"""Measure registered renderer CPU and wakeups during a short, static reading scene."""
import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import time
import uuid

import psutil

from fixture_input import press_game_key
from isolated_player_probe import close_window, presentation, registered_location, start_foreground_fixture, start_player
from run_fixture import PROJECT_ROOT, foreground_window, ready_event, set_thread_dpi, wait_for, window_pid


def sample_process(process):
    cpu = process.cpu_times()
    switches = process.num_ctx_switches()
    return (cpu.user + cpu.system, switches.voluntary + switches.involuntary)

def thread_origins(worker, ids):
    # Only inspect threads in the worker this invocation activated. Modules and
    # optional OS descriptions help distinguish an app loop from driver work.
    def native(dll, name, result, *params):
        entry = getattr(C.WinDLL(dll), name)
        entry.argtypes, entry.restype = params, result
        return entry
    open_process = native("kernel32", "OpenProcess", W.HANDLE, W.DWORD, W.BOOL, W.DWORD)
    open_thread = native("kernel32", "OpenThread", W.HANDLE, W.DWORD, W.BOOL, W.DWORD)
    close = native("kernel32", "CloseHandle", W.BOOL, W.HANDLE)
    describe = native("kernel32", "GetThreadDescription", C.c_long, W.HANDLE, C.POINTER(W.LPWSTR))
    free = native("kernel32", "LocalFree", C.c_void_p, C.c_void_p)
    owner = native("kernel32", "GetProcessIdOfThread", W.DWORD, W.HANDLE)
    query = native("ntdll", "NtQueryInformationThread", C.c_long, W.HANDLE, C.c_int, C.c_void_p, W.ULONG, C.c_void_p)
    module_name = native("psapi", "GetMappedFileNameW", W.DWORD, W.HANDLE, C.c_void_p, W.LPWSTR, W.DWORD)
    info = {}
    process = open_process(0x410, False, worker.pid)
    try:
        for tid in ids:
            thread = open_thread(0x40, False, tid)
            if not thread:
                continue
            try:
                if owner(thread) != worker.pid:
                    continue
                label, start = W.LPWSTR(), C.c_void_p()
                if describe(thread, C.byref(label)) >= 0 and label:
                    description = label.value
                    free(C.cast(label, C.c_void_p))
                else:
                    description = ""
                image = C.create_unicode_buffer(1024)
                if (process and query(thread, 9, C.byref(start), C.sizeof(start), None) == 0 and start.value):
                    module_name(process, start, image, len(image))
                info[tid] = {"description": description, "start_module": Path(image.value).name}
            finally:
                close(thread)
    finally:
        if process:
            close(process)
    return info


def exercise(root, result, size):
    runtime = registered_location()
    fixture = PROJECT_ROOT / "work/fixtures/bin/VnEngineFixture.exe"
    sampler = PROJECT_ROOT / "artifacts/stream-probe/OutputCapture.exe"
    ui, home, worker, panel = start_player(runtime)
    game = None
    source = 0
    try:
        trace = root / "game.jsonl"
        width, height = size
        game = psutil.Popen([str(fixture), "--profile-caption", "VN Idle " + uuid.uuid4().hex[:8],
                             "--width", str(width), "--height", str(height), "--log", str(trace)], cwd=root)
        ready = wait_for(lambda: ready_event(trace, game.pid), "original reading scene", 8)
        source = ready["hwnd"]
        result["source_client"] = [ready["physical_right"]-ready["physical_left"],
                                   ready["physical_bottom"]-ready["physical_top"]]
        start_foreground_fixture(ui, home, panel, game, source)
        output = wait_for(lambda: presentation(worker, source, (1,)), "installed player drawing in a window", 9)
        def verify_reading():
            foreground = foreground_window()
            active_pid = window_pid(foreground) if foreground else 0
            displayed = presentation(worker, source, (1,))
            if foreground != source or displayed != output:
                group = {game.pid: "game", ui.pid: "main interface", worker.pid: "renderer"}.get(active_pid, "other window")
                result["interruption"] = {"foreground": group, "same_game_window": foreground == source,
                                          "same_picture": displayed == output}
                raise RuntimeError(f"The reading scene was interrupted by {group}")

        def sample_picture():
            data = subprocess.check_output([str(sampler), str(output), str(runtime / "VnUpscaler.exe"), str(fixture)],
                                           cwd=root, timeout=8, creationflags=subprocess.CREATE_NO_WINDOW)
            return json.loads(data)["frame_rgb_hash"]

        result["revision"] = runtime.name
        with (runtime / "VnUpscaler.exe").open("rb") as binary:
            result["worker_sha256"] = hashlib.file_digest(binary, "sha256").hexdigest()
        result["before"] = sample_picture()
        result["steady_reading"] = []
        for _ in range(4):
            verify_reading()
            processes = {"worker": worker, "winui": ui, "source": game}
            before = {name: sample_process(p) for name, p in processes.items()}
            threads = {t.id: t.user_time + t.system_time for t in worker.threads()}
            start = time.monotonic()
            time.sleep(1.25)
            wall = time.monotonic() - start
            row = {"seconds": wall}
            for name, proc in processes.items():
                cpu, switches = sample_process(proc)
                row[name] = {"cpu_ms_per_second": (cpu - before[name][0]) * 1000 / wall,
                             "context_switches_per_second": (switches - before[name][1]) / wall}
            active = [(t.id, (t.user_time + t.system_time - threads[t.id]) * 1000 / wall)
                      for t in worker.threads() if t.id in threads and t.user_time + t.system_time > threads[t.id]]
            active.sort(key=lambda item: item[1], reverse=True)
            origins = thread_origins(worker, (tid for tid, _ in active[:6]))
            row["worker_threads"] = [dict(tid=tid, cpu_ms_per_second=ms, **origins.get(tid, {}))
                                     for tid, ms in active[:6]]
            result["steady_reading"].append(row)
        result["after"] = sample_picture()
        verify_reading()
        if result["before"] != result["after"]:
            raise AssertionError("The workload changed during static reading")
        press_game_key(source, 0x70)
        result["changed_scene"] = sample_picture()
        if result["changed_scene"] == result["after"]:
            raise AssertionError("The renderer failed to resume displaying changed content")
    finally:
        try:
            if game and game.is_running():
                if source:
                    close_window(game, source)
                else:
                    game.terminate()
        finally:
            if ui.is_running():
                close_window(ui, home)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--full-hd", action="store_true", help="Exercise duplicate detection on a 1920-by-1080 reading scene")
    size = (1920, 1080) if parser.parse_args().full_hd else (640, 480)
    set_thread_dpi(-4)
    root = Path(tempfile.mkdtemp(prefix="registered-reading-idle-", dir=PROJECT_ROOT / "work/fixtures"))
    data = {"status": "failed"}
    print(root, flush=True)
    try:
        exercise(root, data, size)
        data["status"] = "pass"
    except Exception as error:
        data["error"] = f"{type(error).__name__}: {error}"
        print(data["error"], flush=True)
    (root / "result.json").write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    raise SystemExit(int(data["status"] != "pass"))
