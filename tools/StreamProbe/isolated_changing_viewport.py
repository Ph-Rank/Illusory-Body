"""Exercise native drawing children created and replaced after the player has already started."""
import ctypes as C
from ctypes import wintypes as W
import json
from pathlib import Path
import runpy
import subprocess
import tempfile
from threading import Event, Thread
import time
import uuid

import psutil
from PIL import Image

from fixture_input import absolute_game_pointer, input_surface_at, key_state, mouse_transition, picture_point, press_game_key
from fixture_touch import gesture, start_touch
from isolated_player_probe import close_window, from_point, get_dlg, message, presentation, registered_location, start_foreground_fixture, start_player
from isolated_title_probe import get_dc, get_pixel, release_dc, rgb, set_attribute
from run_fixture import PROJECT_ROOT, foreground_window, get_property, output_geometry, ready_event, set_thread_dpi, wait_for
from uu_aligned_probe import bounds, native_cursor, pixel_client, rows


def check_replacement(source, output, trace, pid, client, frame, report):
    first = get_dlg(source, 701)
    if not first or not get_property(output, "VN.ProjectedInput"):
        raise RuntimeError("Missing verified projected picture or original drawing HWND")
    area = pixel_client(first)
    picture = output_geometry(output)
    size = (area[2] - area[0], area[3] - area[1])
    expected = (size[0] // 3, size[1] // 3)
    point = picture_point(expected, size, picture)
    caption_y = (frame[1] + client[1]) // 2
    spots = [(client[0] + i * (client[2] - client[0]) // 32, caption_y) for i in range(4, 29)]
    spots = [spot for spot in spots if from_point(W.POINT(*spot)) == output]
    palette = {}
    dc = get_dc(None)
    try:
        for spot in spots:
            color = tuple(rgb([get_pixel(dc,*spot)])[0])
            if max(abs(a-b) for a,b in zip(color,(32,94,116))) <= 3:
                palette[spot] = color
    finally:
        release_dc(None, dc)
    if not palette:
        raise RuntimeError("Could not identify a solid game pixel over the marked original title")
    spot, reference = next(iter(palette.items()))
    stop = Event()
    seen = []
    error = []
    def watch():
        set_thread_dpi(-4)
        screen = get_dc(None)
        try:
            while not stop.is_set():
                hit = input_surface_at(source,output,*spot)
                if not hit:
                    if foreground_window() != source or from_point(W.POINT(*spot)) != source:
                        raise RuntimeError("The marked title pixel is no longer owned by the fixture or player")
                    hit = source
                color = tuple(rgb([get_pixel(screen,*spot)])[0])
                seen.append((hit,color))
                stop.wait(.003)
        except Exception as failure:
            error.append(str(failure))
        finally:
            release_dc(None,screen)
    witness = Thread(target=watch, daemon=True)
    original_cursor = native_cursor()
    held = False
    witness.start()
    def contact(down):
        nonlocal held
        if down:
            absolute_game_pointer(source,*point,surface=output,flags=2)
        else:
            if foreground_window()!=source or native_cursor()!=list(point) or key_state(1)>=0:
                raise RuntimeError("The verified fixture no longer owns the stationary physical press")
            # A replacement can momentarily hide the picture. Release the
            # original desktop press without sending another absolute move.
            mouse_transition(4)
        held = down
    def clicks_since(index):
        return [row for row in rows(trace,pid)[index:] if row["event"] in ("drawing-down","drawing-up")]
    try:
        for replace in (False,True):
            index = len(rows(trace,pid))
            contact(True)
            if replace:
                # The game itself replaces its child with identical bounds,
                # control ID and class while the player still holds the mouse.
                message(source,0x0100,0x78,1)
                second = wait_for(lambda: (v if (v := get_dlg(source,701)) and v != first else None), "replacement drawing window", 1)
                if pixel_client(second) != area:
                    raise AssertionError("The replacement did not preserve exact geometry")
            time.sleep(.045)
            contact(False)
            if replace:
                time.sleep(.22)
                if clicks_since(index):
                    raise AssertionError("A gesture begun on a destroyed drawing child reached its replacement")
            else:
                wait_for(lambda: len(clicks_since(index)) == 2,"first native child click",2)
                wait_for(lambda: native_cursor() == list(point) and from_point(W.POINT(*point)) == output,"picture pointer restored",1)
        index = len(rows(trace,pid))
        contact(True)
        time.sleep(.04)
        contact(False)
        wait_for(lambda: len(clicks_since(index)) == 2, "fresh click on replacement drawing window", 2)
        received = clicks_since(index)
        if any(row['child'] != second or [row[f] for f in ('x','y','polled_x','polled_y')] != list(expected)*2 for row in received):
            raise AssertionError("The fresh native click missed the replacement drawing area")
        wait_for(lambda: native_cursor() == list(point) and from_point(W.POINT(*point)) == output,"restored picture after replacement", 1)
        start_touch()
        third = 0
        def replace_during_touch():
            nonlocal third
            message(source,0x0100,0x78,1)
            third=wait_for(lambda: (h if (h:=get_dlg(source,701)) and h!=second else None),
                           "the drawing window replaced under a resting finger",1)
            if pixel_client(third)!=area: raise AssertionError("Touch replacement changed the image size")
            # The player polls this same-size hierarchy every 100 ms. Let it
            # adopt the new HWND while the real contact is still held down.
            time.sleep(.19)
        index=len(rows(trace,pid))
        gesture(source,output,[[point]],after_down=replace_during_touch)
        time.sleep(.2)
        stale=clicks_since(index)
        report["touch_replacement"]=dict(pressed_child=second,released_child=third,stale_events=stale)
        if stale: raise AssertionError("A finger held on the old game screen selected its replacement")
        index=len(rows(trace,pid))
        gesture(source,output,[[point]])
        fresh=wait_for(lambda: (hits if len(hits:=clicks_since(index))==2 else None),"new tap on the replacement canvas",2)
        report["touch_replacement"]['fresh']=fresh
        if any(r['child']!=third or [r[k] for k in ('x','y','polled_x','polled_y')]!=list(expected)*2 for r in fresh):
            raise AssertionError("Fresh touch did not reach the new drawing window at the selected position")
    finally:
        if held and foreground_window() == source: mouse_transition(4)
        stop.set()
        witness.join(1)
        if native_cursor() == list(point):
            C.windll.user32.SetCursorPos(*original_cursor)
    guard_samples = [color for hit,color in seen if hit not in (source,output)]
    colors = sorted(set(color for _,color in seen))
    report["input_replacement"] = dict(old=first,new=second,stale_clicks=0,fresh_click=received,
        title_pixel=spot,reference=reference,colors=colors,samples=len(seen),samples_during_native_input=len(guard_samples))
    if error or not guard_samples or any(max(abs(a-b) for a,b in zip(color,reference)) > 3 for color in colors):
        raise AssertionError(f"The projected picture changed during native input at {spot}: {colors}, guard {len(guard_samples)}, {error}")


def exercise(root, report):
    runtime = registered_location()
    ui, home, worker, panel = start_player(runtime)
    fixture = PROJECT_ROOT / "work/fixtures/bin/VnEngineFixture.exe"
    sampler = PROJECT_ROOT / "artifacts/stream-probe/OutputCapture.exe"
    property_rect = runpy.run_path(str(PROJECT_ROOT / "tools/fixtures/test-capture.py"))["property_rect"]
    trace = root / "game.jsonl"
    game = None
    source = 0
    try:
        game = psutil.Popen([str(fixture), "--profile-caption", "VN Drawing Areas " + uuid.uuid4().hex[:8],
                             "--changing-viewport", "--width", "640", "--height", "480", "--log", str(trace)], cwd=root)
        source = wait_for(lambda: ready_event(trace, game.pid), "original game", 7)["hwnd"]
        client, frame = list(pixel_client(source)), list(bounds(source))
        accent = W.DWORD(0x00FA10E8)
        if set_attribute(source,35,C.byref(accent),C.sizeof(accent)) < 0:
            raise RuntimeError("Could not mark the original fixture title")
        report.update(runtime=str(runtime), source=source, original_client=client, stages=[])
        start_foreground_fixture(ui, home, panel, game, source)
        for index, stage in enumerate((0, 1, 2, 3, 4, 0)):
            if index:
                previous = len(rows(trace, game.pid))
                press_game_key(source, 0x77)
                wait_for(lambda: any(r.get("stage") == stage for r in rows(trace, game.pid)[previous:]), "next native layout", 2)
            expected = client.copy()
            if stage in (1, 4):
                expected[1] += 48 if stage == 1 else 24

            def settled():
                output = presentation(worker, source, (1,))
                return output if output and list(property_rect(output, "Src")) == expected else None

            output = wait_for(settled, f"game content after layout {stage}", 5)
            folder = root / f"{index}-layout-{stage}"
            folder.mkdir()
            result = json.loads(subprocess.check_output([str(sampler), str(output), str(runtime / "VnUpscaler.exe"),
                                                        str(fixture), "--save-fixture"], cwd=folder, timeout=8,
                                                       creationflags=subprocess.CREATE_NO_WINDOW))
            with Image.open(folder / "scene.bmp") as scene:
                rgb = scene.convert("RGB")
                width, height = rgb.size
                top = rgb.getpixel((int(width * 0.18), int(height * 0.035)))
                bottom = rgb.getpixel((int(width * 0.18), int(height * 0.955)))
            expected_top = (32, 94, 116) if stage in (1, 4) else (146, 87, 43)
            def near(pixel, color):
                return max(abs(a - b) for a, b in zip(pixel, color)) <= 5
            report["stages"].append({"stage": stage, "captured": expected, "top": top, "bottom": bottom,
                                     "sample_hash": result["sample_hash"]})
            if not near(top, expected_top) or (stage in (0, 2) and not near(bottom, (48, 112, 76))):
                raise AssertionError(f"A title strip or controls were clipped in layout {stage}")
            if list(pixel_client(source)) != client or list(bounds(source)) != frame:
                raise AssertionError("The source layout or placement changed")
            if stage == 1:
                check_replacement(source,output,trace,game.pid,client,frame,report)
    finally:
        try:
            if game and game.is_running():
                if source: close_window(game, source)
                else: game.terminate()
        finally:
            if ui.is_running(): close_window(ui, home)


if __name__ == "__main__":
    set_thread_dpi(-4)
    folder = Path(tempfile.mkdtemp(prefix="registered-changing-viewport-", dir=PROJECT_ROOT / "work/fixtures"))
    result = {"status": "failed"}
    print(folder, flush=True)
    try:
        exercise(folder, result)
        result["status"] = "pass"
    except Exception as error:
        result["error"] = f"{type(error).__name__}: {error}"
        print(result["error"], flush=True)
    (folder / "result.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    raise SystemExit(int(result["status"] != "pass"))
