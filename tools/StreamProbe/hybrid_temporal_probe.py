"""Compare hot and cold hybrid dialogue on an independently changing owned WGC scene."""

import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
from itertools import chain
import json
from pathlib import Path
import re
import subprocess
import tempfile
import time

from attach_probe import launch_fixture
from detached_probe import cursor_position, get_ex_style, resized_generation
from hybrid_probe import BOUNDS, COMPARE_BUTTON, WM_COMMAND, candidate_copy, graphics_frame, newest
from run_fixture import (
    CONTROL_CLASS, CREATE_NO_WINDOW, PROJECT_ROOT, artifact, close_ours, find_window,
    foreground_window, get_window_rect, is_visible, manifest_metadata, post_message, set_thread_dpi,
    wait_for, window_pid,
)


BACKGROUND = 0x8032
DIALOGUE = 0x8033
CANVAS = "1600x1080"


def send(target, message, value):
    if not post_message(target, message, value, 0):
        raise C.WinError(C.get_last_error())


def collect(renderer, source, reader, root, label, patterns, extents, gpu, observe):
    app = candidate_copy(renderer, root / label)
    manifest = root / f"{label}.vns"
    common = ("--window", str(source), "--hidden", "--wgc", "--ravu-cunny-dialogue", "--dialogue-rect",
              ",".join(map(str, BOUNDS)), "--render-only", CANVAS, "--share-texture", str(manifest), "--measure")
    flags = ("--gpu-luid", gpu) if gpu else ()
    if label == "adaptive":
        flags += ("--partial-gpu",)
    process = subprocess.Popen([str(app), *common, *flags], cwd=app.parent, creationflags=CREATE_NO_WINDOW)
    frames = {}
    control = None
    try:
        control = wait_for(lambda: find_window(CONTROL_CLASS, None), "exact hidden native control")
        if window_pid(control) != process.pid or is_visible(control):
            raise RuntimeError("The selected native control is not owned and hidden")
        wait_for(lambda: manifest_metadata(manifest), "shared texture", 21)
        previous = frames["initial"] = graphics_frame(reader, manifest, process)
        observe(label + " initial")
        for name, message, value in patterns:
            target = control if message == WM_COMMAND else source
            send(target, message, value)
            try:
                current = newest(reader, manifest, process, lambda h: h != previous["frame_rgb_hash"],
                                 previous["generation"])
            except (RuntimeError, subprocess.SubprocessError) as error:
                raise RuntimeError(f"Could not observe {label} frame {name}: {error}") from error
            if message in (BACKGROUND, DIALOGUE):
                key = "region_rgb_hash" if message == BACKGROUND else "secondary_outside_rgb_hash"
                if current[key] != previous[key]:
                    raise RuntimeError(f"Unexpected change outside the fixture marker at {name}")
            frames[name] = previous = current
            observe(label + " " + name)
        if frames["effect-restored"]["frame_rgb_hash"] != frames["dialogue-restored"]["frame_rgb_hash"]:
            raise RuntimeError("Bilinear A/B did not restore the exact enhanced frame")
        if frames["dialogue-restored"]["frame_rgb_hash"] != frames["background-restore"]["frame_rgb_hash"]:
            raise RuntimeError("Dialogue marker round trip altered the unmarked picture")
        full, reduced = extents
        frames["resized"] = resized_generation(reader, manifest, process, source, previous, reduced, (1600, 1067))
        observe(label + " resized")
        frames["resize-restored"] = resized_generation(reader, manifest, process, source,
                                                       frames["resized"], full, (1440, 1080))
        observe(label + " resize restored")
        if frames["resize-restored"]["frame_rgb_hash"] != previous["frame_rgb_hash"]:
            raise RuntimeError("Restoring the original dimensions did not restore the exact enhanced pixels")
    finally:
        close_ours(control if window_pid(control) == process.pid else None, process)
    if process.poll() != 0 or manifest.exists():
        raise RuntimeError("The detached hybrid did not reclaim its output")
    trace = app.parent / "logs" / "vn-upscaler.log"
    evidence = trace.read_text(encoding="utf-8").splitlines()
    enabled = [line for line in evidence if "Enabled GPU-owned regions for hybrid dialogue" in line]
    if bool(enabled) != (label == "adaptive"):
        raise RuntimeError("The adaptive hybrid regional planner did not match the selected option")
    metrics = [
        {name: int(value) for name, value in re.findall(r"([a-z_]+)=(\d+)", line)}
        for line in evidence if "VN backend metrics:" in line
    ]
    full_frames = sum(row["full"] for row in metrics)
    if not full_frames or any(row["failures"] for row in metrics):
        raise RuntimeError("Native renderer timing includes a failure or no effect frames")
    return {
        "frames": frames, "metrics": metrics, "regional_planner_messages": enabled,
        "mean_full_render_fence_ms": sum(row["full_render_wait_us"] for row in metrics) / full_frames / 1000,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler", required=True)
    parser.add_argument("--fixture", required=True)
    parser.add_argument("--reader", required=True)
    parser.add_argument("--gpu-luid")
    parser.add_argument("--background-frames", type=int, choices=range(3, 33), default=10)
    args = parser.parse_args()
    scaler = artifact(args.scaler, "VnUpscaler.exe")
    fixture = artifact(args.fixture, "VnEngineFixture.exe")
    reader = artifact(args.reader, "SharedTextureCheck.exe")
    root = Path(tempfile.mkdtemp(prefix="native-hybrid-temporal-", dir=PROJECT_ROOT / "work"))
    print(root, flush=True)
    report = {"status": "fail", "adapter": args.gpu_luid, "candidate": str(scaler),
              "scaler_sha256": hashlib.sha256(scaler.read_bytes()).hexdigest(),
              "fixture_sha256": hashlib.sha256(fixture.read_bytes()).hexdigest(),
              "background_marker_updates": args.background_frames, "results": {}, "scope_observations": []}
    source = process = None
    try:
        if find_window(CONTROL_CLASS, None) or not (foreground := foreground_window()):
            raise RuntimeError("The native test slot and a separate foreground window are required")
        if not set_thread_dpi(W.HANDLE(-4)):
            raise C.WinError(C.get_last_error())
        before_pointer = cursor_position()
        process, ready = launch_fixture(fixture, root, root / "source.jsonl", 260, activate=False, timing_marker=True)
        source = ready["hwnd"]
        before_style = get_ex_style(source, -20)

        def observe(label):
            report["scope_observations"].append({
                "stage": label, "same_foreground": foreground_window() == foreground,
                "same_physical_pointer": cursor_position() == before_pointer,
                "same_source_style": get_ex_style(source, -20) == before_style,
            })

        observe("source opened")
        outer = W.RECT()
        if not get_window_rect(source, C.byref(outer)):
            raise C.WinError(C.get_last_error())
        full = (outer.right - outer.left, outer.bottom - outer.top)
        reduced = (full[0] + 720 - ready["width"], full[1] + 480 - ready["height"])
        patterns = tuple(chain(
            ((f"background-{n}", BACKGROUND, 1 + 15 * n) for n in range(1, args.background_frames + 1)),
            (
                ("background-restore", BACKGROUND, 1), ("single-pixel", DIALOGUE, 1),
                ("dialogue-patch", DIALOGUE, 2), ("dialogue-restored", DIALOGUE, 0),
                ("bilinear", WM_COMMAND, COMPARE_BUTTON), ("effect-restored", WM_COMMAND, COMPARE_BUTTON),
            ),
        ))
        # Draw the source's startup typewriter before capturing the cold comparison.
        send(source, BACKGROUND, 1)
        time.sleep(2.3)
        for label in ("ordinary", "adaptive"):
            report["results"][label] = collect(scaler, source, reader, root, label, patterns, (full, reduced), args.gpu_luid, observe)
        regular, adaptive = (report["results"][label]["frames"] for label in ("ordinary", "adaptive"))
        for name, frame in regular.items():
            keys = ("width", "height", "frame_rgb_hash")
            if any(frame[key] != adaptive[name][key] for key in keys):
                raise RuntimeError(f"Adaptive RGB or video dimensions diverged at {name}")
        report["exact_rgb_and_dimensions_match"] = True
        observe("source after both scaling modes")
        if any(not all(row[name] for name in ("same_foreground", "same_physical_pointer", "same_source_style"))
               for row in report["scope_observations"]):
            raise RuntimeError("The test changed foreground, physical pointer or source style")
        report["status"] = "pass"
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        report["error"] = str(error)
        cause = error.__cause__ or error
        if isinstance(cause, subprocess.CalledProcessError) and cause.stderr:
            report["stderr"] = cause.stderr.decode("utf-8", errors="replace")
    finally:
        close_ours(source, process)
        (root / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(report["status"], report.get("error", ""))
    return int(report["status"] != "pass")


if __name__ == "__main__":
    raise SystemExit(main())
