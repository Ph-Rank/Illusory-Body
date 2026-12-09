"""Check real player input against an authored game which polls the Windows cursor."""
import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
from itertools import groupby
import os
from pathlib import Path
import tempfile
import time
import uuid

import psutil

from fixture_input import absolute_game_pointer, key_state, mouse_transition, picture_point
from isolated_player_probe import (FAMILY, close_window, focus_fixture, from_point, presentation, registered_location,
                                   start_foreground_fixture, start_player)
from isolated_title_probe import delete_object, graphics, samples, set_attribute
from player_permissions import check_permissions
from run_fixture import PROJECT_ROOT, bind, foreground_window, get_property, output_geometry, ready_event, set_thread_dpi, wait_for
from uu_aligned_probe import bounds, get_style, native_cursor, pixel_client, rows


class CursorInfo(C.Structure):
    _fields_ = [("size",W.DWORD),("flags",W.DWORD),("cursor",W.HANDLE),("point",W.POINT)]


class IconInfo(C.Structure):
    _fields_ = [("icon",W.BOOL),("x",W.DWORD),("y",W.DWORD),("mask",W.HBITMAP),("color",W.HBITMAP)]


read_cursor = bind("GetCursorInfo",W.BOOL,C.POINTER(CursorInfo))
read_icon = bind("GetIconInfo",W.BOOL,W.HANDLE,C.POINTER(IconInfo))
bitmap_bits = graphics("GetBitmapBits",W.LONG,W.HBITMAP,W.LONG,C.c_void_p)


def cursor_signature(source, surface, point):
    if foreground_window()!=source or from_point(W.POINT(*point))!=surface: return None
    state = CursorInfo(size=C.sizeof(CursorInfo))
    if not read_cursor(C.byref(state)) or [state.point.x,state.point.y]!=list(point): return None
    if not state.flags & 1 or not state.cursor: return {"visible":False}
    icon=IconInfo()
    if not read_icon(state.cursor,C.byref(icon)): return None
    try:
        digests=[]
        for bitmap in (icon.mask,icon.color):
            if not bitmap: continue
            size=bitmap_bits(bitmap,0,None)
            if not 0<size<=512*512*4: raise AssertionError("Unexpected fixture cursor bitmap size")
            contents=C.create_string_buffer(size)
            if bitmap_bits(bitmap,size,contents)!=size: raise AssertionError("Could not compare the actual cursor shape")
            digests.append(hashlib.sha256(contents.raw).hexdigest())
        return dict(visible=True,hotspot=[icon.x,icon.y],bitmaps=digests)
    finally:
        if icon.mask: delete_object(icon.mask)
        if icon.color: delete_object(icon.color)


def run(root, report, permissions, interleaved, cursor_shapes, legacy_dpi, border, multi_position_scroll=False):
    runtime = registered_location()
    fixture = PROJECT_ROOT / "work/fixtures/bin/VnEngineFixture.exe"
    events = root / "game.jsonl"
    placement = root / "placement.txt"
    ui, home, worker, panel = start_player(runtime)
    game, source = None, 0
    original_cursor = native_cursor()
    last_cursor = None
    release = None
    try:
        origin = ("200","140") if legacy_dpi else ("750","570")
        game = psutil.Popen([str(fixture), "--x", origin[0], "--y", origin[1], "--width", "600", "--height", "380",
                             *(["--legacy-dpi"] if legacy_dpi else []),
                             "--remember-window", str(placement), "--log", str(events), "--log-move", "--poll-cursor",
                             "--capture-drag", *(["--cursor-targets"] if cursor_shapes else []),
                             "--profile-caption", "VN Pointer " + uuid.uuid4().hex[:8]], cwd=root)
        ready = wait_for(lambda: ready_event(events, game.pid), "authored game window")
        source = ready["hwnd"]
        focus_fixture(game, source)
        client = list(pixel_client(source))
        frame = list(bounds(source))
        style = [get_style(source, index) for index in (-16, -20)]
        physical = (client[2] - client[0],client[3] - client[1])
        width,height = ready['width'],ready['height']
        if legacy_dpi and (not ready['legacy_dpi'] or ready['dpi'] != 96 or
                           list(client) != [ready['physical_'+field] for field in ('left','top','right','bottom')]):
            raise AssertionError("The legacy game did not independently confirm the physical and logical client")
        def native_offset(x,y):
            return (round(x*physical[0]/width), round(y*physical[1]/height))
        report.update(game_dpi=ready['dpi'],logical_size=[width,height],physical_size=physical)
        report.update(runtime=str(runtime), client=client, frame=frame, style=style, actions=[])
        shape_targets=[(width*k//5,height//3) for k in (1,2,4)]
        if cursor_shapes:
            originals=[]
            for x,y in shape_targets:
                offset=native_offset(x,y)
                at=(client[0]+offset[0],client[1]+offset[1])
                absolute_game_pointer(source,*at)
                last_cursor=list(at)
                time.sleep(.07)
                originals.append(wait_for(lambda: cursor_signature(source,source,at),"original cursor",1))
            report['cursor_source']=originals
            if not originals[0]['visible'] or originals[1]['visible'] or originals[2].get('hotspot')!=[3,9]:
                raise AssertionError("Missing original hand, hidden or asymmetric game cursor")
        if permissions:
            local = Path(os.environ["LOCALAPPDATA"])
            report["permissions"] = check_permissions(ui.pid, runtime, root, local / "Packages" / FAMILY / "LocalState",
                                                       local / "VNUpscaler", game)
            if report["permissions"]["status"] != "pass":
                raise AssertionError("Player token access, fixture contents or volume formats differed from the expected controls")
        accent = W.DWORD(0x00FA10E8)
        if set_attribute(source, 35, C.byref(accent), C.sizeof(accent)) != 0:
            raise RuntimeError("Could not mark the original test caption")
        title_points = [(client[0] + physical[0] * x // 30, (frame[1] + client[1]) // 2 + y)
                        for y in (-2, -1, 0, 1, 2) for x in (12, 13, 14, 15, 16)]
        time.sleep(.1)
        report["caption_before"] = samples(source, source, title_points)
        start_foreground_fixture(ui, home, panel, game, source)
        output = wait_for(lambda: presentation(worker, source, (1,)), "registered windowed picture", 8)
        picture = output_geometry(output)
        report.update(output=output, picture=picture)
        wait_for(lambda: get_property(output, "VN.ProjectedInput"), "Windows-brokered player input", 2)
        report["projected"] = True
        if not report["projected"] or picture[2] - picture[0] <= physical[0]:
            raise AssertionError("The registered picture must be enlarged with the OS pointer path available")
        report["caption_covered"] = samples(source, output, title_points)
        if any(c == [232, 16, 250] for c in report["caption_covered"]) or [232, 16, 250] not in report["caption_before"]:
            raise AssertionError("The marked Windows title remains visible, or its baseline is missing")

        def stable():
            if (foreground_window() != source or presentation(worker, source, (1,)) != output or output_geometry(output) != picture
                    or list(pixel_client(source)) != client or list(bounds(source)) != frame
                    or [get_style(source, index) for index in (-16, -20)] != style):
                raise AssertionError("The enlarged picture, source placement, focus or window style changed")

        def send(pt, flags=0, data=0):
            nonlocal last_cursor
            stable()
            last_cursor = list(pt)
            absolute_game_pointer(source, *pt, surface=output, flags=flags, data=data)

        def await_action(start, kind, expected, screen_point, **fields):
            def match():
                stable()
                hits = [r for r in rows(events, game.pid)[start:] if r["event"] == kind]
                return hits[-1] if hits else None
            event = wait_for(match, f"{kind} at {expected}", 2)
            values = [event.get(k) for k in ("x", "y", "polled_x", "polled_y")]
            if values != list(expected) * 2 or any(event.get(k) != v for k, v in fields.items()):
                raise AssertionError(f"{kind} coordinate or button mismatch, expected {expected}, received {event}")
            report["actions"].append(dict(event=kind, output=list(screen_point), expected=list(expected), received=values,
                                          target=event["effective_target"], **fields))
            return event

        def observe_return(pt):
            # A new gesture is directed into the picture only after its input surface is ready.
            wait_for(lambda: native_cursor() == list(pt) and from_point(W.POINT(*pt)) == output,
                     "Windows pointer back on the visible picture", 1)

        def pair(pt, down, up, data=0):
            nonlocal release
            send(pt, down, data)
            release = (up, data)
            time.sleep(.035)
            send(pt, up, data)
            release = None

        def coord(x, y):
            return picture_point(native_offset(x,y),physical,picture)

        if cursor_shapes:
            report["cursor_picture"]=[]
            for i in (0,1,2,0):
                at=coord(*shape_targets[i])
                send(at)
                observed=None
                def matches():
                    nonlocal observed
                    observed=cursor_signature(source,output,at)
                    return observed==originals[i]
                try:
                    wait_for(matches,"game cursor shape and hotspot on the enlarged picture",1.3)
                finally:
                    report["cursor_picture"].append(dict(target=i,point=at,observed=observed))

        # Include the first packet that positions the cursor and presses the button together.
        for y in (height // 5, height // 2, height * 4 // 5):
            for x in (width // 5, width // 2, width * 4 // 5):
                pt = coord(x, y)
                base = len(rows(events, game.pid))
                pair(pt, 2, 4)
                await_action(base, "left-down", (x, y), pt)
                await_action(base, "left-up", (x, y), pt)
                observe_return(pt)
        middle = (width // 2, height // 2)
        pt = coord(*middle)
        for flags, event, value in ((0x800, "wheel", 120), (0x800, "wheel", -120),
                                  (0x1000, "wheel-horizontal", 120), (0x1000, "wheel-horizontal", -120)):
            base = len(rows(events, game.pid))
            send(pt, flags, value)
            await_action(base, event, middle, pt, wheel=value)
            observe_return(pt)
        for down, up, value, event in ((8, 16, 0, "right"), (128, 256, 1, "extra"), (128, 256, 2, "extra")):
            base = len(rows(events, game.pid))
            pair(pt, down, up, value)
            for suffix in ("-down", "-up"):
                await_action(base, event + suffix, middle, pt, **({"button": value} if value else {}))
            observe_return(pt)

        points = [(width * x // 10, height * y // 10) for x, y in ((2, 3), (4, 3), (4, 6), (6, 7), (8, 8))]
        base = len(rows(events, game.pid))
        send(coord(*points[0]), 2)
        release = (4, 0)
        for point in points[1:]:
            time.sleep(.04)
            send(coord(*point))
        send(coord(*points[-1]), 4)
        release = None
        await_action(base, "left-down", points[0], coord(*points[0]))
        await_action(base, "left-up", points[-1], coord(*points[-1]))
        moves = [r for r in rows(events, game.pid)[base:] if r["event"] == "mouse-move" and r.get("flags", 0) & 1]
        report["drag_while_held"] = [[r["x"], r["y"]] for r in moves]
        if not any([*p] in report["drag_while_held"] for p in points[1:]):
            raise AssertionError("The game received no intermediate movement with its button held")
        observe_return(coord(*points[-1]))
        stable()
        if multi_position_scroll:
            left = (width//4,height//3)
            right = (width*3//4,height*2//3)
            expected = [(*left,60),(*right,-60),(*left,30)]
            mark = len(rows(events,game.pid))
            for point, delta, packets in ((left,15,4),(right,-30,2),(left,15,2)):
                for _ in range(packets):
                    send(coord(*point),0x800,delta)
                    time.sleep(.003)

            def observed_rolls(expected_total):
                current = [r for r in rows(events,game.pid)[mark:] if r['event']=='wheel']
                if sum(abs(r['wheel']) for r in current) >= expected_total:
                    return current
                return None

            try:
                measured = wait_for(lambda: observed_rolls(150), "all scrolling across both game controls", 2)
            except RuntimeError:
                report['multi_position_scroll_partial'] = [r for r in rows(events,game.pid)[mark:] if r['event']=='wheel']
                raise
            groups = [(*loc,sum(r['wheel'] for r in changes)) for loc,changes in groupby(measured, lambda r:(r['x'],r['y']))]
            report['multi_position_scroll'] = {'expected':expected,'game':groups,'events':measured}
            if groups!=expected or any((r['polled_x'],r['polled_y'])!=(r['x'],r['y']) for r in measured):
                raise AssertionError("Rapid wheel events landed on a different game control or changed units")
            observe_return(coord(*left))
        if interleaved:
            # Precision touchpads deliver fractions of a wheel detent in a burst.
            where = (width // 4, height * 2 // 5)
            visible = coord(*where)
            base = len(rows(events,game.pid))
            for delta in [15]*12 + [-15]*4:
                absolute_game_pointer(source,*visible,surface=output,flags=0x800,data=delta)
                time.sleep(.003)
            def wheel_totals():
                wheel = [r for r in rows(events,game.pid)[base:] if r["event"] == "wheel"]
                return wheel if sum(max(0,r["wheel"]) for r in wheel) >= 180 and sum(min(0,r["wheel"]) for r in wheel) <= -60 else None
            wheel = wait_for(wheel_totals,"all signed high-resolution wheel units",2)
            report['wheel_burst'] = [r['wheel'] for r in wheel]
            if (sum(max(0,r["wheel"]) for r in wheel) != 180 or sum(min(0,r["wheel"]) for r in wheel) != -60 or
                    any([r[k] for k in ("x","y","polled_x","polled_y")] != list(where)*2 for r in wheel)):
                raise AssertionError("A wheel detent changed direction, units or location")
            observe_return(visible)

            # Move again, with no button pressed, while a previous real click
            # is being delivered at the game's unscaled pixel.
            first, second = (width//3,height//3),(width*4//5,height//4)
            old_pt, new_pt = coord(*first),coord(*second)
            base = len(rows(events,game.pid))
            pair(old_pt,2,4)
            deadline = time.monotonic()+.45
            offset = native_offset(*first)
            native_first = [client[0]+offset[0],client[1]+offset[1]]
            while native_cursor()!=native_first and time.monotonic()<deadline: time.sleep(.001)
            if native_cursor()!=native_first: raise RuntimeError("Missed the native click delivery interval")
            send(new_pt)
            time.sleep(.24)
            observed = rows(events,game.pid)[base:]
            moves = [r for r in observed if r['event']=='mouse-move']
            buttons = [r for r in observed if r['event'] in ('left-down','left-up')]
            report['later_motion'] = dict(first=old_pt, latest=new_pt, desktop=native_cursor(),
                game_moves=[[r["x"],r["y"]] for r in moves], game_buttons=[[r['event'],r['x'],r['y']] for r in buttons])
            if (native_cursor()!=list(new_pt) or not moves or [moves[-1]['x'],moves[-1]['y']]!=list(second) or
                    [(r['event'],r['x'],r['y']) for r in buttons]!=[('left-down',*first),('left-up',*first)]):
                raise AssertionError("The earlier native click overwrote the user's later absolute motion")
        if border:
            for x,y in ((0,height//3),(width-1,height//2),(width//4,height-1),(width//8,0),(width//2,0)):
                pt=coord(x,y)
                base=len(rows(events,game.pid))
                pair(pt,2,4)
                await_action(base,"left-down",(x,y),pt)
                await_action(base,"left-up",(x,y),pt)
                observe_return(pt)
            # The same edge should still resize when deliberately dragged.
            base=len(rows(events,game.pid))
            left,top,right,bottom=picture
            start=(right-2,(top+bottom)//2)
            end=(right-148,start[1])
            send(start,2)
            release=(4,0)
            time.sleep(.04)
            send(end)
            time.sleep(.075)
            if foreground_window()!=source: raise RuntimeError("The edge gesture lost the authored game")
            mouse_transition(4)
            release=None
            def resized():
                hwnd=presentation(worker,source,(1,))
                if hwnd and (rect:=output_geometry(hwnd))[2]-rect[0] < right-left-25:
                    return rect
            final=wait_for(resized,"intentional window resize at the same border",2)
            if (list(pixel_client(source))!=client or list(bounds(source))!=frame or
                    any(r['event'] in ('left-down','left-up') for r in rows(events,game.pid)[base:])):
                raise AssertionError("A border resize reached or resized the actual game")
            report['edge_resize']=dict(start=start,end=end,before=picture,after=final)
        close_window(game, source)
        wait_for(lambda: not presentation(worker, source, (1, 2, 3, 4), visible=False), "picture closed with game", 5)
        report["remembered_window"] = placement.read_text().strip()
    finally:
        if release and game and game.is_running() and foreground_window() == source:
            mouse_transition(*release)
        if last_cursor and native_cursor() == last_cursor:
            C.windll.user32.SetCursorPos(*original_cursor)
        try:
            if game and game.is_running():
                if source: close_window(game, source)
                else: game.terminate()
        finally:
            if ui.is_running(): close_window(ui, home)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--permissions", action="store_true")
    parser.add_argument("--interleaved", action="store_true")
    parser.add_argument("--cursor-shapes", action="store_true")
    parser.add_argument("--legacy-dpi", action="store_true")
    parser.add_argument("--border", action="store_true")
    parser.add_argument("--multi-position-scroll", action="store_true")
    args = parser.parse_args()
    set_thread_dpi(-4)
    if any(key_state(k) < 0 for k in (1, 2, 4, 5, 6, 16, 17, 18, 91, 92)):
        raise SystemExit("A physical mouse button or modifier is already held")
    root = Path(tempfile.mkdtemp(prefix="registered-projected-", dir=PROJECT_ROOT / "work/fixtures"))
    report = {"status": "failed"}
    print(root, flush=True)
    try:
        run(root, report, args.permissions, args.interleaved, args.cursor_shapes,args.legacy_dpi,args.border,
            args.multi_position_scroll)
        report["status"] = "pass"
    except Exception as error:
        report["error"] = f"{type(error).__name__}: {error}"
    (root / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(report.get("error", report["status"]))
    raise SystemExit(int(report["status"] != "pass"))
