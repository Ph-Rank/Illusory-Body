"""Compare focused dialogue and untouched artwork from an original detached WGC scene."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

from attach_probe import launch_fixture
from run_fixture import (
    CONTROL_CLASS, CREATE_NO_WINDOW, PROJECT_ROOT, WM_KEYDOWN, artifact, close_ours, find_window,
    foreground_window, is_visible, manifest_metadata, post_message, wait_for, window_pid,
)


BOUNDS = (0.125, 0.75, 0.875, 0.9375)
SAFE_INNER = (0.13, 0.76, 0.87, 0.9275)
SAFE_OUTSIDE = (0.11, 0.73, 0.89, 0.9575)
PRESETS = {"ravu": "--ravu-lite", "cunny": "--cunny", "hybrid": "--ravu-cunny-dialogue"}
WM_COMMAND = 0x0111
COMPARE_BUTTON = 109


def graphics_frame(reader, manifest, process):
    captured = subprocess.run([str(reader), "--read-manifest", str(manifest),
                               *map(str, (*SAFE_INNER, *SAFE_OUTSIDE))], check=True, capture_output=True, timeout=12)
    frame = json.loads(captured.stdout)
    if frame["producer_pid"] != process.pid or frame["color_samples"] < 20:
        raise RuntimeError("Did not read the exact process's shared test picture")
    return frame


def newest(reader, manifest, process, accept, expected_generation):
    until = time.monotonic() + 9
    while time.monotonic() < until:
        frame = graphics_frame(reader, manifest, process)
        if frame["generation"] != expected_generation:
            raise RuntimeError("Original source and output size should retain one shared generation")
        if accept(frame["frame_rgb_hash"]):
            return frame
    raise RuntimeError("Shared fixture frame did not reach the expected state")


def sample(scaler, reader, source, canvas, root, label, preset, cycle):
    manifest = root / f"{label}.vns"
    process = control = None
    try:
        flags = ("--window", str(source), "--hidden", "--wgc", preset, "--dialogue-rect",
                 ",".join(map(str, BOUNDS)), "--render-only", canvas, "--share-texture", str(manifest), "--measure")
        process = subprocess.Popen([str(scaler), *flags], cwd=scaler.parent, creationflags=CREATE_NO_WINDOW)

        def owned_control():
            window = find_window(CONTROL_CLASS, None)
            return window if window and window_pid(window) == process.pid else None

        control = wait_for(owned_control, "exact hidden control")
        if is_visible(control):
            raise RuntimeError("Detached hybrid displayed its control")
        wait_for(lambda: manifest_metadata(manifest), "shared hybrid image", 18)
        result = {"frame": graphics_frame(reader, manifest, process)}
        initial = result["frame"]["frame_rgb_hash"]
        generation = result["frame"]["generation"]
        if cycle:
            for event, target, message, key, accept in (
                ("bilinear", control, WM_COMMAND, COMPARE_BUTTON, lambda value: value != initial),
                ("hybrid_restored", control, WM_COMMAND, COMPARE_BUTTON, lambda value: value == initial),
                ("live_scene", source, WM_KEYDOWN, 0x70, lambda value: value != initial),
                ("live_scene_restored", source, WM_KEYDOWN, 0x70, lambda value: value == initial),
            ):
                if not post_message(target, message, key, 0):
                    raise RuntimeError(f"Could not send scoped fixture action {event}")
                result[event] = newest(reader, manifest, process, accept, generation)
    finally:
        close_ours(control, process)
    trace = scaler.parent / "logs/vn-upscaler.log"
    lines = trace.read_text(encoding="utf-8").splitlines()
    result["hybrid_diagnostics"] = [line for line in lines if "Hybrid dialogue" in line]
    if manifest.exists():
        raise RuntimeError("Owned detached run did not delete its manifest")
    trace.rename(root / f"{label}-renderer.log")
    return result


def candidate_copy(source, path):
    path.mkdir()
    shutil.copytree(source.parent / "effects", path / "effects")
    return Path(shutil.copyfile(source, path / source.name))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler", required=True)
    parser.add_argument("--fixture", required=True)
    parser.add_argument("--reader", required=True)
    args = parser.parse_args()
    candidate = artifact(args.scaler, "VnUpscaler.exe")
    fixture = artifact(args.fixture, "VnEngineFixture.exe")
    reader = artifact(args.reader, "SharedTextureCheck.exe")
    root = Path(tempfile.mkdtemp(prefix="native-hybrid-", dir=PROJECT_ROOT / "work"))
    print(root, flush=True)
    report = {"status": "failed", "candidate": str(candidate), "sha256": hashlib.sha256(candidate.read_bytes()).hexdigest(),
              "results": {}}
    process = source = None
    try:
        if find_window(CONTROL_CLASS, None) or not (foreground := foreground_window()):
            raise RuntimeError("Need the native single-instance slot and a stable separate foreground process")
        runtime = candidate_copy(candidate, root / "candidate")
        modified = candidate_copy(candidate, root / "modified-shader")
        changed = modified.parent / "effects/CuNNy2/CuNNy-4x16-NVL.hlsl"
        with changed.open("ab") as file:
            file.write(b"\n// Local verification negative control.\n")

        process, event = launch_fixture(fixture, root, root / "original.jsonl", 260, activate=False)
        source = event["hwnd"]
        time.sleep(2.3)  # The fixture runs a typewriter effect before the scene becomes static.
        for canvas in ("1600x1200", "1233x925"):
            rows = report["results"][canvas] = {}
            for name, preset in PRESETS.items():
                rows[name] = sample(runtime, reader, source, canvas, root, f"{canvas}-{name}", preset, name == "hybrid")
            if canvas == "1600x1200":
                rows["unverified_fallback"] = sample(modified, reader, source, canvas, root, f"{canvas}-unverified",
                                                     PRESETS["hybrid"], False)
            base, stock, hybrid = (rows[name]["frame"] for name in PRESETS)
            if len({(item["width"], item["height"]) for item in (base, stock, hybrid)}) != 1:
                raise RuntimeError("Changing only the upscaling method altered published geometry")
            if hybrid["region_rgb_hash"] != stock["region_rgb_hash"] or hybrid["region_rgb_hash"] == base["region_rgb_hash"]:
                raise RuntimeError("The protected fitted dialogue did not match stock CuNNy with a positive RAVU control")
            if hybrid["secondary_outside_rgb_hash"] != base["secondary_outside_rgb_hash"]:
                raise RuntimeError("Hybrid modified artwork beyond the feather and fitting footprint")
            if not any("Hybrid dialogue active" in line for line in rows["hybrid"]["hybrid_diagnostics"]):
                raise RuntimeError("The native hybrid stage did not acknowledge activation")
            if canvas == "1600x1200":
                fallback = rows["unverified_fallback"]
                if (fallback["frame"]["frame_rgb_hash"] != base["frame_rgb_hash"]
                        or not any("requires a verified stock" in line for line in fallback["hybrid_diagnostics"])):
                    raise RuntimeError("An unexpected source digest did not keep the exact ordinary RAVU frame")
        if foreground_window() != foreground:
            raise RuntimeError("The detached check lost its separate foreground control")
        report["status"] = "pass"
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        report["error"] = str(error)
        if isinstance(error, subprocess.CalledProcessError) and error.stderr:
            report["stderr"] = error.stderr.decode("utf-8", errors="replace")
    finally:
        close_ours(source, process)
        (root / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(json.dumps({"status": report["status"], "error": report.get("error")}))
    return int(report["status"] != "pass")


if __name__ == "__main__":
    raise SystemExit(main())
