"""Record the whole visible cursor trajectory after input in an enlarged original fixture."""
import argparse
import ctypes as C
from ctypes import wintypes as W
from functools import lru_cache
import json
import math
from pathlib import Path
import tempfile
import time
import uuid

import psutil
import numpy as np

from fixture_input import HardwareInput, InputData, MouseInput, absolute_game_pointer, input_surface_at, mouse_transition, picture_point, send_input
from isolated_player_probe import close_window, focus_fixture, message, presentation, registered_location, start_foreground_fixture, start_player
from isolated_projected_probe import CursorInfo, bitmap_bits, read_cursor
from isolated_title_probe import compatible_bitmap, compatible_dc, delete_dc, delete_object, get_dc, graphics, release_dc, select_object
from run_fixture import PROJECT_ROOT, bind, foreground_window, get_property, get_window_rect, is_visible, output_geometry, ready_event, set_thread_dpi, wait_for, window_pid
from uu_aligned_probe import native_cursor, pixel_client, rows


@lru_cache(maxsize=32)
def cursor_has_ink(cursor):
    if not cursor:
        return False
    # Test the cursor Windows actually reports against black and white.
    # This also detects legacy monochrome AND/XOR and fully transparent cursors.
    draw=bind("DrawIconEx",W.BOOL,W.HDC,C.c_int,C.c_int,W.HICON,C.c_int,C.c_int,W.UINT,W.HBRUSH,W.UINT)
    fill=graphics("PatBlt",W.BOOL,W.HDC,C.c_int,C.c_int,C.c_int,C.c_int,W.DWORD)
    screen=get_dc(None)
    dc=compatible_dc(screen)
    bitmap=compatible_bitmap(screen,96,96)
    old=select_object(dc,bitmap)
    try:
        before=C.create_string_buffer(96*96*4)
        after=C.create_string_buffer(len(before))
        for operation in (0x00000042,0x00ff0062):
            if (not fill(dc,0,0,96,96,operation) or bitmap_bits(bitmap,len(before),before)!=len(before) or
                not draw(dc,0,0,cursor,96,96,0,None,3) or bitmap_bits(bitmap,len(after),after)!=len(after)):
                raise RuntimeError("Could not read the Windows cursor bitmap")
            a=np.frombuffer(before.raw,dtype=np.uint8).reshape(-1,4)
            b=np.frombuffer(after.raw,dtype=np.uint8).reshape(-1,4)
            if np.any(a[:,:3]!=b[:,:3]):
                return True
        return False
    finally:
        select_object(dc,old)
        delete_object(bitmap)
        delete_dc(dc)
        release_dc(None,screen)


def visible_cursor(state):
    return bool(state.flags&1 and not state.flags&2 and cursor_has_ink(state.cursor))


def pointer_image(output, point):
    window = get_property(output, "VN.DisplayCursor")
    if not window or window_pid(window) != window_pid(output) or not is_visible(window):
        return False
    if window == output:
        return tuple(C.c_ssize_t(get_property(output, "VN.DisplayCursor" + axis) or 0).value for axis in ("X", "Y")) == tuple(point)
    rect = W.RECT()
    return bool(get_window_rect(window, C.byref(rect)) and
                rect.left <= point[0] < rect.right and rect.top <= point[1] < rect.bottom)


def composition_pointer_position(output):
    if get_property(output, "VN.DisplayCursor") != output or not is_visible(output):
        return None
    return tuple(C.c_ssize_t(get_property(output, "VN.DisplayCursor" + axis) or 0).value for axis in ("X", "Y"))


def image_pixels(source, output, at, shape=None):
    """Copy a small owned picture region, optionally drawing Windows' reference arrow."""
    bitblt=graphics("BitBlt", W.BOOL,W.HDC,C.c_int,C.c_int,C.c_int,C.c_int,W.HDC,C.c_int,C.c_int,W.DWORD)
    draw=bind("DrawIconEx",W.BOOL,W.HDC,C.c_int,C.c_int,W.HICON,C.c_int,C.c_int,W.UINT,W.HBRUSH,W.UINT)
    left,top=at[0]-6,at[1]-6
    if (foreground_window()!=source or
        not all(input_surface_at(source,output,x,y) for x in (left,left+69) for y in (top,top+69))):
        raise RuntimeError("Cursor sample falls outside the owned game picture")
    screen=get_dc(None)
    dc=compatible_dc(screen)
    bitmap=compatible_bitmap(screen,70,70)
    old=select_object(dc,bitmap)
    try:
        if not bitblt(dc,0,0,70,70,screen,left,top,0x40CC0020):
            raise C.WinError(C.get_last_error())
        if shape and not draw(dc,6,6,shape,0,0,0,None,3):
            raise C.WinError(C.get_last_error())
        data=C.create_string_buffer(70*70*4)
        if bitmap_bits(bitmap,len(data),data)!=len(data):
            raise RuntimeError("Desktop bitmap is not 32-bit")
        return np.frombuffer(data.raw,dtype=np.uint8).reshape(70,70,4)[:,:,:3].astype(np.int16)
    finally:
        select_object(dc,old)
        delete_object(bitmap)
        delete_dc(dc)
        release_dc(None,screen)


def compare_pointer_pixels(source, output, picture, size):
    load_arrow=bind("LoadCursorW",W.HANDLE,W.HINSTANCE,C.c_void_p)
    arrow=load_arrow(None,32512)
    attempts=[]
    for gx,gy in ((.45,.44),(.63,.60),(.79,.39)):
        at=picture_point((int((size[0]-1)*gx),int((size[1]-1)*gy)),size,picture)
        before=image_pixels(source,output,at)
        reference=image_pixels(source,output,at,arrow)
        mask=np.max(np.abs(reference-before),axis=2)>28
        if mask.sum()<40: raise AssertionError("No reference cursor ink on the authored picture")
        absolute_game_pointer(source,*at,surface=output)
        until=time.perf_counter()+.45
        while time.perf_counter()<until:
            state=CursorInfo(size=C.sizeof(CursorInfo))
            if not read_cursor(C.byref(state)): raise C.WinError(C.get_last_error())
            if (not visible_cursor(state) and (state.point.x,state.point.y)!=at and pointer_image(output,at)):
                # The compositor may still be presenting the previous frame.
                actual=image_pixels(source,output,at)
                good=np.max(np.abs(actual-reference),axis=2)<20
                score=float(good[mask].mean())
                attempts.append(round(score,4))
                if score>=.90:
                    return dict(reference_ink_pixels=int(mask.sum()),matching_fraction=score,attempts=attempts)
            time.sleep(.002)
        time.sleep(.15)
    return dict(matching_fraction=max(attempts,default=0),attempts=attempts)


def trace(source, output, point, action):
    samples = []
    button_up = None
    if action.startswith("stationary-"):
        if native_cursor() != list(point) or not input_surface_at(source, output, *point):
            raise RuntimeError("Stationary input would land outside the owned test target")
        if action == "stationary-wheel":
            mouse_transition(0x800, 120)
        else:
            down = 8 if action == "stationary-right" else 2
            mouse_transition(down)
            button_up = down << 1
    else:
        absolute_game_pointer(source, *point, surface=output, flags=2 if action == "click" else 0)
        if action == "click":
            button_up = 4
    start = time.perf_counter()
    try:
        while True:
            elapsed = time.perf_counter() - start
            if foreground_window() != source:
                raise RuntimeError("The authored scene lost focus during pointer sampling")
            state = CursorInfo(size=C.sizeof(CursorInfo))
            if not read_cursor(C.byref(state)):
                raise C.WinError(C.get_last_error())
            position = [state.point.x, state.point.y]
            flags = int(state.flags)
            visible = visible_cursor(state)
            image = pointer_image(output, point)
            if not samples or (position, flags, image, visible) != (samples[-1]["point"], samples[-1]["flags"], samples[-1]["image"], samples[-1]["visible"]):
                samples.append(dict(ms=round(elapsed*1000, 2), point=position, flags=flags, image=image, visible=visible))
            if button_up and elapsed >= .038:
                mouse_transition(button_up)
                button_up = None
            if elapsed >= .55:
                break
            time.sleep(.001)
    finally:
        if button_up:
            mouse_transition(button_up)
    distances = [math.dist(s["point"], point) for s in samples]
    durations = [b["ms"] - a["ms"] for a, b in zip(samples, samples[1:] + [dict(ms=elapsed*1000)])]
    visible = [s["visible"] for s in samples]
    return dict(action=action, requested=point, samples=samples, physical_excursion_px=round(max(distances), 1),
                visible_excursion_px=round(max((d for d, v in zip(distances, visible) if v), default=0), 1),
                visible_off_target_ms=round(sum(t for t,d,v in zip(durations, distances, visible) if v and d>0), 2),
                hidden_ms=round(sum(t for t,v in zip(durations,visible) if not v), 2),
                missing_display_pointer_ms=round(sum(t for t,v,s in zip(durations,visible,samples) if not v and not s["image"]), 2))


def relative_path(source, output, start, schedule, native=None):
    if not input_surface_at(source,output,*start):
        raise RuntimeError("Relative input would start outside the authored picture")
    absolute_game_pointer(source,*start,surface=output)
    begin=time.perf_counter()
    index=0
    trail=[]
    origin=None if native else 0
    visible=[]
    while True:
        elapsed=time.perf_counter()-begin
        if foreground_window()!=source:
            raise RuntimeError("The authored fixture lost focus during relative movements")
        state=CursorInfo(size=C.sizeof(CursorInfo))
        if not read_cursor(C.byref(state)):
            raise C.WinError(C.get_last_error())
        physical=[state.point.x,state.point.y]
        if native and origin is None and physical==list(native):
            origin=elapsed*1000
        if origin is not None and index<len(schedule) and elapsed*1000-origin>=schedule[index]:
            event=HardwareInput(0,InputData(mouse=MouseInput(dx=4,dy=0,flags=0x2001)))
            if send_input(1,C.byref(event),C.sizeof(event))!=1: raise C.WinError(C.get_last_error())
            index+=1
        now=native_cursor()
        if not trail or trail[-1][1:]!=now:
            trail.append([round(elapsed*1000,1),*now])
        if visible_cursor(state) and (not visible or visible[-1][1:]!=physical):
            visible.append([round(elapsed*1000,1),*physical])
        if elapsed>=.65: break
        time.sleep(.001)
    return dict(start=start,end=trail[-1][1:],trail=trail,visible=visible,injected=index,first_input_after_ms=origin)


def change_absolute_target(source, output, client, picture, size):
    native=(client[0]+220,client[1]+180)
    start=picture_point((220,180),size,picture)
    absolute_game_pointer(source,*start,surface=output)
    limit=time.perf_counter()+.6
    while native_cursor()!=list(native):
        if foreground_window()!=source or time.perf_counter()>limit:
            raise RuntimeError("The authored native hover was not observed")
        time.sleep(.001)
    target=(native[0]+6,native[1])
    observed=[]
    prior=None
    begin=time.perf_counter()
    absolute_game_pointer(source,*target,surface=output)
    while time.perf_counter()-begin < .35:
        if foreground_window()!=source:
            raise RuntimeError("The authored game lost focus during the absolute continuation")
        state=CursorInfo(size=C.sizeof(CursorInfo))
        if not read_cursor(C.byref(state)):
            raise C.WinError(C.get_last_error())
        hardware=(state.point.x,state.point.y) if visible_cursor(state) else None
        composition=composition_pointer_position(output)
        positions=(hardware,composition)
        if positions!=prior:
            observed.append({"ms":round(1000*(time.perf_counter()-begin),2), "system":hardware,"composed":composition})
            prior=positions
        time.sleep(.001)
    actual=native_cursor()
    incorrect=[row for row in observed if any(pos and min(math.dist(pos,start),math.dist(pos,target))>1
                                               for pos in (row["system"],row["composed"]))]
    return dict(start=start,requested=target,arrived=actual,error_px=round(math.dist(target,actual),1),
                visible_path=observed,unexpected_visible_points=incorrect)


def stop_during_hover(source, output, worker, panel, client, picture, size, new_move):
    xy = (150, 115)
    native = [client[0] + xy[0], client[1] + xy[1]]
    displayed = picture_point(xy, size, picture)
    absolute_game_pointer(source, *displayed, surface=output)
    deadline = time.perf_counter() + 1
    saw_handoff = False
    while time.perf_counter() < deadline:
        if foreground_window() != source:
            raise RuntimeError("The authored game lost focus before stopping")
        cursor = CursorInfo(size=C.sizeof(CursorInfo))
        if not read_cursor(C.byref(cursor)):
            raise C.WinError(C.get_last_error())
        if [cursor.point.x, cursor.point.y] == native and cursor.flags & 2:
            saw_handoff = True
            break
        time.sleep(.001)
    expected = displayed
    if new_move:
        expected = (displayed[0] + 92, displayed[1] - 36)
        absolute_game_pointer(source, *expected, surface=output)
    message(panel, 0x0312, 201, (0x79 << 16) | 5)
    wait_for(lambda: not presentation(worker, source, (1,)), "stop enlarged game")
    time.sleep(.12)
    return dict(displayed=displayed, native=native, expected=expected, after=native_cursor(),
                saw_hidden_handoff=saw_handoff, game_focused=foreground_window() == source)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--relative",action="store_true")
    parser.add_argument("--pixels",action="store_true",help="Compare the composed pointer with the Windows cursor bitmap")
    parser.add_argument("--absolute",action="store_true",help="Move an absolute pointer near a live native handoff")
    parser.add_argument("--strict-absolute",action="store_true",help="Reject an intermediate visible point in the absolute continuation")
    parser.add_argument("--stop-during-hover", choices=("stationary", "new-move"),
                        help="Close the enlarged picture between the native hover and its return")
    parser.add_argument("--record-only",action="store_true",help="Collect an older build's failures without requiring a pass")
    args = parser.parse_args()
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="cursor-motion-", dir=PROJECT_ROOT / "work/fixtures"))
    root.mkdir(parents=True, exist_ok=True)
    set_thread_dpi(-4)
    runtime = registered_location()
    fixture = PROJECT_ROOT / "work/fixtures/bin/VnEngineFixture.exe"
    original = native_cursor()
    set_cursor = bind("SetCursorPos", W.BOOL, C.c_int, C.c_int)
    log = root / "game.jsonl"
    home = source = 0
    ui = game = None
    report = {"runtime": str(runtime), "traces": []}
    last = None
    try:
        ui, home, worker, panel = start_player(runtime)
        game = psutil.Popen([str(fixture), "--x", "750", "--y", "570", "--width", "600", "--height", "380",
                             "--log", str(log), "--poll-cursor", "--log-move", "--capture-drag",
                             "--profile-caption", "VN Motion " + uuid.uuid4().hex[:8]], cwd=root)
        ready = wait_for(lambda: ready_event(log, game.pid), "original fixture")
        source = ready["hwnd"]
        focus_fixture(game, source)
        client = list(pixel_client(source))
        times=[80, 95, 108, 122, 139, 154, 180, 200]
        if args.relative:
            start=(client[0]+90,client[1]+100)
            report['unscaled_relative']=relative_path(source,None,start,times)
        start_foreground_fixture(ui, home, panel, game, source)
        output = wait_for(lambda: presentation(worker, source, (1,)), "registered enlarged picture", 8)
        picture = output_geometry(output)
        size = [client[2]-client[0], client[3]-client[1]]
        if picture[2]-picture[0] <= size[0]:
            raise AssertionError("Expected actual enlargement")
        report.update(client=client, picture=picture)
        if args.pixels:
            report["pointer_pixels"]=compare_pointer_pixels(source,output,picture,size)
            time.sleep(.4)
        for action, fractions in [("hover", (.15,.22)), ("hover", (.82,.72)), ("hover", (.27,.72)),
                                  ("click", (.82,.25)), ("click", (.18,.73))]:
            xy = tuple(round(k*(s-1)) for k,s in zip(fractions,size))
            last = picture_point(xy, size, picture)
            mark = len(rows(log, game.pid))
            result = trace(source, output, last, action)
            result["expected_game"] = xy
            result["game"] = [{k: e[k] for k in ("event","x","y","polled_x","polled_y") if k in e}
                              for e in rows(log,game.pid)[mark:] if e["event"] in ("mouse-move","left-down","left-up")]
            report["traces"].append(result)
        report["geometry_preserved"] = list(pixel_client(source)) == client and output_geometry(output) == picture
        if args.relative:
            at=picture_point((90,100),size,picture)
            report['scaled_relative']=relative_path(source,output,at,times)
            base=report['unscaled_relative']
            expected=[v+end-start for v,end,start in zip(at,base['end'],base['start'])]
            report['relative_endpoint_error_px']=round(math.dist(report['scaled_relative']['end'],expected),1)
            report['relative_visible_path_error_px']=round(max((math.hypot(max(at[0]-x,0,x-expected[0]),y-at[1])
                                                                for _,x,y in report['scaled_relative']['visible']),default=0),1)
            origin_at=picture_point((170,125),size,picture)
            native_at=(client[0]+170,client[1]+125)
            stream=[t-times[0] for t in times]
            interrupted=relative_path(source,output,origin_at,stream,native_at)
            end=[v+finish-start for v,finish,start in zip(origin_at,base['end'],base['start'])]
            interrupted['endpoint_error_px']=round(math.dist(interrupted['end'],end),1)
            interrupted['visible_path_error_px']=round(max((math.hypot(max(origin_at[0]-x,0,x-end[0]), y-origin_at[1])
                                                               for _,x,y in interrupted['visible']), default=0),1)
            report['interrupted_relative']=interrupted
            last=interrupted['end']
        if args.absolute or args.strict_absolute:
            report["absolute_during_handoff"]=change_absolute_target(source,output,client,picture,size)
            last=report["absolute_during_handoff"]["arrived"]
        if args.stop_during_hover:
            stopped = stop_during_hover(source, output, worker, panel, client, picture, size,
                                        args.stop_during_hover == "new-move")
            report["stop_during_hover"] = stopped
            last = stopped["expected"]
        issues=[]
        if args.stop_during_hover and (stopped["after"] != list(stopped["expected"]) or not stopped["game_focused"]):
            issues.append("Stopping scaling moved the pointer away from the last user position")
        if args.pixels and report["pointer_pixels"]["matching_fraction"]<.90:
            issues.append("The actual displayed pointer did not match the reference cursor pixels")
        if (args.absolute or args.strict_absolute) and report["absolute_during_handoff"]["error_px"]>1:
            issues.append("A new absolute destination was mistaken for relative movement")
        if args.strict_absolute and report["absolute_during_handoff"]["unexpected_visible_points"]:
            issues.append("The visible pointer visited a different position during an absolute move")
        for r in report["traces"]:
            expected=list(r["expected_game"])
            required=["mouse-move"] if r["action"]=="hover" else ["left-down","left-up"]
            if any(not any(e["event"]==kind and [e.get("x"),e.get("y"),e.get("polled_x"),e.get("polled_y")]==expected*2
                           for e in r["game"]) for kind in required):
                issues.append(f'{r["action"]} at {expected} missed the original game')
            if (r["visible_excursion_px"]>0 or r["missing_display_pointer_ms"]>2 or
                not r["samples"][-1]["visible"] or r["samples"][-1]["point"]!=list(r["requested"])):
                issues.append(f'{r["action"]} at {expected} lost its visible pointer')
        if not report["geometry_preserved"]:
            issues.append("Source or presentation moved")
        if args.relative and (report["relative_endpoint_error_px"]>2 or report["relative_visible_path_error_px"]>2 or
                              interrupted["injected"]!=len(stream) or
                              interrupted["endpoint_error_px"]>2 or interrupted["visible_path_error_px"]>2):
            issues.append("Continuous relative movement departed from the unscaled reference")
        report["issues"]=issues
    finally:
        if last and foreground_window() == source and native_cursor() == list(last):
            set_cursor(*original)
        if game and source:
            close_window(game, source)
        if ui and home:
            close_window(ui, home)
        dest = root / "motion.json"
        dest.write_text(json.dumps(report, indent=2), encoding="utf-8")
        print(dest)
    for record in report["traces"]:
        print(record["action"], record["requested"], record["visible_excursion_px"], record["visible_off_target_ms"])
    if report["issues"] and not args.record_only:
        raise SystemExit("; ".join(report["issues"]))


if __name__ == "__main__":
    main()
