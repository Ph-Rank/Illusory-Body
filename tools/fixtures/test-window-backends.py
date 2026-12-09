"""Probe concrete Windows capture backends using the original scoped fixture."""
import argparse
import hashlib
import json
import os
import re
import runpy
import shutil
import subprocess
import tempfile
import time
from pathlib import Path
from types import SimpleNamespace

HERE = Path(__file__).resolve().parent
H = SimpleNamespace(**runpy.run_path(str(HERE / "test-capture.py")))
is_iconic = H.bind("IsIconic", H.w.BOOL, H.w.HWND)
get_dc = H.bind("GetDC", H.w.HDC, H.w.HWND)
release_dc = H.bind("ReleaseDC", H.c.c_int, H.w.HWND, H.w.HDC)
get_pixel = H.bind("GetPixel", H.w.DWORD, H.w.HDC, H.c.c_int, H.c.c_int,
                   dll=H.c.WinDLL("gdi32", use_last_error=True))
CAPTURE_OPTIONS = {
    "wgc": {"Windows Graphics Capture", "Windows 图形捕获"},
    "gdi": {"GDI (older 2D games)", "GDI（旧版 2D 游戏）"},
    "dwm": {"DWM shared surface (legacy fallback)", "DWM 共享表面（旧版捕获备选）"},
    "auto": {"Automatic (WGC, then GDI)", "自动（图形捕获失败时尝试 GDI）"},
}
CAPTURE_NAMES = {"wgc": "Graphics Capture", "gdi": "GDI", "dwm": "DwmSharedSurface"}
RENDERERS = {"gdi": "GDI", "ddraw": "DirectDraw 7", "d3d9": "D3D9", "d3d11": "D3D11"}
SURFACE_TITLES = {"opaque": "", "uniform": " uniform alpha", "per-pixel": " per-pixel alpha"}
SOURCE_MODES = {"visible": 9, "hidden": 0, "minimized": 7}
CAPTURE_LOG = re.compile(r"(?:当前捕获模式|Capture mode):[ \t]*([^\r\n]+)")
LAMP_COLORS = [(75, 116, 147), (216, 135, 95)]


def window_state(hwnd):
    if not H.window_visible(hwnd):
        return "hidden"
    return "minimized" if is_iconic(hwnd) else "visible"


def set_source_state(hwnd, desired):
    if not H.show_async(hwnd, SOURCE_MODES[desired]):
        raise RuntimeError(f"cannot set original source to {desired}")
    deadline = time.monotonic() + 2
    while time.monotonic() < deadline:
        state = window_state(hwnd)
        if state == desired:
            return state
        time.sleep(0.03)
    raise RuntimeError(f"original source did not enter {desired}")


def capture_attempts(app):
    log = app / "logs" / "vn-upscaler.log"
    if log.is_file():
        return CAPTURE_LOG.findall(log.read_text(encoding="utf-8", errors="replace"))
    return []


def find_preview(pid, hwnd, seconds, panel=None):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if preview := H.current_preview(pid, hwnd):
            return preview
        if panel and H.panel_text_of(panel, {"Capture failed. Try another capture method."}):
            return None
        time.sleep(0.05)
    return None


def press_fixture_key(hwnd, key):
    if not H.post(hwnd, 0x0100, key, 1) or not H.post(hwnd, 0x0101, key, 0xc0000001):
        raise RuntimeError("cannot send the scoped original fixture key")


def change_dialogue(hwnd, log):
    previous_count = len(H.input_events(log, "native"))
    press_fixture_key(hwnd, 0x20)
    deadline = time.monotonic() + 1.5
    while time.monotonic() < deadline:
        if any(event["event"] == "advance" for event in H.input_events(log, "native")[previous_count:]):
            return
        time.sleep(0.03)
    raise RuntimeError("original fixture did not record the dialogue action")


def sample_layered_source(source, backdrop, source_rect, expected):
    """Observe three known pixels only while the original scene owns those points."""
    left, top, right, bottom = source_rect
    locations = {"right_band": (3, 4), "left_band": (1, 5), "corner": (1, 12)}
    screen = get_dc(None)
    if not screen:
        raise RuntimeError("cannot read the original fixture's scoped pixel colors")
    try:
        deadline = time.monotonic() + 1.5
        while time.monotonic() < deadline:
            colors = {}
            owners = {}
            for key, (numerator, denominator) in locations.items():
                point = H.w.POINT(left + (right - left) * numerator // denominator,
                                  top + (bottom - top) * 9 // 100)
                owner = H.from_point(point)
                if owner not in {source, backdrop}:
                    raise RuntimeError(f"layered source marker {key} is occluded by another window")
                color = get_pixel(screen, point.x, point.y)
                if color == 0xffffffff or H.from_point(point) != owner:
                    raise RuntimeError("the original fixture marker pixel could not be verified")
                colors[key] = [(color >> offset) & 255 for offset in (0, 8, 16)]
                owners[key] = "source" if owner == source else "backdrop"
            if all(abs(actual - wanted) <= 12 for key in expected
                   for actual, wanted in zip(colors[key], expected[key], strict=True)):
                return {"rgb": colors, "hit_windows": owners}
            time.sleep(0.05)
    finally:
        release_dc(None, screen)
    raise RuntimeError(f"original layered scene markers hit {owners} with unexpected RGB {colors}")


def reference_layers(source, backdrop, source_rect, surface, source_log, evidence):
    alpha = (175, 175, 175) if surface == "uniform" else (255, 150, 0)
    sample = evidence["source_desktop_marker"] = {}
    for phase, lamp in zip(("initial", "after_advance"), LAMP_COLORS, strict=True):
        if phase == "after_advance":
            change_dialogue(source, source_log)
        expected = {key: [round(channel * opacity / 255) for channel in lamp]
                    for key, opacity in zip(("right_band", "left_band", "corner"), alpha, strict=True)}
        sample[phase] = sample_layered_source(source, backdrop, source_rect, expected)


def sample_changed_frames(command, source, source_log, result):
    result["before"] = H.sample_preview(command)
    initial = result["before"].get("frame_rgb_hash") or result["before"].get("sample_hash")
    change_dialogue(source, source_log)
    result["after"] = []
    for _ in range(3 if initial else 1):
        time.sleep(0.12)
        sample = H.sample_preview(command)
        result["after"].append(sample)
        current = sample.get("frame_rgb_hash") or sample.get("sample_hash")
        if not initial:
            raise RuntimeError("first preview did not contain a colored original fixture frame" if current
                               else "no colored original fixture frame before or after scene advance")
        if current and current != initial:
            return
    raise RuntimeError("the original scene action did not change the captured preview")


def verify_frame_cadence(source, command, evidence):
    # Initial source typewriter animation has settled within this interval.
    time.sleep(2.5)
    evidence["still"] = [H.sample_preview(command), H.sample_preview(command)]
    press_fixture_key(source, 0x71)  # F2 enables the original moving background.
    try:
        evidence["moving"] = []
        for _ in range(3):
            time.sleep(0.17)
            evidence["moving"].append(H.sample_preview(command))
    finally:
        press_fixture_key(source, 0x71)
    time.sleep(0.18)
    evidence["stopped"] = [H.sample_preview(command), H.sample_preview(command)]
    still = [frame.get("frame_rgb_hash") for frame in evidence["still"]]
    moving = [frame.get("frame_rgb_hash") for frame in evidence["moving"]]
    stopped = [frame.get("frame_rgb_hash") for frame in evidence["stopped"]]
    evidence["still_stable"] = bool(still[0] and still[0] == still[1])
    evidence["stopped_stable"] = bool(stopped[0] and stopped[0] == stopped[1])
    evidence["animation_changes"] = bool(all(moving) and len(set(moving)) > 1)
    if not (evidence["still_stable"] and evidence["animation_changes"] and evidence["stopped_stable"]):
        raise RuntimeError("captured frame cadence did not match settled and moving scene states")


def audit_input(preview, source, source_log, renderer, command, evidence):
    output = preview["hwnd"]
    source_rect = H.property_rect(output, "Src")
    targets = H.target_points(source_rect, H.property_rect(output, "Dest"), H.screen_client(source))
    clicks = evidence["clicks"] = H.replay_clicks(output, source, source_log, renderer, targets, False, None)
    baseline = H.sample_preview(command)
    controls = evidence["controls"] = H.replay_controls(output, source, source_log, renderer, targets[5], False,
                                                       command, baseline)
    if (clicks["cursor_before"] != clicks["cursor_after"] or controls["cursor_before"] != controls["cursor_after"]
        or any(probe["activated_target"] != probe["expected_target"] for probe in clicks["probes"])
        or any(not (probe["activated"] and probe["mapped_position_matches"] and probe["output_changed"])
               for probe in controls["panels"])):
        raise RuntimeError("mapped input did not match original fixture targets and scene controls")


def select_backend(panel, source_title, source_exe, backend):
    sources = H.dialog_item(panel, 104)
    H.select_row(sources, H.unique_row(sources, {f"{source_title}  [{source_exe.name}]"}), panel, 104)
    capture = H.panel_combo(panel, CAPTURE_OPTIONS[backend])
    H.select_row(capture, H.unique_row(capture, CAPTURE_OPTIONS[backend]))
    effects = H.panel_combo(panel, {"Lanczos"})
    H.select_row(effects, H.unique_row(effects, {"Lanczos"}))
    H.select_row(H.dialog_item(panel, 106), 1, panel, 106)


def sha256(path):
    with path.open("rb") as contents:
        return hashlib.file_digest(contents, "sha256").hexdigest()


def test(args):
    work_root = H.ROOT / "work" / "window-backend-probes"
    work_root.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix=f"{args.backend}-{args.state}-{args.renderer}-{args.surface}-", dir=work_root))
    scaler = H.e_executable(args.scaler_exe)
    sampler = H.e_executable(args.sampler_exe)
    fixture_bin = H.NATIVE_FIXTURES / "Win32" if args.renderer in {"ddraw", "d3d9"} else H.NATIVE_FIXTURES
    source_exe = H.e_executable(args.fixture_exe or fixture_bin / "VnEngineFixture.exe")
    source_title = f"VN Engine Fixture [{RENDERERS[args.renderer]}{SURFACE_TITLES[args.surface]}]"
    source_log = work / "fixture.jsonl"
    app = work / "disposable-app"
    app.mkdir()
    app_exe = app / scaler.name
    shutil.copy2(scaler, app_exe)
    shutil.copytree(scaler.parent / "effects", app / "effects")
    evidence = {"work": str(work), "candidate": str(scaler), "sha256": sha256(scaler),
                "fixture_exe": str(source_exe), "fixture_sha256": sha256(source_exe),
                "sampler_exe": str(sampler), "sampler_sha256": sha256(sampler),
                "backend": args.backend, "renderer": args.renderer, "surface": args.surface, "state": args.state}

    fixture = None
    process = None
    backdrop = None
    try:
        fixture_command = [str(source_exe), "--renderer", args.renderer, "--log", str(source_log)]
        if args.surface != "opaque":
            fixture_command.extend(("--layered", args.surface, "--x", "200", "--y", "180"))
        fixture = subprocess.Popen(fixture_command, cwd=work)
        source = H.await_window(fixture.pid,
            lambda item: item["visible"] and item["class"] == H.NATIVE_CLASS and item["title"] == source_title, 10)["hwnd"]
        source_info = H.fixture_ready(source_log, "native")
        evidence["source"] = source_info
        if args.surface != "opaque":
            backdrops = [item for item in H.list_windows(fixture.pid)
                         if item["class"] == "VNUpscalerOriginalFixtureBackdrop" and item["visible"]]
            if len(backdrops) != 1:
                raise RuntimeError("the original layered scene did not provide its black backdrop")
            backdrop = backdrops[0]["hwnd"]
            bl, bt, br, bb = evidence["backdrop"] = H.screen_client(backdrop)
            sl, st, sr, sb = evidence["source_client"] = H.screen_client(source)
            if not (bl <= sl < sr <= br and bt <= st < sb <= bb):
                raise RuntimeError("the black backdrop does not cover the original layered scene")
            reference_layers(source, backdrop, (sl, st, sr, sb), args.surface, source_log, evidence)
        if backdrop is not None or args.renderer == "ddraw":
            evidence["source_wgc"] = H.sample_preview(
                [str(sampler), "--sample-native-source", str(source), str(fixture.pid), str(source_exe)])

        process = subprocess.Popen([str(app_exe)], cwd=app)
        panel = H.await_window(process.pid,
            lambda item: item["visible"] and item["class"] == H.PANEL_CLASS, 10)["hwnd"]
        select_backend(panel, source_title, source_exe, args.backend)
        initial_state, _, period = args.state.partition("-")
        if period == "start":
            evidence["observed_source_state"] = set_source_state(source, initial_state)
        H.panel_button(panel, 101)
        preview = find_preview(process.pid, source, 1.5 if period == "start" else 12,
                               panel if args.backend != "auto" else None)
        evidence["preview_present"] = preview is not None
        if period == "start":
            labels = {"Select a visible game window.", "请选择可见的游戏窗口。"}
            evidence["panel_status"] = H.panel_text_of(panel, labels)
            if preview or not evidence["panel_status"]:
                raise RuntimeError("unavailable starting source was not rejected by the normal settings panel")
        else:
            if not preview:
                evidence["panel_status"] = H.panel_text_of(panel, {"Capture failed. Try another capture method."})
                raise RuntimeError("requested capture backend did not present an output")
            if backdrop is not None and not H.set_window_pos(backdrop, source, 0, 0, 0, 0, 0x0013):
                raise RuntimeError("could not anchor the black backdrop beneath its original layered scene")
            command = [str(sampler), str(preview["hwnd"]), str(app_exe), str(source_exe)]
            if args.cadence:
                evidence["cadence"] = {}
                verify_frame_cadence(source, command, evidence["cadence"])
            evidence["frames"] = {}
            sample_changed_frames(command, source, source_log, evidence["frames"])
            evidence["published_backend"] = (capture_attempts(app) or [None])[-1]
            expected_backend = CAPTURE_NAMES.get(args.backend)
            actual_backend = evidence["published_backend"]
            if ((expected_backend and actual_backend != expected_backend)
                or (args.backend == "auto" and actual_backend not in (CAPTURE_NAMES["wgc"], CAPTURE_NAMES["gdi"]))):
                raise RuntimeError("the active capture backend did not match the panel setting")
            if args.input_audit:
                evidence["input"] = {}
                audit_input(preview, source, source_log, args.renderer, command, evidence["input"])
            if period == "after":
                transition = {"observed_source_state": set_source_state(source, initial_state)}
                evidence["transition"] = transition
                deadline = time.monotonic() + 2.5
                while H.current_preview(process.pid, source) and time.monotonic() < deadline:
                    time.sleep(0.04)
                transition["preview_hidden_or_stopped"] = H.current_preview(process.pid, source) is None
                transition["restored_source_state"] = set_source_state(source, "visible")
                restored = find_preview(process.pid, source, 2.5)
                transition["restart"] = "automatic" if restored else "normal Start"
                if not restored:
                    H.panel_button(panel, 101)
                    restored = find_preview(process.pid, source, 8)
                if not restored:
                    raise RuntimeError("restored original source did not republish a preview")
                transition["recovered_frames"] = {}
                restored_command = [str(sampler), str(restored["hwnd"]), str(app_exe), str(source_exe)]
                sample_changed_frames(restored_command, source, source_log, transition["recovered_frames"])
                if not transition["preview_hidden_or_stopped"]:
                    raise RuntimeError("the old preview remained visible while its original source was unavailable")
        evidence["status"] = "pass"
    except (RuntimeError, OSError, ValueError, subprocess.SubprocessError) as error:
        evidence.update(status="fail", failure=str(error))
    finally:
        if process is not None:
            H.close_process(process)
        if fixture is not None:
            H.close_process(fixture)
        evidence["capture_attempts"] = capture_attempts(app)
        (work / "result.json").write_text(json.dumps(evidence, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print(json.dumps(evidence, ensure_ascii=False))
    return evidence["status"] == "pass"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler-exe", required=True)
    parser.add_argument("--sampler-exe", required=True)
    parser.add_argument("--fixture-exe", help="original fixture executable on E; defaults to the normal local build")
    parser.add_argument("--backend", choices=CAPTURE_OPTIONS, required=True)
    parser.add_argument("--renderer", choices=RENDERERS, default="gdi")
    parser.add_argument("--surface", choices=SURFACE_TITLES, default="opaque")
    parser.add_argument("--state", choices=["visible", "hidden-start", "minimized-start", "hidden-after", "minimized-after"],
                        default="visible")
    parser.add_argument("--cadence", action="store_true", help="Check settled, moving and re-settled dense frame hashes.")
    parser.add_argument("--input-audit", action="store_true", help="Verify mapped clicks, menu and history controls.")
    args = parser.parse_args()
    if args.surface != "opaque" and args.renderer != "gdi":
        parser.error("the original layered surface is a GDI fixture")
    H.set_dpi(H.c.c_void_p(-4))
    return 0 if test(args) else 1


if __name__ == "__main__":
    raise SystemExit(main())
