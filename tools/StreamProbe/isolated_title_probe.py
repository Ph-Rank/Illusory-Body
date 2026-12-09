"""Check desktop-composited title pixels, native menu input and recovery on our own fixture."""
import argparse
import ctypes as C
from ctypes import wintypes as W
import json
from pathlib import Path
import runpy
import tempfile
import time
import uuid

import psutil

from isolated_player_probe import (click_reading_picture, close_window, focus_fixture, from_point,
                                   presentation, registered_location, start_foreground_fixture, start_player)
from run_fixture import (PROJECT_ROOT, artifact, bind, find_window, foreground_window, get_property,
                         is_visible, ready_event, set_thread_dpi, wait_for, window_pid)
from uu_aligned_probe import bounds, get_style, pixel_client, rows


FRAME_CLASS = "VN_Upscaler_GameFrame"
scene = runpy.run_path(str(PROJECT_ROOT / "tools/fixtures/test-capture.py"))
get_dc = bind("GetDC", W.HDC, W.HWND)
release_dc = bind("ReleaseDC", C.c_int, W.HWND, W.HDC)
get_menu = bind("GetMenu", W.HMENU, W.HWND)
get_item_rect = bind("GetMenuItemRect", W.BOOL, W.HWND, W.HMENU, W.UINT, C.POINTER(W.RECT))
paint_desktop = bind("PaintDesktop", W.BOOL, W.HDC)
system_metric = bind("GetSystemMetrics", C.c_int, C.c_int)
gdi = C.WinDLL("gdi32", use_last_error=True)


def graphics(name, result, *arguments):
    function = getattr(gdi, name)
    function.restype, function.argtypes = result, arguments
    return function


get_pixel = graphics("GetPixel", W.DWORD, W.HDC, C.c_int, C.c_int)
compatible_dc = graphics("CreateCompatibleDC", W.HDC, W.HDC)
compatible_bitmap = graphics("CreateCompatibleBitmap", W.HBITMAP, W.HDC, C.c_int, C.c_int)
select_object = graphics("SelectObject", W.HANDLE, W.HDC, W.HANDLE)
delete_object = graphics("DeleteObject", W.BOOL, W.HANDLE)
delete_dc = graphics("DeleteDC", W.BOOL, W.HDC)
dwm = C.WinDLL("dwmapi")
set_attribute = dwm.DwmSetWindowAttribute
set_attribute.argtypes = (W.HWND, W.DWORD, C.c_void_p, W.DWORD)
set_attribute.restype = C.c_long


def rgb(colors):
    if 0xffffffff in colors:
        raise RuntimeError("GetPixel could not sample a verified fixture coordinate")
    return [[v & 255, (v >> 8) & 255, (v >> 16) & 255] for v in colors]


def samples(source, hit, points):
    def check():
        if foreground_window() != source or any(from_point(W.POINT(*p)) != hit for p in points):
            raise RuntimeError("A title sample no longer belongs to the test's game or frame")
    check()
    dc = get_dc(None)
    try:
        values = [get_pixel(dc, x, y) for x, y in points]
    finally:
        release_dc(None, dc)
    check()
    return rgb(values)


def wallpaper_samples(points):
    # Ask Windows to paint only the wallpaper into an empty bitmap. No desktop
    # pixels are copied. The selected fixture points lie on the primary screen.
    width, height = system_metric(0), system_metric(1)
    if any(not (0 <= x < width and 0 <= y < height) for x, y in points):
        raise ValueError("Wallpaper comparison requires the primary display")
    screen = get_dc(None)
    dc = compatible_dc(screen)
    bitmap = compatible_bitmap(screen, width, height)
    previous = select_object(dc, bitmap)
    try:
        if not dc or not bitmap or not previous or not paint_desktop(dc):
            raise RuntimeError("The system could not paint the wallpaper reference")
        return rgb([get_pixel(dc, x, y) for x, y in points])
    finally:
        select_object(dc, previous)
        delete_object(bitmap)
        delete_dc(dc)
        release_dc(None, screen)


def run(root, fixture, mode, has_menu, report):
    runtime = registered_location()
    game = ui = None
    source = home = 0
    log = root / "game.jsonl"
    cursor = scene["cursor_position"]()
    try:
        ui, home, worker, panel = start_player(runtime)
        width, height = (2048, 1376) if mode == "native" else (600, 450)
        args = [str(fixture), "--nvl", "--profile-caption", "VN title test " + uuid.uuid4().hex[:8],
                "--x", "220", "--y", "180", "--width", str(width), "--height", str(height),
                "--log", str(log), "--duration", "42"]
        if has_menu:
            args.append("--native-menu")
        game = psutil.Popen(args, cwd=root)
        source = wait_for(lambda: ready_event(log, game.pid), "authored frame fixture")["hwnd"]
        focus_fixture(game, source)
        marker = W.DWORD(0x00AF05D3)
        if set_attribute(source, 35, C.byref(marker), C.sizeof(marker)) < 0:
            raise RuntimeError("Windows 11 caption color is unavailable")
        time.sleep(0.10)
        frame, client = list(bounds(source)), list(pixel_client(source))
        style = [get_style(source, key) for key in (-16, -20)]
        menu = W.RECT()
        if has_menu and not get_item_rect(source, get_menu(source), 0, C.byref(menu)):
            raise RuntimeError("The fixture has no visible native menu command")
        y = (frame[1] + (menu.top if has_menu else client[1])) // 2
        points = [(client[0] + (client[2] - client[0]) * k // 32, y) for k in range(4, 29)]
        before = samples(source, source, points)
        if sum(max(abs(a - b) for a, b in zip(c, (211, 5, 175))) <= 12 for c in before) < 12:
            raise AssertionError("The real desktop did not show the fixture's distinctive system caption")
        report.update(source_frame=frame, source_client=client, points=points, before=before, source_styles=style)
        report["wallpaper"] = wallpaper_samples(points)
        start_foreground_fixture(ui, home, panel, game, source)
        reading = wait_for(lambda: presentation(worker, source, (1,)), "windowed reading")
        pointer = click_reading_picture(worker, source, reading, scene, report)
        view = get_property(pointer, "VN.PlayerView")
        if view != (3 if mode == "native" else 4):
            raise AssertionError(f"Expected {mode} placement, observed view {view}")
        def exposed_frame():
            hwnd = find_window(FRAME_CLASS, None)
            return hwnd if hwnd and is_visible(hwnd) and window_pid(hwnd) == worker.pid else None
        try:
            cover = wait_for(exposed_frame, "visible independent game frame", 3)
        except RuntimeError:
            existing = find_window(FRAME_CLASS, None)
            report.update(frame_hwnd=existing, frame_bounds=list(bounds(existing)) if existing else None,
                          title_hit=from_point(W.POINT(*points[0])), original_hwnd=source)
            raise
        # A visible HWND can precede its first compositor frame.
        dwm.DwmFlush()
        dwm.DwmFlush()
        after = samples(source, cover, points)
        restored_error = max(max(abs(c - d) for c, d in zip(a, b)) for a, b in zip(after, report["wallpaper"]))
        report.update(during=after, system_wallpaper_max_channel_error=restored_error, frame_surface=list(bounds(cover)))
        if sum(a != b for a, b in zip(before, after)) < 20:
            raise AssertionError("The system caption is still visible on the composited desktop")
        # An ordinary click where the OS close button used to be must never
        # cause the game to exit or lose focus.
        close_spot = W.POINT(client[2] - 28, y)
        scene["physical_mouse_sequence"](close_spot, source, cover, ((2, 0), (4, 0)))
        if has_menu:
            command = W.POINT((menu.left+menu.right)//2, (menu.top+menu.bottom)//2)
            if from_point(command) != source:
                raise AssertionError("The exposed title cover obscured a native menu")
            scene["physical_mouse_sequence"](command, source, None, ((2, 0), (4, 0)))
            wait_for(lambda: any(row.get("event") == "menu-command" for row in rows(log, game.pid)), "actual native menu command", 3)
        target = W.POINT(client[0] + 87, client[1] + 17)
        scene["physical_mouse_sequence"](target, source, None, ((2, 0), (4, 0)))
        clicked = wait_for(lambda: next((row for row in reversed(rows(log, game.pid)) if row.get("event") == "left-up"), None),
                           "native click near the top of the picture", 3)
        if (clicked["x"], clicked["y"]) != (87, 17):
            raise AssertionError(f"Native game received {clicked} at the wrong coordinate")
        report.update(native_menu_command=True if has_menu else None, native_click=[clicked["x"], clicked["y"]], hidden_close_blocked=True)
        close_window(ui, home)
        wait_for(lambda: not exposed_frame() and not is_visible(pointer), "independent surfaces removed", 4)
        focus_fixture(game, source)
        after_exit = samples(source, source, points)
        report.update(after_player_exit=after_exit, final_frame=list(bounds(source)), final_client=list(pixel_client(source)),
                      final_styles=[get_style(source, key) for key in (-16, -20)])
        if report["final_frame"] != frame or report["final_client"] != client or report["final_styles"] != style or after_exit != before:
            raise AssertionError("Game geometry, styles, or original title pixels changed after closing the player")
        report["status"] = "pass"
    finally:
        if game and game.is_running():
            if source:
                close_window(game, source)
            else:
                game.terminate()
                game.wait(4)
        if ui and ui.is_running() and home:
            close_window(ui, home)
        if "target" in locals() and scene["cursor_position"]() == (target.x, target.y):
            scene["set_cursor"](*cursor)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--view", choices=("native", "companion"), required=True)
    parser.add_argument("--plain", action="store_true", help="Exercise a normal game without a native menu row")
    args = parser.parse_args()
    set_thread_dpi(-4)
    root = Path(tempfile.mkdtemp(prefix=f"registered-title-{args.view}-", dir=PROJECT_ROOT / "work/fixtures"))
    report = {"status": "failed"}
    print(root, flush=True)
    try:
        run(root, artifact(PROJECT_ROOT / "work/fixtures/bin/VnEngineFixture.exe", "VnEngineFixture.exe"), args.view, not args.plain, report)
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        (root / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(report["status"], flush=True)
