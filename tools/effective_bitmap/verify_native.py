"""Check the opt-in native grid against independently authored pixels in WGC output."""

import argparse
import ctypes as ct
from ctypes import wintypes as W
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "StreamProbe"))
import run_fixture as windows


CHANGE = 0x8000 + 42
SOURCE_SIZE = (320, 240)
REQUESTED = (25, 141, 299, 225)
FITTED_PATCH = (39, 213, 447, 336)
READY_LOG = "Bitmap dialogue grid ready at exact 3:2 fit"


def digest(path):
    with path.open("rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def colors_at(x, y):
    is_ink = 22 <= x < 134 and 77 <= y < 105 and x % 8 != 0 and (3 * x + y + x // 8) % 9 < 3
    return (235, 225, 194) if is_ink else (25, 33, 43)


def authored_hash(region=FITTED_PATCH, origin=(0, 0)):
    left, top, right, bottom = region
    value = 14695981039346656037
    for y in range(top, bottom):
        for x in range(left, right):
            r, g, b = colors_at(x // 3 + origin[0] // 2, y // 3 + origin[1] // 2)
            value = ((value ^ (b | (g << 8) | (r << 16))) * 1099511628211) & ((1 << 64) - 1)
    return f"{value:016x}"


def phase_fraction(rect, frame):
    return tuple(format(value / frame[index % 2], ".10f") for index, value in enumerate(rect))


def ready(process, path):
    if not path.is_file():
        return None
    try:
        row = json.loads(path.read_text(encoding="utf-8"))
    except json.JSONDecodeError:
        return None
    if row.get("pid") == process.pid and windows.window_pid(row.get("hwnd")) == process.pid:
        return row
    raise RuntimeError("Fixture identity does not match the scoped process")


def cursor():
    point = W.POINT()
    if not windows.physical_cursor(ct.byref(point)):
        raise ct.WinError()
    return point.x, point.y


def set_case(fixture, hwnd, damaged):
    if fixture.poll() is not None or windows.window_pid(hwnd) != fixture.pid:
        raise RuntimeError("The original bitmap fixture is unavailable")
    if not windows.post_message(hwnd, CHANGE, int(damaged), 0):
        raise ct.WinError()


def read_shared(reader, manifest, geometry, sample_rect, desired_hash=None, previous_hash=None):
    command = [str(reader), "--read-manifest", str(manifest)]
    if geometry and sample_rect:
        command += list(phase_fraction(sample_rect, geometry))
    result = subprocess.run(command, capture_output=True, text=True, timeout=5, check=False)
    if result.returncode:
        return None
    row = json.loads(result.stdout)
    if (geometry and (row["width"], row["height"]) != geometry) or row["nonblack_samples"] < 180:
        return None
    if desired_hash is not None and row["frame_rgb_hash"] != desired_hash:
        return None
    if previous_hash is not None and row["frame_rgb_hash"] == previous_hash:
        return None
    return row


def observe(args, host, source, hwnd, label, *, grid=False, phase=None, detached=(480, 360),
            geometry=(480, 360), act=False, clean_expected=None, damaged_expected=None,
            crop=None, sample_rect=FITTED_PATCH):
    target = args.work / f"{label}.vns"
    logfile = host.parent / "logs/vn-upscaler.log"
    before = logfile.stat().st_size if logfile.is_file() else 0
    command = [str(host), "--window", str(hwnd), "--hidden", "--wgc", "--no-partial",
               "--render-only", f"{detached[0]}x{detached[1]}", "--share-texture", str(target)]
    selected, input_size = REQUESTED, SOURCE_SIZE
    if crop:
        left, top, right, bottom = crop
        input_size = (right - left, bottom - top)
        selected = tuple(value - crop[index % 2] for index, value in enumerate(REQUESTED))
        command += ["--crop", ",".join(phase_fraction(crop, SOURCE_SIZE))]
    command += ["--dialogue-rect", ",".join(phase_fraction(selected, input_size))]
    command += ["--bitmap-grid", "2"] if grid else ["--bitmap-dialogue"]
    if phase:
        command += ["--bitmap-grid-phase", phase]
    set_case(source, hwnd, False)
    time.sleep(.14)
    scaler = subprocess.Popen(command, cwd=args.work, creationflags=windows.CREATE_NO_WINDOW)
    samples = {}
    try:
        get = lambda expected=None, prior=None: read_shared(args.reader, target, geometry, sample_rect, expected, prior)
        samples["clean"] = windows.wait_for(lambda: get(clean_expected), f"{label} shared clean image", 18)
        if samples["clean"]["producer_pid"] != scaler.pid:
            raise RuntimeError("Detached output belongs to an unintended host")
        if act:
            set_case(source, hwnd, True)
            samples["mismatch"] = windows.wait_for(
                lambda: get(damaged_expected, samples["clean"]["frame_rgb_hash"]), f"{label} changed image", 8)
            set_case(source, hwnd, False)
            samples["restored"] = windows.wait_for(
                lambda: get(samples["clean"]["frame_rgb_hash"]), f"{label} restored image", 8)
            if len({sample["generation"] for sample in samples.values()}) != 1:
                raise AssertionError("The A/B/A test changed output generation")
    finally:
        current = windows.find_window(windows.CONTROL_CLASS, None)
        windows.close_ours(current, scaler)
        if logfile.is_file():
            logs = logfile.read_bytes()
            region = logs[before:] if len(logs) >= before else logs
            (args.work / f"{label}.log").write_bytes(region)
    if target.exists():
        raise RuntimeError("Detached output did not dispose of its manifest")
    return samples


def require_ready_log(work, label, expect_ready):
    log = (work / f"{label}.log").read_text(encoding="utf-8", errors="replace")
    if (READY_LOG in log) != expect_ready:
        raise AssertionError(f"Unexpected grid readiness for {label}")


def extended_geometry(args, host, fixture, hwnd):
    results = {}
    even_crop = (2, 4, 318, 236)
    even_rect = tuple(value - even_crop[index % 2] * 3 // 2 for index, value in enumerate(FITTED_PATCH))
    even_kwargs = {"crop": even_crop, "detached": (474, 348), "geometry": (474, 348), "sample_rect": even_rect}
    even_base = observe(args, host, fixture, hwnd, "even-fit", **even_kwargs)["clean"]
    even_grid = observe(args, host, fixture, hwnd, "even-grid", grid=True, **even_kwargs)["clean"]
    if (even_grid["region_rgb_hash"] != authored_hash(even_rect, even_crop[:2]) or
            even_grid["outside_rgb_hash"] != even_base["outside_rgb_hash"]):
        raise AssertionError("Even WGC crop lost authored pixels or changed the fitted exterior")
    require_ready_log(args.work, "even-grid", True)
    results["even_crop"] = {"stock": even_base, "grid": even_grid}

    odd_crop = (1, 1, 319, 239)
    odd_kwargs = {"crop": odd_crop, "detached": (477, 357), "geometry": (477, 357), "sample_rect": None}
    odd_base = observe(args, host, fixture, hwnd, "odd-fit", **odd_kwargs)["clean"]
    odd_grid = observe(args, host, fixture, hwnd, "odd-grid", grid=True,
                       clean_expected=odd_base["frame_rgb_hash"], **odd_kwargs)["clean"]
    require_ready_log(args.work, "odd-grid", False)
    results["odd_crop"] = {"stock": odd_base, "grid": odd_grid}

    near_kwargs = {"detached": (479, 359), "geometry": None, "sample_rect": None}
    near_base = observe(args, host, fixture, hwnd, "near-fit", **near_kwargs)["clean"]
    if (near_base["width"], near_base["height"]) == (480, 360):
        raise AssertionError("The slightly smaller display request did not exercise a non-exact Fit")
    near_grid = observe(args, host, fixture, hwnd, "near-grid", grid=True,
                        clean_expected=near_base["frame_rgb_hash"], **near_kwargs)["clean"]
    require_ready_log(args.work, "near-grid", False)
    results["near_fit"] = {"stock": near_base, "grid": near_grid}
    return results


def validate_cli(host):
    cases = (("--bitmap-grid", "3"), ("--bitmap-grid",), ("--bitmap-grid-phase", "1,0"),
             ("--bitmap-grid-phase", "2,0", "--bitmap-grid", "2"),
             ("--bitmap-grid", "2", "--bitmap-grid", "2"), ("--cunny", "--bitmap-grid", "2"))
    for case in cases:
        ret = subprocess.run([str(host), *case], creationflags=windows.CREATE_NO_WINDOW,
                             timeout=4, check=False).returncode
        if ret != 2:
            raise AssertionError(f"Incorrect parse result {ret} for {case}")
    return cases


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("scaler", "reader", "fixture", "work"):
        parser.add_argument(f"--{key}", type=Path, required=True)
    parser.add_argument("--extended", action="store_true")
    args = parser.parse_args()
    args.scaler = windows.artifact(args.scaler, "VnUpscaler.exe")
    args.reader = windows.artifact(args.reader, "SharedTextureCheck.exe")
    args.fixture = windows.artifact(args.fixture, "BitmapWindowFixture.exe")
    args.work = args.work.resolve()
    if args.work.drive.casefold() != "e:" or windows.find_window(windows.CONTROL_CLASS, None):
        raise RuntimeError("An E-only fresh test directory and idle native scaler are required")
    args.work.mkdir(parents=True)
    host = args.work / "host" / args.scaler.name
    shutil.copytree(args.scaler.parent, host.parent, ignore=shutil.ignore_patterns("logs", "config", "cache", "*.pdb"))
    if digest(host) != digest(args.scaler):
        raise RuntimeError("Staged host executable changed")
    rejected = validate_cli(host)
    original_state = windows.foreground_window(), cursor()
    status = args.work / "fixture-ready.json"
    fixture = subprocess.Popen([str(args.fixture), str(status)], cwd=args.work, creationflags=windows.CREATE_NO_WINDOW)
    hwnd = None
    try:
        hwnd = windows.wait_for(lambda: ready(fixture, status), "original nonactivating fixture", 6)["hwnd"]
        baseline = observe(args, host, fixture, hwnd, "normal-fit", act=True)
        exact = observe(args, host, fixture, hwnd, "effective-grid", grid=True, phase="0,0", act=True,
                        damaged_expected=baseline["mismatch"]["frame_rgb_hash"])
        wrong = observe(args, host, fixture, hwnd, "unmatched-phase", grid=True, phase="1,0",
                        clean_expected=baseline["clean"]["frame_rgb_hash"])
        expected_inside = authored_hash()
        if (exact["clean"]["region_rgb_hash"] != expected_inside or
                exact["clean"]["outside_rgb_hash"] != baseline["clean"]["outside_rgb_hash"] or
                baseline["clean"]["region_rgb_hash"] == expected_inside):
            raise AssertionError("Expected independent authored triple pixels in the ROI and unchanged normal Fit outside")
        require_ready_log(args.work, "effective-grid", True)
        require_ready_log(args.work, "unmatched-phase", False)
        extended = extended_geometry(args, host, fixture, hwnd) if args.extended else None
    finally:
        windows.close_ours(hwnd, fixture)
    last_state = windows.foreground_window(), cursor()
    state_preserved = original_state == last_state
    out = args.work / "native-grid.json"
    out.write_text(json.dumps({"schema": 1, "candidate_sha256": digest(host), "fixture_sha256": digest(args.fixture),
                               "invalid_cli_cases": rejected, "authored_region_rgb_hash": expected_inside,
                               "foreground_and_pointer_preserved": state_preserved,
                               "foreground_preserved": original_state[0] == last_state[0],
                               "pointer_preserved": original_state[1] == last_state[1],
                               "normal_fit": baseline, "grid": exact, "wrong_phase": wrong,
                               "extended_geometry": extended}, indent=2) + "\n", encoding="utf-8")
    print(out)


if __name__ == "__main__":
    main()
