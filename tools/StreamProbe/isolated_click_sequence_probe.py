"""Compare rapid native Win32 game clicks with the same physical input on the enlarged picture."""
import argparse
import ctypes as C
from ctypes import wintypes as W
import json
from pathlib import Path
import tempfile
import time
import uuid

import psutil

from fixture_input import absolute_game_pointer, key_state, mouse_transition, picture_point
from isolated_player_probe import close_window, focus_fixture, presentation, registered_location, start_foreground_fixture, start_player
from run_fixture import PROJECT_ROOT, artifact, bind, foreground_window, get_property, output_geometry, ready_event, set_thread_dpi, wait_for
from uu_aligned_probe import native_cursor, pixel_client, rows

AUTHORED_MOUSE_MOVE = 0x564E434C

def run(folder,report,overlap,observed_fixture):
    runtime=registered_location()
    fixture=observed_fixture or PROJECT_ROOT/"work/fixtures/bin/VnEngineFixture.exe"
    ui,home,worker,panel=start_player(runtime)
    game=None
    source=0
    restore=native_cursor()
    our_points=[]
    trace=folder/"game.jsonl"
    try:
        game=psutil.Popen([str(fixture),"--x","750","--y","570","--width","600","--height","380",
            "--poll-cursor","--capture-drag","--double-clicks","--log",str(trace),
            *(["--observe-mouse-device","--input-timestamps"] if observed_fixture else []),
            "--profile-caption","VN command selection "+uuid.uuid4().hex[:8]],cwd=folder)
        source=wait_for(lambda: ready_event(trace,game.pid),"the authored command game")["hwnd"]
        if observed_fixture and not any(row.get("ready") for row in rows(trace,game.pid)
                                        if row["event"]=="mouse-device-monitor"):
            raise RuntimeError("The fixture could not observe physical mouse motion")
        focus_fixture(game,source)
        left,top,right,bottom=pixel_client(source)
        size=(right-left,bottom-top)
        a,b,c=(150,120),(420,95),(330,275)
        sequence=[a,b,c,a] if overlap else [a,a]
        gap=min(.085,bind("GetDoubleClickTime",W.UINT)()/3500)
        expected=[]
        for index,pos in enumerate(sequence):
            expected.extend([["left-double" if not overlap and index==1 else "left-down",*pos],["left-up",*pos]])
        for phase in ("native","enlarged"):
            if phase=="enlarged":
                start_foreground_fixture(ui,home,panel,game,source)
                output=wait_for(lambda: presentation(worker,source,(1,)),"registered picture")
                if not get_property(output,"VN.ProjectedInput"): raise RuntimeError("Projected input is unavailable")
                bounds=output_geometry(output)
            else:
                output=None
                bounds=(left,top,right,bottom)
            start=len(rows(trace,game.pid))
            points=[]
            for index,pos in enumerate(sequence):
                screen=picture_point(pos,size,bounds)
                native=[left+pos[0],top+pos[1]]
                our_points.extend([list(screen),native])
                points.append(list(screen))
                absolute_game_pointer(source,*screen,surface=output,flags=2,
                                      extra=AUTHORED_MOUSE_MOVE if observed_fixture else 0)
                try: time.sleep(.025)
                finally:
                    if foreground_window()==source: mouse_transition(4)
                if index+1<len(sequence):
                    if overlap and output and not index:
                        until=time.monotonic()+.4
                        while native_cursor()!=native and time.monotonic()<until: time.sleep(.001)
                        if native_cursor()!=native: raise RuntimeError("Missed the native delivery interval")
                    else: time.sleep(gap)
            time.sleep(.45)
            events=rows(trace,game.pid)[start:]
            buttons=[r for r in events if r['event'] in ('left-down','left-double','left-up')]
            observed=[[r['event'],r['x'],r['y']] for r in buttons]
            polling=[[r['polled_x'],r['polled_y']] for r in buttons]
            report[phase]=dict(buttons=observed,polled=polling,screen=points,desktop=native_cursor(),
                               button_held=key_state(1)<0,foreground_preserved=foreground_window()==source)
            if observed_fixture:
                report[phase]["raw_motion"]=[row for row in events if row["event"]=="mouse-device-motion"]
            if (observed!=expected or polling!=[r[1:] for r in expected] or key_state(1)<0 or
                    native_cursor()!=points[-1] or foreground_window()!=source):
                raise AssertionError(f"{phase} {observed} did not match {expected} with its real cursor")
    finally:
        if source and native_cursor() in our_points and foreground_window()==source:
            if key_state(1)<0: mouse_transition(4)
            C.windll.user32.SetCursorPos(*restore)
        if game and game.is_running():
            if source: close_window(game,source)
            else: game.terminate()
        if ui.is_running(): close_window(ui,home)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--overlap",action="store_true")
    parser.add_argument("--observe-device-with",type=Path,help="Use the authored fixture that reports physical mouse motion")
    args=parser.parse_args()
    set_thread_dpi(-4)
    if any(key_state(k)<0 for k in (1,2,4,5,6,16,17,18,91,92)): raise SystemExit("A button or modifier is already held")
    folder=Path(tempfile.mkdtemp(prefix="registered-click-sequence-",dir=PROJECT_ROOT/"work/fixtures"))
    report={"status":"failed","overlap":args.overlap}
    try:
        observed_fixture=artifact(args.observe_device_with,"VnEngineFixture.exe") if args.observe_device_with else None
        run(folder,report,args.overlap,observed_fixture)
        report["status"]="pass"
    except Exception as exc:
        report["error"]=str(exc)
    (folder/"result.json").write_text(json.dumps(report,indent=2),encoding="utf8")
    print(folder,report.get('error',report['status']),flush=True)
    raise SystemExit(report['status']!='pass')
