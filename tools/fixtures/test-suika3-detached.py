"""Verify changing shared textures from the original background Suika3 scene."""
import argparse
import ctypes as c
import hashlib
import json
import re
import runpy
import shutil
import subprocess
import tempfile
import time
from pathlib import Path


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
CREATION_FLAGS = subprocess.CREATE_NO_WINDOW
CAPTURE_SIZE = (1440, 1080)
TARGETS = ((1, 160, 120), (5, 400, 300), (9, 640, 480))
COLOR_PATCH = ("0.03", "0.135", "0.10", "0.20")
CAPTURE_NAME = re.compile(r"\|_InitFrameSource\|当前捕获模式: ([^\r\n]+)")


def until(check, description, seconds=5):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if value := check():
            return value
        time.sleep(0.10)
    raise RuntimeError(f"timed out waiting for {description}")


def finish_source_close(host, manifest, close_process):
    cleared_at = None

    def observe():
        nonlocal cleared_at
        status = host.poll()
        try:
            size = manifest.stat().st_size
        except FileNotFoundError:
            size = None
        if status is not None:
            if status != 0:
                raise RuntimeError(f"detached host exited {status} after the source closed")
            return "owner-exited" if size is None else None
        if size != 0:
            cleared_at = None
            return None
        now = time.monotonic()
        if cleared_at is None:
            cleared_at = now
        if now - cleared_at >= 0.75:
            return "cleared-while-running"
        return None

    mode = until(observe, "detached source cleanup", 8)
    if mode == "cleared-while-running":
        close_process(host)
    if host.poll() != 0 or manifest.exists():
        raise RuntimeError("detached host did not exit cleanly and remove its manifest")
    return mode


def frame(reader, manifest, pid, expected_size=CAPTURE_SIZE, region=COLOR_PATCH):
    try:
        result = subprocess.run([str(reader), "--read-manifest", str(manifest), *region], cwd=manifest.parent,
                                capture_output=True, encoding="utf-8", timeout=5, creationflags=CREATION_FLAGS)
    except subprocess.TimeoutExpired as error:
        raise RuntimeError("the scoped shared texture reader timed out") from error
    if result.returncode:
        raise RuntimeError(f"shared texture reader exited {result.returncode}: {result.stderr.strip()}")
    info = json.loads(result.stdout)
    if (info["producer_pid"] != pid or (info["width"], info["height"]) != expected_size
            or not info["frame_rgb_hash"] or not info["region_rgb_hash"]):
        raise RuntimeError(f"unexpected shared texture identity: {info}")
    return info


def expected_color_hash(region, color):
    left, top, right, bottom = region
    pixel = int(color.lstrip("#"), 16)
    value = 14695981039346656037
    for _ in range((right - left) * (bottom - top)):
        value = ((value ^ pixel) * 1099511628211) & 0xffffffffffffffff
    return f"{value:016x}"


def select_choice(probe, events, render, target, x, y):
    previous = probe["input_events"](events, "suika3")[-1]["sequence"]
    packed = x | (y << 16)
    for message, flags in ((0x0200, 0), (0x0201, 1), (0x0202, 0)):
        if not probe["post"](render, message, flags, packed):
            raise RuntimeError("direct test message did not reach the exact original render window")
        time.sleep(0.05)
    event = until(lambda: next((item for item in probe["input_events"](events, "suika3")
        if item["event"] == "target" and item["sequence"] > previous), None), f"engine choice {target}")
    if (event["target"], event["x"], event["y"]) != (target, x, y):
        raise RuntimeError(f"Suika3 engine choice used an unexpected target or position: {event}")
    return event


def test(scaler, reader, fixture, probe, work, evidence, capture, preselect):
    candidate = work / "candidate"
    candidate.mkdir()
    shutil.copytree(scaler.parent / "effects", candidate / "effects")
    exe = Path(shutil.copyfile(scaler, candidate / scaler.name))
    manifest = work / "suika.vns"
    source = host = None
    try:
        foreground = probe["foreground"]()
        before = probe["cursor_position"]()
        if not foreground:
            raise RuntimeError("a foreground window is required to test background focus preservation")
        source, detail = fixture["launch"]()
        evidence["source_process"] = detail
        root = probe["await_window"](source.pid, lambda item: item["visible"] and item["class"] == "AppMain"
                                     and item["title"] == detail["caption"], 8)
        events = Path(detail["events"])
        evidence["engine_ready"] = probe["fixture_ready"](events, "suika3")
        root_hwnd = root["hwnd"]
        render = probe["suika_renderer"](root_hwnd, source.pid)
        rect = probe["screen_client"](render)
        evidence["window"] = {**root, "render_hwnd": render, "render_class": "AppRender", "render_bounds": rect,
                              "control_id": probe["child_id"](render), "graphics_modules": fixture["graphics_modules"](source)}
        if (rect[2] - rect[0], rect[3] - rect[1]) != (800, 600) or probe["foreground"]() != foreground:
            raise RuntimeError("original scene did not stay in the background with its exact 800x600 renderer")
        if preselect:
            selection = next(item for item in TARGETS if item[0] == preselect)
            evidence["engine_choice_before_scaler"] = select_choice(probe, events, render, *selection)
            time.sleep(0.35)

        arguments = ["--window", str(root_hwnd), f"--{capture}", "--lanczos", "--hidden", "--render-only", "1600x1080",
                     "--share-texture", str(manifest)]
        host = subprocess.Popen([str(exe), *arguments], cwd=candidate, creationflags=CREATION_FLAGS)
        until(lambda: manifest.is_file() and manifest.stat().st_size > 0, "Suika3 shared export", 14)
        time.sleep(0.15)
        snapshot = frame(reader, manifest, host.pid)
        evidence["first_texture"] = snapshot
        if snapshot["region_rgb_hash"] != expected_color_hash(snapshot["region"], fixture["PALETTE"][preselect]):
            raise RuntimeError(f"initial background color differs from the original artwork: {snapshot}")
        evidence["engine_selections"] = []
        seen_hashes = {snapshot["frame_rgb_hash"]}
        for target, x, y in TARGETS:
            if target == preselect:
                continue
            if probe["foreground"]() != foreground or probe["suika_renderer"](root_hwnd, source.pid) != render:
                raise RuntimeError("exact background renderer or existing foreground window changed")
            event = select_choice(probe, events, render, target, x, y)
            time.sleep(0.15)

            def updated_frame():
                image = frame(reader, manifest, host.pid)
                color = expected_color_hash(image["region"], fixture["PALETTE"][target])
                return image if image["frame_rgb_hash"] not in seen_hashes and image["region_rgb_hash"] == color else None

            update = until(updated_frame, f"settled new output for choice {target}")
            if update["generation"] != snapshot["generation"]:
                raise RuntimeError("source actions should update the existing shared texture generation")
            seen_hashes.add(update["frame_rgb_hash"])
            evidence["engine_selections"].append({"event": event, "texture": update})

        final = probe["cursor_position"]()
        visible = [item for item in probe["list_windows"](host.pid) if item["visible"]]
        evidence["desktop"] = {"foreground_before": foreground, "foreground_after": probe["foreground"](),
                               "cursor_before": before, "cursor_after": final, "visible_scaler_windows": visible}
        if before != final or probe["foreground"]() != foreground or visible:
            raise RuntimeError("render-only source changed focus, cursor or visible scaler state")
        probe["close_process"](source)
        cleanup = finish_source_close(host, manifest, probe["close_process"])
        evidence.update(status="pass", source_close_cleared_texture=True, source_cleanup=cleanup)
    finally:
        if host is not None:
            probe["close_process"](host)
        if source is not None:
            probe["close_process"](source)
        log = candidate / "logs" / "vn-upscaler.log"
        if log.is_file():
            evidence["candidate_log"] = str(log)
            evidence["selected_backends"] = CAPTURE_NAME.findall(log.read_text(encoding="utf-8", errors="replace"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler-exe", required=True)
    parser.add_argument("--reader-exe", required=True)
    parser.add_argument("--capture", choices=("wgc", "gdi", "dwm"), default="wgc")
    parser.add_argument("--preselect", type=int, choices=(1, 5, 9), default=0,
                        help="Settle a verified engine choice before starting capture.")
    args = parser.parse_args()
    probe = runpy.run_path(str(HERE / "test-capture.py"))
    fixture = runpy.run_path(str(HERE / "run-suika3.py"))
    probe["set_dpi"](c.c_void_p(-4))
    scaler = probe["e_executable"](args.scaler_exe)
    reader = probe["e_executable"](args.reader_exe)
    work = Path(tempfile.mkdtemp(prefix="suika3-detached-", dir=ROOT / "work" / "fixtures"))
    with scaler.open("rb") as file:
        digest = hashlib.file_digest(file, "sha256").hexdigest()
    evidence = {"status": "fail", "work": str(work), "candidate": str(scaler), "candidate_sha256": digest,
                "requested_capture": args.capture}
    try:
        test(scaler, reader, fixture, probe, work, evidence, args.capture, args.preselect)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        evidence["failure"] = str(error)
    result = json.dumps(evidence, indent=2)
    (work / "result.json").write_text(result + "\n", encoding="utf-8")
    print(result)
    return int(evidence["status"] != "pass")


if __name__ == "__main__":
    raise SystemExit(main())
