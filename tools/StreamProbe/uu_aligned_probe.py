"""Check the desktop-side UU invariant with our exact Windows windows and no remote product."""

import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
import math
from pathlib import Path
import tempfile
import time
import uuid

from gui_publication_probe import (
    Process, close_desktop, create_desktop, current_thread, get_desktop, input_desktop, send, set_desktop,
)
from hybrid_probe import candidate_copy
from run_fixture import (
    CONTROL_CLASS, PROJECT_ROOT, SCALER_CLASS, artifact, bind, find_window, foreground_window,
    get_window_rect, is_visible, physical_cursor, post_message, ready_event, set_thread_dpi, set_window_pos,
    wait_for, window_pid,
)


client_to_screen = bind("ClientToScreen", W.BOOL, W.HWND, C.POINTER(W.POINT))
client_rect = bind("GetClientRect", W.BOOL, W.HWND, C.POINTER(W.RECT))
window_from_point = bind("WindowFromPoint", W.HWND, W.POINT)
get_dpi = bind("GetDpiForWindow", W.UINT, W.HWND)
get_style = bind("GetWindowLongW", W.LONG, W.HWND, C.c_int)
is_iconic = bind("IsIconic", W.BOOL, W.HWND)
show_window = bind("ShowWindow", W.BOOL, W.HWND, C.c_int)
get_window = bind("GetWindow", W.HWND, W.HWND, W.UINT)


def bounds(hwnd):
    rect = W.RECT()
    if not get_window_rect(hwnd, C.byref(rect)):
        raise C.WinError(C.get_last_error())
    return rect.left, rect.top, rect.right, rect.bottom


def pixel_client(hwnd):
    rect = W.RECT()
    if not client_rect(hwnd, C.byref(rect)):
        raise C.WinError(C.get_last_error())
    start, end = W.POINT(rect.left, rect.top), W.POINT(rect.right, rect.bottom)
    if not client_to_screen(hwnd, C.byref(start)) or not client_to_screen(hwnd, C.byref(end)):
        raise C.WinError(C.get_last_error())
    return start.x, start.y, end.x, end.y


def native_cursor():
    point = W.POINT()
    return [point.x, point.y] if physical_cursor(C.byref(point)) else None


def rows(trace, pid):
    records = []
    for line in trace.read_bytes().splitlines():
        try:
            entry = json.loads(line)
        except ValueError:
            continue
        if entry.get("pid") == pid:
            records.append(entry)
    return records


def crop_in_client(client):
    left, top, right, bottom = client
    dx, dy = (right - left) / 8, (bottom - top) / 8
    return tuple(int(math.copysign(math.floor(abs(value) + 0.5), value)) for value in (
        left + dx, top + dy, right - dx, bottom - dy,
    ))


def scenario(source, hwnd, app, trace, report, label, cropped, *, child=None, legacy=False):
    target_window = child or hwnd
    client = pixel_client(target_window)
    logical = None
    if legacy:
        # A DPI-unaware fixture measures its own logical client, then asks Windows for physical pixels.
        def legacy_geometry():
            found = next((entry for entry in reversed(rows(trace, source.pid))
                          if entry["event"] in {"ready", "move", "size", "dpi"} and entry["hwnd"] == target_window), None)
            if not found or not found.get("legacy_dpi") or found.get("dpi") != 96:
                return None
            return found

        source_geometry = wait_for(legacy_geometry, "source-owned legacy DPI geometry")
        client = tuple(source_geometry[f"physical_{axis}"] for axis in ("left", "top", "right", "bottom"))
        logical = (source_geometry["width"], source_geometry["height"])
    expected = crop_in_client(client) if cropped else client

    def visible_aligned():
        overlay = find_window(SCALER_CLASS, "VN Upscaler")
        return overlay if (overlay and window_pid(overlay) == app.pid and is_visible(overlay)
                           and get_window(overlay, 4) == hwnd and bounds(overlay) == expected) else None

    overlay = wait_for(visible_aligned, f"visible aligned overlay after {label}", 16)
    styles = get_style(overlay, -20)
    if styles & 0x08080020 != 0x08080020:
        raise AssertionError(f"aligned overlay lost transparency or no-activation styles: {styles:#x}")
    before = len(rows(trace, source.pid))
    hits = []
    width, height = client[2] - client[0], client[3] - client[1]
    logical_width, logical_height = logical or (width, height)
    for index in range(9):
        x = logical_width * (2 + index % 3 * 3) // 10
        y = logical_height * (2 + index // 3 * 3) // 10
        physical = W.POINT(client[0] + round(x * width / logical_width), client[1] + round(y * height / logical_height))
        if window_from_point(physical) != target_window:
            raise AssertionError(f"the original game is not the Win32 hit target at {physical.x},{physical.y}")
        # SendMessageTimeout uses the sending thread's per-monitor context. Windows
        # virtualizes the physical client delta before a DPI-unaware target sees it.
        encoded = ((physical.y - client[1]) & 0xFFFF) << 16 | ((physical.x - client[0]) & 0xFFFF)
        # Replay only to the Win32-verified fixture. No SendInput, desktop switch or cursor move.
        send(target_window, 0x0201, 0x0001, encoded)
        send(target_window, 0x0202, 0, encoded)
        hits.append({"desktop_point": [physical.x, physical.y], "original_client_point": [x, y]})
    new_events = rows(trace, source.pid)[before:]
    releases = [row for row in new_events if row["event"] == "left-up"]
    target_ids = [row["target"] for row in releases]
    if target_ids != list(range(1, 10)):
        raise AssertionError(f"unexpected fixture target IDs on {label}: {target_ids}")
    for event, hit in zip(releases, hits, strict=True):
        if any(abs(actual - expected) > 1 for actual, expected in zip((event["x"], event["y"]), hit["original_client_point"], strict=True)):
            raise AssertionError("Windows did not deliver the expected original game-client point")
    dwell = [row for row in new_events if row["event"] == "advance"]
    if len(dwell) < 8:
        raise AssertionError("the fixture did not act on the scoped mouse releases")
    report["stages"].append({"stage": label, "source_hwnd": hwnd, "overlay_hwnd": overlay,
                             "dpi": get_dpi(hwnd), "client": client, "overlay": expected,
                             "legacy_logical_client_size": logical,
                             "native_hit_tests": hits, "fixture_target_ids": target_ids,
                             "dialogue_advances": len(dwell)})
    return overlay


def verify_modal(source, hwnd, child, app, trace, report):
    area = "child" if child else "root"
    overlay = scenario(source, hwnd, app, trace, report, f"{area}-content", False, child=child)
    if not post_message(child or hwnd, 0x0100, 0x72, 0):  # Fixture F3 opens its own modal dialog.
        raise C.WinError(C.get_last_error())

    def owned_dialog():
        modal = find_window("#32770", "VN Engine Fixture [Owned Modal]")
        return modal if modal and is_visible(modal) and window_pid(modal) == source.pid and get_window(modal, 4) == hwnd else None

    modal = wait_for(owned_dialog, "fixture-owned modal dialog")
    try:
        wait_for(lambda: not is_visible(overlay), "aligned overlay hidden while the modal owns input")
        report[f"{area}_overlay_hidden_for_modal"] = True
    finally:
        post_message(modal, 0x0010, 0, 0)  # WM_CLOSE, only for the exact fixture dialog.
    wait_for(lambda: not owned_dialog(), "fixture dialog dismissed")
    resumed = scenario(source, hwnd, app, trace, report, f"same-{area}-after-modal", False, child=child)
    if resumed != overlay:
        raise AssertionError("temporary modal did not resume the existing overlay")


def above(upper, lower):
    current = get_window(lower, 3)  # GW_HWNDPREV
    while current:
        if current == upper:
            return True
        current = get_window(current, 3)
    return False


def raise_without_activation(hwnd):
    if not set_window_pos(hwnd, None, 0, 0, 0, 0, 0x0213):  # HWND_TOP, NOOWNERZORDER | NOACTIVATE | NOMOVE | NOSIZE
        raise C.WinError(C.get_last_error())


def verify_stacking(source, hwnd, cover, app, trace, report, topmost):
    left, top, right, bottom = pixel_client(hwnd)
    point = W.POINT((left + right) // 2, (top + bottom) // 2)

    def visible():
        overlay = find_window(SCALER_CLASS, "VN Upscaler")
        return overlay if overlay and window_pid(overlay) == app.pid and is_visible(overlay) else None

    overlay = wait_for(visible, "aligned output while an unrelated window covers it")

    def sample(label):
        report[label] = {"cover_above_game": above(cover, hwnd), "cover_above_overlay": above(cover, overlay),
                         "overlay_above_game": above(overlay, hwnd), "native_hit": window_from_point(point),
                         "topmost": [bool(get_style(window, -20) & 8) for window in (cover, hwnd, overlay)]}
        return report[label]

    initial = sample("initially_covered")
    if not all((initial["cover_above_game"], initial["cover_above_overlay"], initial["overlay_above_game"],
                initial["native_hit"] == cover, initial["topmost"] == [topmost] * 3)):
        raise AssertionError("starting aligned capture raised the game or drew its overlay above the covering application")

    # Moving only the unrelated fixture exposes the game without activating the private desktop.
    if not set_window_pos(cover, W.HWND(-2 if topmost else 1), 0, 0, 0, 0, 0x0213):
        raise C.WinError(C.get_last_error())
    wait_for(lambda: window_from_point(point) == hwnd, "source exposed by the unrelated window")
    if scenario(source, hwnd, app, trace, report, "uncovered", False) != overlay:
        raise AssertionError("restacking rebuilt the aligned overlay")
    opened = sample("game_on_top")
    if (opened["cover_above_game"] or opened["cover_above_overlay"] or not opened["overlay_above_game"] or
            opened["topmost"] != [False, topmost, topmost]):
        raise AssertionError("raising the game did not raise its already running aligned view")

    # Moving a passive window to HWND_TOP on an inactive desktop can be ignored.
    # Promote and demote this unrelated test window to land at the front of the normal band.
    for band in ((-1,) if topmost else (-1, -2)):
        if not set_window_pos(cover, W.HWND(band), 0, 0, 0, 0, 0x0213):
            raise C.WinError(C.get_last_error())
    covered = sample("covered_again")
    if not all((covered["cover_above_game"], covered["cover_above_overlay"], covered["overlay_above_game"],
                covered["native_hit"] == cover, covered["topmost"] == [topmost] * 3)):
        raise AssertionError("covering the active game did not cover its aligned view")


def verify_resize_burst(source, hwnd, app, trace, report, interval, require_quiet):
    initial = scenario(source, hwnd, app, trace, report, "before-resize-burst", False)
    window = bounds(hwnd)
    width, height = window[2] - window[0], window[3] - window[1]
    observed = []
    for sequence in range(1, 19):
        if not set_window_pos(hwnd, None, 0, 0, width + sequence * 10, height + sequence * 6, 0x0016):
            raise C.WinError(C.get_last_error())
        time.sleep(interval / 1000)
        proposed = find_window(SCALER_CLASS, "VN Upscaler")
        current = pixel_client(hwnd)
        visible = bool(proposed and window_pid(proposed) == app.pid and is_visible(proposed))
        observed.append({"step": sequence, "client": current, "overlay_visible": visible,
                         "overlay": bounds(proposed) if visible else None})
    report["resize_burst_observations"] = observed
    # Wait for the final physical geometry, then validate application actions on that layout.
    final = scenario(source, hwnd, app, trace, report, "after-resize-burst", False)
    if final == initial:
        raise AssertionError("the source burst did not invalidate the old overlay")
    visible_during = sum(item["overlay_visible"] for item in observed[1:-1])
    report["visible_intermediate_samples"] = visible_during
    if require_quiet and visible_during:
        raise AssertionError("the aligned output reappeared during the source's continuing resize sequence")


def run(source_image, candidate, root, report, args):
    active = input_desktop()
    owner_thread = get_desktop(current_thread())
    name = "VN_Aligned_" + uuid.uuid4().hex
    isolated = create_desktop(name, None, None, 0, 0x01ff, None)
    if not isolated:
        raise C.WinError(C.get_last_error())
    source = app = hwnd = cover = cover_window = None
    try:
        if not set_desktop(isolated) or not set_thread_dpi(W.HANDLE(-4)):
            raise C.WinError(C.get_last_error())
        trace = root / "fixture.jsonl"
        baseline_cursor = native_cursor()
        source_args = ["--x", 120, "--y", 160, "--width", 640, "--height", 480, "--no-activate", "--log", trace]
        if args.legacy_dpi:
            source_args.append("--legacy-dpi")
        if args.child_modal:
            source_args.append("--child-client")
            profile = candidate.parent / "config" / "vn-profiles.json"
            profile.parent.mkdir(exist_ok=True)
            profile.write_text(json.dumps({"version": 1, "games": [{"executable": str(source_image),
                "childViewport": {"version": 1, "path": [{"class": "VNUpscalerOriginalFixtureCanvas", "controlId": 101}]}}]}),
                encoding="utf-8")
        source = Process(source_image, source_args, name, root)
        ready = wait_for(lambda: ready_event(trace, source.pid), "private source window")
        hwnd = ready["root_hwnd"]
        if foreground_window() or window_pid(hwnd) != source.pid:
            raise AssertionError("the private source unexpectedly has foreground or belongs to another process")
        if (args.root_modal or args.topmost_stacking) and not set_window_pos(hwnd, W.HWND(-1), 0, 0, 0, 0, 0x0013):
            raise C.WinError(C.get_last_error())
        if args.stacking or args.topmost_stacking:
            cover_trace = root / "cover.jsonl"
            cover = Process(source_image, ["--x", 120, "--y", 160, "--width", 640, "--height", 480,
                                           "--no-activate", "--log", cover_trace], name, root)
            existing = wait_for(lambda: ready_event(cover_trace, cover.pid), "unrelated covering fixture")
            cover_window = existing["root_hwnd"]
            if window_pid(cover_window) != cover.pid or get_window(cover_window, 4):
                raise AssertionError("the covering window is not independent")
            if args.topmost_stacking:
                if not set_window_pos(cover_window, W.HWND(-1), 0, 0, 0, 0, 0x0213):
                    raise C.WinError(C.get_last_error())
            else:
                raise_without_activation(cover_window)
            if not above(cover_window, hwnd):
                raise AssertionError("the unrelated window did not start above the game")
        arguments = ["--window", hwnd, "--hidden", "--uu-remote", "--gdi", "--lanczos"]
        if args.crop:
            arguments.extend(("--crop", "0.125,0.125,0.875,0.875"))
        app = Process(candidate, arguments, name, candidate.parent)
        if args.stacking or args.topmost_stacking:
            verify_stacking(source, hwnd, cover_window, app, trace, report, args.topmost_stacking)
            return
        if args.child_modal or args.root_modal:
            verify_modal(source, hwnd, ready["hwnd"] if args.child_modal else None, app, trace, report)
            return
        if args.resize_burst:
            verify_resize_burst(source, hwnd, app, trace, report, args.resize_interval_ms, args.require_quiet)
            return

        def sample_layout(label):
            return scenario(source, hwnd, app, trace, report, label, args.crop, legacy=args.legacy_dpi)

        overlay = sample_layout("initial")

        if not set_window_pos(hwnd, None, 532, 260, 0, 0, 0x0015):
            raise C.WinError(C.get_last_error())
        moved = sample_layout("moved")
        if moved == overlay:
            raise AssertionError("move did not invalidate the original output window")

        if not set_window_pos(hwnd, None, -42, 225, 0, 0, 0x0015):
            raise C.WinError(C.get_last_error())
        negative = sample_layout("negative-desktop-origin")
        if negative == moved or pixel_client(hwnd)[0] >= 0:
            raise AssertionError("the source did not acquire a negative physical client origin")

        left, top, right, bottom = bounds(hwnd)
        if not set_window_pos(hwnd, None, left, top, right - left + 160, bottom - top + 80, 0x0014):
            raise C.WinError(C.get_last_error())
        resized = sample_layout("resized")
        if resized == negative:
            raise AssertionError("resize did not invalidate the original output window")

        send(resized, 0x007e, 32, 3840 | 2160 << 16)  # WM_DISPLAYCHANGE to our window only.
        refreshed = sample_layout("display-change-notification")
        if refreshed == resized:
            raise AssertionError("display notification did not invalidate the original output window")

        show_window(hwnd, 6)  # SW_MINIMIZE on the private source only
        wait_for(lambda: is_iconic(hwnd) and not is_visible(refreshed), "old overlay hidden after minimize")
        report["old_overlay_hidden_while_minimized"] = True
        show_window(hwnd, 4)  # SW_SHOWNOACTIVATE restores the same private source
        wait_for(lambda: not is_iconic(hwnd), "source restored without activation")
        sample_layout("restored")

        report["private_foreground"] = foreground_window()
        report["cursor_before"] = baseline_cursor
        report["cursor_after"] = native_cursor()
        if report["private_foreground"] or input_desktop() != active:
            raise AssertionError("the candidate changed foreground or the interactive desktop")

        report["source_exit_code"] = source.close(hwnd)
        source = None
        wait_for(lambda: not find_window(SCALER_CLASS, "VN Upscaler"), "enhancement removed after source closes")
        report["overlay_removed_on_source_close"] = True
    finally:
        if app:
            panel = find_window(CONTROL_CLASS, None)
            report["app_exit_code"] = app.close(panel)
        if source:
            report["source_exit_code"] = source.close(hwnd)
        if cover:
            report["cover_exit_code"] = cover.close(cover_window)
        restored = bool(set_desktop(owner_thread))
        report["interactive_desktop_preserved"] = restored and input_desktop() == active
        close_desktop(isolated)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler", required=True, type=Path)
    parser.add_argument("--fixture", required=True, type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--crop", action="store_true")
    mode.add_argument("--root-modal", action="store_true")
    mode.add_argument("--child-modal", action="store_true")
    mode.add_argument("--stacking", action="store_true")
    mode.add_argument("--topmost-stacking", action="store_true")
    mode.add_argument("--resize-burst", action="store_true")
    parser.add_argument("--resize-interval-ms", type=int, choices=range(12, 76), default=27)
    parser.add_argument("--require-quiet", action="store_true", help="Require a resize burst to keep the overlay hidden until the end")
    parser.add_argument("--legacy-dpi", action="store_true", help="Let the game's native window stay at 96 DPI")
    args = parser.parse_args()
    if args.require_quiet and not args.resize_burst:
        parser.error("--require-quiet requires --resize-burst")
    if args.legacy_dpi and (args.root_modal or args.child_modal or args.stacking or args.topmost_stacking or args.resize_burst):
        parser.error("--legacy-dpi applies to the ordinary relocation and crop scenarios")
    fixture = artifact(str(args.fixture), "VnEngineFixture.exe")
    source = artifact(str(args.scaler), "VnUpscaler.exe")
    root = Path(tempfile.mkdtemp(prefix="native-uu-aligned-", dir=PROJECT_ROOT / "work"))
    report = {"status": "failed", "stages": [], "cropped": args.crop, "child_modal": args.child_modal,
              "root_modal": args.root_modal, "stacking": args.stacking or args.topmost_stacking, "topmost_stacking": args.topmost_stacking,
              "resize_burst": args.resize_burst, "legacy_dpi": args.legacy_dpi,
              "capture": "GDI on an inactive Windows desktop", "input": "Win32 hit-test and scoped original-fixture messages"}
    print(root, flush=True)
    try:
        candidate = candidate_copy(source, root / "candidate")
        report["sha256"] = hashlib.sha256(candidate.read_bytes()).hexdigest()
        run(fixture, candidate, root, report, args)
        if args.resize_burst:
            log = (candidate.parent / "logs" / "vn-upscaler.log").read_text(encoding="utf-8")
            report["interval_ms"] = args.resize_interval_ms
            report["scaling_initializations"] = log.count("缩放开始")
        if any(report.get(key, 0) != 0 for key in ("app_exit_code", "source_exit_code", "cover_exit_code")) or not report["interactive_desktop_preserved"]:
            raise AssertionError("private applications did not close normally")
        report["status"] = "pass"
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        (root / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
