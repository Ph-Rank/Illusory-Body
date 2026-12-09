"""Check cursor ownership when the game closes or the pointer leaves the enlarged picture."""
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
from isolated_cursor_motion_probe import visible_cursor
from isolated_player_probe import close_window, focus_fixture, from_point, presentation, registered_location, set_foreground, start_foreground_fixture, start_player
from isolated_projected_probe import CursorInfo, read_cursor
from run_fixture import PROJECT_ROOT, foreground_window, get_property, output_geometry, ready_event, set_thread_dpi, wait_for
from uu_aligned_probe import native_cursor, pixel_client, rows


def exercise(folder, report, leave_picture, second_move=False, immediately=False, switch_during_drag=False):
    runtime = registered_location()
    fixture = PROJECT_ROOT / "work/fixtures/bin/VnEngineFixture.exe"
    ui, home, worker, panel = start_player(runtime)
    game = backdrop = None
    source = behind = 0
    initial_cursor = native_cursor()
    touched = []
    if key_state(1) < 0: raise RuntimeError("The physical left button is already held")
    try:
        back_log = folder/"backdrop.jsonl"
        backdrop = psutil.Popen([str(fixture),"--x","270","--y","220","--width","2240","--height","1100",
            "--log",str(back_log),"--profile-caption","VN exit backdrop " + uuid.uuid4().hex[:8]],cwd=folder)
        behind = wait_for(lambda: ready_event(back_log,backdrop.pid),"authored backdrop",5)["hwnd"]
        focus_fixture(backdrop,behind)
        log = folder/"game.jsonl"
        place = folder/"placement.txt"
        game = psutil.Popen([str(fixture),"--x","750","--y","570","--width","600","--height","380",
            "--poll-cursor","--capture-drag",*([] if leave_picture or switch_during_drag else ["--exit-on-press"]),"--remember-window",str(place),"--log",str(log),
            "--profile-caption","VN exit on native press " + uuid.uuid4().hex[:8]],cwd=folder)
        source = wait_for(lambda: ready_event(log,game.pid),"isolated exit fixture",5)["hwnd"]
        original = place.read_text().strip()
        client = pixel_client(source)
        start_foreground_fixture(ui,home,panel,game,source)
        output = wait_for(lambda: presentation(worker,source,(1,)),"registered picture",6)
        if not get_property(output,"VN.ProjectedInput"): raise RuntimeError("The input projection was unavailable")
        size = (client[2]-client[0],client[3]-client[1])
        expected = (size[0]//3, size[1]*3//5)
        target = picture_point(expected,size,output_geometry(output))
        native = [client[0]+expected[0],client[1]+expected[1]]
        touched.extend([list(target),native])
        base = len(rows(back_log,backdrop.pid))
        absolute_game_pointer(source,*target,flags=2,surface=output)
        time.sleep(.045)
        if switch_during_drag:
            picture = output_geometry(output)
            for client_point in ((expected[0]+55,expected[1]-27),(expected[0]+110,expected[1]-72)):
                target = picture_point(client_point,size,picture)
                touched.extend([list(target),[client[0]+client_point[0],client[1]+client_point[1]]])
                absolute_game_pointer(source,*target,surface=output)
                time.sleep(.019)
        absolute_game_pointer(source,*target,flags=4,surface=output)
        if switch_during_drag:
            def committed_down():
                current=[row for row in rows(log,game.pid) if row['event'] in ('left-down','left-up')]
                return current if len(current)==1 and current[0]['event']=='left-down' and key_state(1)<0 else None

            native_down = wait_for(committed_down,"native drag held by the original game",1)
            # Never click the cross-window target while the previous game's synthetic press is down.
            set_foreground(behind)
            wait_for(lambda: foreground_window()==behind,"disposable second window became foreground",.8)
            outside=[picture[2]+32,(picture[1]+picture[3])//2]
            absolute_game_pointer(behind,*outside,surface=behind)
            touched.append(outside)
            wait_for(lambda: key_state(1)>=0 and not presentation(worker,source,(1,2,3,4)),"cleared press and hidden view",2)
            trail = [row for row in rows(back_log,backdrop.pid)[base:] if row['event'] in ('left-down','left-up','advance')]
            report.update(native_down=native_down,pointer=native_cursor(),expected_pointer=outside,unrelated_buttons=trail)
            if trail or native_cursor()!=outside or foreground_window()!=behind or pixel_client(source)!=client:
                raise AssertionError("The old drag changed the new foreground, pointer, or game geometry")
            focus_fixture(game,source)
            resumed = wait_for(lambda: presentation(worker,source,(1,)),"return to the original picture",2)
            report["same_picture_on_return"] = resumed == output
            if not report["same_picture_on_return"]:
                raise AssertionError("Returning to the original game restarted its presentation")
            return
        if leave_picture:
            picture=output_geometry(output)
            outside=[picture[2]+32,(picture[1]+picture[3])//2]
            if not immediately:
                deadline=time.monotonic()+.45
                while native_cursor()!=native and time.monotonic()<deadline:
                    time.sleep(.001)
                if native_cursor()!=native:
                    raise RuntimeError("The native click interval could not be observed")
            if from_point(W.POINT(*outside))!=behind:
                raise RuntimeError("The author-owned backdrop is unavailable")
            absolute_game_pointer(source,*outside,surface=behind)
            touched.append(outside)
            if second_move:
                time.sleep(.016)
                latest = [outside[0]+76,outside[1]+41]
                if from_point(W.POINT(*latest))!=behind:
                    raise RuntimeError("The additional move would leave the authored backdrop")
                absolute_game_pointer(source,*latest,surface=behind)
                touched.append(latest)
                report["first_external"] = outside
                outside = latest
            samples = 0
            native_visits = []
            started = time.monotonic()
            until = started+.25
            while time.monotonic()<until:
                if foreground_window()!=source:
                    raise RuntimeError("The authored game lost the foreground during cursor observation")
                state = CursorInfo(size=C.sizeof(CursorInfo))
                if read_cursor(C.byref(state)):
                    samples += 1
                    if [state.point.x,state.point.y]==native and visible_cursor(state):
                        hit = from_point(state.point)
                        owner = "game" if hit == source else "picture" if hit == output else "input surface"
                        native_visits.append({"ms_after_departure": round(1000*(time.monotonic()-started),2),
                                              "flags": state.flags, "hit": owner})
                time.sleep(.001)
            clicks=[r for r in rows(log,game.pid) if r['event'] in ('left-down','left-up')]
            received=[(r['event'],r['x'],r['y']) for r in clicks]
            polled=[(r['polled_x'],r['polled_y']) for r in clicks]
            stray=[r['event'] for r in rows(back_log,backdrop.pid)[base:] if r['event'] in ('left-down','left-up','advance')]
            report.update(runtime=str(runtime),desktop=native_cursor(),expected_external=outside,original_click=expected,
                          received=received,polled=polled,unrelated_buttons=stray,foreground_is_game=foreground_window()==source,
                          cursor_samples=samples,visible_at_native=len(native_visits),native_visits=native_visits)
            if (received!=[('left-down',*expected),('left-up',*expected)] or polled!=[expected,expected] or
                    stray or native_cursor()!=outside or
                    foreground_window()!=source or key_state(1)<0 or not samples or native_visits):
                raise AssertionError("The previous click overtook a newer move outside the picture or left stray input")
            return
        game.wait(3)
        wait_for(lambda: not presentation(worker,source,(1,2,3,4),visible=False),"detached picture after game exit",4)
        time.sleep(.09)
        after = place.read_text().strip()
        clicks = [r for r in rows(log,game.pid) if r["event"]=="left-down"]
        stray = [r['event'] for r in rows(back_log,backdrop.pid)[base:] if r['event'] in ('left-down','left-up','advance')]
        report.update(runtime=str(runtime),native=native,picture_click=target,game_down=clicks,placement=[original,after],
            backdrop_events=stray,global_button_held=key_state(1)<0,foreground_after_exit=foreground_window(),
            backdrop=behind,game_captured=any(r.get('captured') for r in rows(log,game.pid) if r['event']=='game-drag-start'))
        if (len(clicks)!=1 or [clicks[0][n] for n in ('x','y','polled_x','polled_y')]!=list(expected)*2 or
                not report['game_captured'] or stray or report['global_button_held'] or original!=after):
            raise AssertionError("A closing game left a changed placement, a held button or a click on its backdrop")
        focus_fixture(backdrop,behind)
        if from_point(W.POINT(*native))!=behind: raise RuntimeError("The backdrop does not cover the previous native click")
        base = len(rows(back_log,backdrop.pid))
        absolute_game_pointer(behind,*native,flags=2)
        absolute_game_pointer(behind,*native,flags=4)
        fresh = wait_for(lambda: [r['event'] for r in rows(back_log,backdrop.pid)[base:]
            if r['event'] in ('left-down','left-up')][-2:] == ['left-down','left-up'],"clean next game click",2)
        report['fresh_backdrop_click'] = bool(fresh)
    finally:
        if key_state(1)<0 and foreground_window() in (behind,source) and native_cursor() in touched: mouse_transition(4)
        if native_cursor() in touched: C.windll.user32.SetCursorPos(*initial_cursor)
        for process, window in ((game,source),(backdrop,behind),(ui,home)):
            if process and process.is_running():
                if window: close_window(process,window)
                else: process.terminate()


if __name__ == "__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--leave-picture",action="store_true")
    parser.add_argument("--second-move",action="store_true")
    parser.add_argument("--immediately",action="store_true")
    parser.add_argument("--switch-during-drag",action="store_true")
    args=parser.parse_args()
    if (args.second_move or args.immediately) and not args.leave_picture:
        parser.error("--second-move and --immediately require --leave-picture")
    if args.switch_during_drag and args.leave_picture:
        parser.error("choose one foreground scenario")
    set_thread_dpi(-4)
    folder=Path(tempfile.mkdtemp(prefix="registered-pointer-exit-",dir=PROJECT_ROOT/"work/fixtures"))
    report={"status":"failed","second_move":args.second_move,"immediately":args.immediately,
            "switch_during_drag":args.switch_during_drag}
    try:
        exercise(folder,report,args.leave_picture,args.second_move,args.immediately,args.switch_during_drag)
        report["status"]="pass"
    except Exception as error:
        report["error"]=f"{type(error).__name__}: {error}"
    (folder/"result.json").write_text(json.dumps(report,indent=2),encoding="utf8")
    print(folder,report.get("error",report["status"]),flush=True)
    raise SystemExit(report["status"]!="pass")
