"""Plan or run selected owned visual-novel fixtures against one native candidate."""
import argparse
import ctypes as c
import ctypes.wintypes as w
from dataclasses import dataclass
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import time


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
WORK = ROOT / "work"
RESULTS = WORK / "fixtures"
BLACK_FRAME_1440_1080 = "d8b9f1a223dd3f25"
SCALER = "VnUpscaler.exe"
READER = "SharedTextureCheck.exe"
ROUTER = "InputTests.exe"
AXMOL = "VnAxmolFixture.exe"
SUIKA_PROBE = "test-suika3-detached.py"
AXMOL_PROBE = "test-axmol-detached.py"
EASYRPG_PROBE = "test-easyrpg-detached.py"
MV_PROBE = "test-rpgmaker-mv-detached.py"
OWNED_PROBES = {SUIKA_PROBE, AXMOL_PROBE, EASYRPG_PROBE, MV_PROBE}


@dataclass(frozen=True)
class Case:
    name: str
    harness: str
    arguments: tuple[str, ...]
    expected_files: tuple[Path, ...]
    input_route: str
    pillow: bool = True
    black_backend: str = ""


def cases(args):
    suika = WORK / "suika3-sdk" / "runtime-26.07.13"
    suika_files = (suika / "suika3-win64.exe", suika / "template-config.ini")
    mv = WORK / "mv-sdk" / "mv-corescript-182e31449707ba7e406db0485c44c2a9d11e2dcd.zip"
    nw_root = WORK / "nwjs-sdk"
    nw = nw_root / "nwjs-v0.121.0-win-x64" / "nw.exe"
    mv_files = (mv, nw) if nw.is_file() else (mv, nw_root / "SHASUMS256.txt", nw_root / "nwjs-v0.121.0-win-x64.zip")
    data = [Case("suika3-wgc", SUIKA_PROBE, (), suika_files, "Original NovelML choices from direct mouse packets")]
    for mode, backend in (("gdi", "GDI"), ("dwm", "DwmSharedSurface")):
        data.append(Case(f"suika3-{mode}", SUIKA_PROBE, ("--capture", mode, "--preselect", "9"), suika_files,
                         "Original choice 9 settled before testing the forced backend", black_backend=backend))
    for mode, runtime in (("native-gl", args.axmol_native_runtime), ("angle", args.axmol_angle_runtime)):
        extra = ("--routing-probe", str(args.routing_probe)) if args.routing_probe else ("--verify-button-coordinates",)
        routing = ("Button-only production mapping in an offscreen preview"
                   if args.routing_probe else "Direct mouse packets and an engine cached-position control")
        data.append(Case(f"axmol-{mode}", AXMOL_PROBE,
                         ("--runtime", str(runtime), "--backend", mode, *extra),
                         (runtime, runtime.parent / "axslc"), routing, pillow=False))
    for arch, filename in (("x86", "easyrpg-player-0.8.1.1-windows.zip"),
                           ("x64", "easyrpg-player-0.8.1.1-windows-x64.zip")):
        data.append(Case(f"easyrpg-{arch}", EASYRPG_PROBE, ("--architecture", arch),
                         (WORK / "easyrpg-sdk" / filename,), "Direct Down/Return and original engine replay"))
    for renderer in ("webgl", "canvas"):
        data.append(Case(f"mv-{renderer}", MV_PROBE, ("--renderer", renderer), mv_files,
                         "Direct Chromium mouse packets and original MV choice interpreter"))
    route = ("--routing-probe", str(args.routing_probe)) if args.routing_probe else ()
    data.append(Case("mv-framed-resize", MV_PROBE, ("--native-frame-and-resize", *route), mv_files,
                     "Production mouse mapper and original choices through a resized Chromium child"))
    return {case.name: case for case in data}


def work_path(value, expected_name, parent):
    path = Path(value).resolve()
    if path.name != expected_name or path.drive.upper() != "E:" or parent not in path.parents:
        raise argparse.ArgumentTypeError(f"expected {expected_name} under {parent}")
    return path


def runtime_default(renderer):
    return WORK / "axmol-sdk" / f"portable-{renderer}" / "bin" / "VnAxmolFixture" / "Release" / AXMOL


def missing_inputs(args, case):
    missing = [str(path) for path in case.expected_files
               if not (path.is_dir() if path.name == "axslc" else path.is_file())]
    if case.pillow and importlib.util.find_spec("PIL") is None:
        missing.append("Python Pillow")
    for option, path in (("--scaler-exe", args.scaler_exe), ("--reader-exe", args.reader_exe)):
        if not path or not path.is_file():
            missing.append(str(path) if path else option)
    if args.scaler_exe and args.scaler_exe.is_file() and not (args.scaler_exe.parent / "effects" / "Lanczos.hlsl").is_file():
        missing.append(str(args.scaler_exe.parent / "effects" / "Lanczos.hlsl"))
    needs_router = case.name == "mv-framed-resize" or (args.routing_probe and case.name.startswith("axmol-"))
    if needs_router and (not args.routing_probe or not args.routing_probe.is_file()):
        missing.append(str(args.routing_probe) if args.routing_probe else "--routing-probe")
    return missing


class BasicJobLimits(c.Structure):
    _fields_ = [("time_limits", c.c_longlong * 2), ("flags", w.DWORD),
                ("working_set", c.c_size_t * 2), ("active_limit", w.DWORD), ("affinity", c.c_size_t),
                ("priority", w.DWORD), ("scheduling_class", w.DWORD)]


class ExtendedJobLimits(c.Structure):
    _fields_ = [("basic", BasicJobLimits), ("io_counters", c.c_ulonglong * 6), ("memory", c.c_size_t * 4)]


def kernel_function(name, result, *arguments):
    function = getattr(c.WinDLL("kernel32", use_last_error=True), name)
    function.restype = result
    function.argtypes = list(arguments)
    return function


def new_job():
    create = kernel_function("CreateJobObjectW", w.HANDLE, w.LPVOID, w.LPCWSTR)
    configure = kernel_function("SetInformationJobObject", w.BOOL, w.HANDLE, c.c_int, w.LPVOID, w.DWORD)
    close = kernel_function("CloseHandle", w.BOOL, w.HANDLE)
    job = create(None, None)
    if not job:
        raise c.WinError(c.get_last_error())
    limits = ExtendedJobLimits()
    limits.basic.flags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
    if not configure(job, 9, c.byref(limits), c.sizeof(limits)):  # JobObjectExtendedLimitInformation
        error = c.get_last_error()
        close(job)
        raise c.WinError(error)
    return job, close


def run_worker(job, script, arguments):
    if script not in OWNED_PROBES:
        raise ValueError("worker expected an owned fixture harness")
    assign = kernel_function("AssignProcessToJobObject", w.BOOL, w.HANDLE, w.HANDLE)
    current = kernel_function("GetCurrentProcess", w.HANDLE)
    close = kernel_function("CloseHandle", w.BOOL, w.HANDLE)
    if not assign(job, current()):
        raise c.WinError(c.get_last_error())
    close(job)
    sys.argv = [str(HERE / script), *arguments]
    runpy.run_path(sys.argv[0], run_name="__main__")


def launch_case(case, args, work):
    job, close = new_job()
    startup = subprocess.STARTUPINFO(lpAttributeList={"handle_list": [job]})
    command = [sys.executable, "-B", str(Path(__file__).resolve()), "--worker", str(job), case.harness,
               "--scaler-exe", str(args.scaler_exe), "--reader-exe", str(args.reader_exe), *case.arguments]
    try:
        os.set_handle_inheritable(job, True)
        child = subprocess.Popen(command, cwd=ROOT, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                 stderr=subprocess.PIPE, startupinfo=startup, close_fds=True,
                                 creationflags=subprocess.CREATE_NO_WINDOW,
                                 env=dict(os.environ, TMP=str(work), TEMP=str(work), PYTHONIOENCODING="utf-8"))
        os.set_handle_inheritable(job, False)
        try:
            stdout, stderr = child.communicate(timeout=65)
        except subprocess.TimeoutExpired:
            close(job)
            job = None
            stdout, stderr = child.communicate(timeout=6)
            return None, stdout, stderr
        return child.returncode, stdout, stderr
    finally:
        if job:
            close(job)


def file_sha256(path):
    with path.open("rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def classify(case, exit_code, payload, expected_sha):
    recorded_sha = payload.get("scaler_sha256", payload.get("candidate_sha256"))
    if recorded_sha != expected_sha:
        return "failed", payload.get("failure") or "The fixture did not record the exact candidate hash."
    if exit_code == 0 and payload.get("status") == "pass":
        return "passed", ""
    image = payload.get("first_texture", {})
    selected = payload.get("engine_choice_before_scaler", {})
    if (exit_code == 1 and case.black_backend and case.black_backend in payload.get("selected_backends", ())
            and selected.get("target") == 9 and (image.get("width"), image.get("height")) == (1440, 1080)
            and image.get("nonblack_samples") == 0
            and image.get("frame_rgb_hash") == BLACK_FRAME_1440_1080):
        return "observed-backend-limit", "The forced backend produced an exactly black frame after original choice 9."
    return "failed", payload.get("failure") or f"Fixture exit {exit_code} did not confirm its acceptance checks."


def test_case(case, args, work, candidate_sha):
    started = time.perf_counter()
    record = {"case": case.name, "input_route": case.input_route}
    logs = work / case.name
    logs.mkdir()
    try:
        exit_code, stdout, stderr = launch_case(case, args, logs)
        (logs / "stdout.json").write_bytes(stdout)
        (logs / "stderr.txt").write_bytes(stderr)
        record["exit_code"] = exit_code
        if exit_code is None:
            return {**record, "status": "failed", "detail": "Fixture exceeded its deadline and its process group was closed.",
                    "logs": str(logs)}
        payload = json.loads(stdout.decode("utf-8-sig"))
        if not isinstance(payload, dict) or not isinstance(payload.get("work"), str):
            raise ValueError("fixture did not emit its original result directory")
        evidence_path = (Path(payload["work"]) / "result.json").resolve(strict=True)
        if RESULTS not in evidence_path.parents or json.loads(evidence_path.read_text(encoding="utf-8")) != payload:
            raise ValueError("fixture result is outside this evidence tree or differs from its output")
        status, detail = classify(case, exit_code, payload, candidate_sha)
        if status == "passed" and "source_cleanup" in payload:
            record["source_cleanup"] = payload["source_cleanup"]
        return {**record, "status": status, "detail": detail, "evidence": str(evidence_path),
                "seconds": round(time.perf_counter() - started, 3)}
    except (KeyError, OSError, ValueError, subprocess.SubprocessError) as error:
        return {**record, "status": "failed", "detail": str(error), "logs": str(logs)}


def main():
    if ROOT.drive.upper() != "E:" or sys.platform != "win32":
        raise SystemExit("The detached fixture matrix uses its own repository workspace on E.")
    if len(sys.argv) >= 4 and sys.argv[1] == "--worker":
        return run_worker(int(sys.argv[2]), sys.argv[3], sys.argv[4:])
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--run", action="store_true", help="Launch only the explicitly selected original fixtures.")
    parser.add_argument("--case", action="append", default=[])
    parser.add_argument("--scaler-exe", type=lambda value: work_path(value, SCALER, ROOT / "artifacts"))
    parser.add_argument("--reader-exe", type=lambda value: work_path(value, READER, ROOT / "artifacts"))
    parser.add_argument("--routing-probe", type=lambda value: work_path(value, ROUTER, ROOT / "artifacts"))
    parser.add_argument("--axmol-native-runtime", default=runtime_default("native-gl"),
                        type=lambda value: work_path(value, AXMOL, WORK / "axmol-sdk"))
    parser.add_argument("--axmol-angle-runtime", default=runtime_default("angle"),
                        type=lambda value: work_path(value, AXMOL, WORK / "axmol-sdk"))
    args = parser.parse_args()
    available = cases(args)
    if unknown := set(args.case) - available.keys():
        parser.error(f"unknown case: {', '.join(sorted(unknown))}; available: {', '.join(available)}")
    if args.run and (not args.case or not (args.scaler_exe and args.reader_exe)):
        parser.error("--run requires at least one --case and exact --scaler-exe and --reader-exe paths")

    selected = [available[name] for name in dict.fromkeys(args.case)] if args.case else list(available.values())
    plan = [{"case": case.name, "input_route": case.input_route, "missing": missing_inputs(args, case)}
            for case in selected]
    if not args.run:
        print(json.dumps({"mode": "plan", "cases": plan}, indent=2))
        return 0
    RESULTS.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="detached-matrix-", dir=RESULTS))
    scaler_sha = file_sha256(args.scaler_exe) if args.scaler_exe.is_file() else None
    reader_sha = file_sha256(args.reader_exe) if args.reader_exe.is_file() else None
    outcome = {"mode": "run", "scope": "Owned detached source windows and local D3D11 shared texture readback",
               "candidate": str(args.scaler_exe), "candidate_sha256": scaler_sha,
               "reader": str(args.reader_exe), "reader_sha256": reader_sha, "work": str(work), "cases": []}
    for case, planned in zip(selected, plan):
        if planned["missing"]:
            result = {**planned, "status": "blocked-prerequisite"}
        else:
            result = test_case(case, args, work, scaler_sha)
        outcome["cases"].append(result)
    summary = json.dumps(outcome, indent=2)
    (work / "result.json").write_text(summary + "\n", encoding="utf-8")
    print(summary)
    return int(any(case["status"] in {"failed", "blocked-prerequisite"} for case in outcome["cases"]))


if __name__ == "__main__":
    raise SystemExit(main())
