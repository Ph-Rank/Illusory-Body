"""Observe the registered player while the disposable Moonlight receiver is foreground."""
import ctypes as C
from ctypes import wintypes as W
import json
from pathlib import Path
import runpy
import subprocess
import sys
import time

import psutil

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "StreamProbe"))
from fixture_input import absolute_game_pointer, input_surface_at, key_state, mouse_transition, picture_point, window_class
from isolated_player_probe import (click_reading_picture, close_window, focus_fixture, message, presentation,
                                   registered_location, start_player)
from run_fixture import PROJECT_ROOT, bind, foreground_window, get_property, output_geometry, set_thread_dpi, wait_for, window_pid
from uu_aligned_probe import bounds, native_cursor, pixel_client


class RegisteredReceiver:
    def __init__(self, folder, report, projected=False):
        self.folder = folder
        self.report = report
        self.source = self.output = 0
        self.views = (1,)
        self.last_pointer = None
        self.projected = projected
        self.original_pointer = None

    def __enter__(self):
        set_thread_dpi(-4)
        self.runtime = registered_location()
        self.ui, self.home, self.worker, self.panel = start_player(self.runtime)
        if self.projected:
            bind("ShowWindowAsync", W.BOOL, W.HWND, C.c_int)(self.home, 6)
            is_minimized = bind("IsIconic", W.BOOL, W.HWND)
            wait_for(lambda: is_minimized(self.home), "the test player's settings window to minimize", 2)
            self.report["settings_minimized_before_receiver"] = True
        self.report.update(registered_runtime=str(self.runtime), frames=[])
        return self

    def attach(self, stream, source, executable):
        self.client = psutil.Process(stream.pid)
        if Path(self.client.exe()).resolve() != executable or window_pid(source) != stream.pid:
            raise RuntimeError("The selected receiver no longer belongs to the verified lab instance")
        self.source, self.executable = source, executable
        receiver_class = C.create_unicode_buffer(96)
        receiver_title = C.create_unicode_buffer(512)
        window_class(source, receiver_class, len(receiver_class))
        bind("GetWindowTextW", C.c_int, W.HWND, W.LPWSTR, C.c_int)(source, receiver_title, len(receiver_title))
        self.report["input_window"] = dict(window_class=receiver_class.value,
                                           sdl_window_data=bool(get_property(source, "SDL_WindowData")),
                                           moonlight_title=receiver_title.value.endswith(" - Moonlight"))
        self.frame = list(bounds(source))
        self.client_area = list(pixel_client(source))
        focus_fixture(self.client, source)
        if foreground_window() != source or window_pid(self.panel) != self.worker.pid:
            raise RuntimeError("The verified receiver and registered shortcut endpoint are no longer current")
        # Invoke the same foreground handler as Alt+Shift+F10 on this exact
        # player. The real GameStream connection never receives a global chord.
        message(self.panel, 0x0312, 201, (0x79 << 16) | 5)
        self.report["entry"] = "registered foreground-window shortcut handler"
        self.output = wait_for(lambda: presentation(self.worker, source, (1,)), "registered picture of Moonlight", 6)
        picture = output_geometry(self.output)
        if picture[2] - picture[0] <= self.client_area[2] - self.client_area[0]:
            raise RuntimeError("The registered reading picture did not enlarge the original receiver window")
        self.report.update(source_frame=self.frame, source_client=self.client_area, picture=picture)
        self.current_picture = picture

    def check_geometry(self):
        if (foreground_window() != self.source or window_pid(self.source) != self.client.pid or
                presentation(self.worker, self.source, self.views) != self.output or
                list(bounds(self.source)) != self.frame or list(pixel_client(self.source)) != self.client_area or
                (self.projected and output_geometry(self.output) != self.current_picture)):
            raise RuntimeError("The live receiver lost its original placement, foreground, or registered output")

    def enter_pointer_view(self):
        self.check_geometry()
        self.original_pointer = native_cursor()
        self.report["input_surface"] = "fixed enlarged picture" if self.projected else "original receiver"
        if self.projected:
            if not get_property(self.output, "VN.ProjectedInput"):
                raise RuntimeError("The registered picture did not enable OS-brokered physical input")
        else:
            scene = runpy.run_path(str(PROJECT_ROOT / "tools/fixtures/test-capture.py"))
            self.output = click_reading_picture(self.worker, self.source, self.output, scene, self.report)
            self.views = (3, 4)
        self.check_geometry()
        self.report["desktop_steps"] = []

    def rotate_receiver(self):
        self.check_geometry()
        if Path(self.client.exe()).resolve() != self.executable or self.executable.name != 'Moonlight-VN-Loopback.exe':
            raise RuntimeError("The resize fixture no longer owns the receiver")
        l, t, r, b = self.frame
        cl, ct, cr, cb = self.client_area
        if (cr - cl, cb - ct) != (1280, 720):
            raise RuntimeError("The receiver must start in the known landscape size")
        before = self.output
        position = bind("SetWindowPos", W.BOOL, W.HWND, W.HWND, C.c_int, C.c_int, C.c_int, C.c_int, W.UINT)
        # This driver is resizing its own lab receiver, as a player can do. The
        # registered upscaler gets only the resulting Windows size notification.
        if not position(self.source, None, l, t, r - l - 560, b - t + 240, 0x0214):
            raise C.WinError(C.get_last_error())
        def new_picture():
            client = pixel_client(self.source)
            if (client[2] - client[0], client[3] - client[1]) != (720, 960): return 0
            hwnd = presentation(self.worker, self.source, self.views)
            if not hwnd: return 0
            captured = [C.c_ssize_t(get_property(hwnd, 'Magpie.Src' + side) or 0).value
                        for side in ('Left', 'Top', 'Right', 'Bottom')]
            return hwnd if list(client) == captured else 0
        self.output = wait_for(new_picture, "the registered pointer view of the portrait receiver", 6)
        self.frame = list(bounds(self.source))
        self.client_area = list(pixel_client(self.source))
        self.current_picture = output_geometry(self.output)
        if self.projected and not get_property(self.output, "VN.ProjectedInput"):
            raise RuntimeError("The resized receiver lost projected input")
        self.report['rotation'] = dict(source=self.source, output_before=before, output_after=self.output,
            source_frame=self.frame, source_client=self.client_area, picture=output_geometry(self.output))
        self.check_geometry()

    def rotate_during_press(self):
        self.check_geometry()
        prior = picture_point((520,300),(1280,720),self.current_picture)
        absolute_game_pointer(self.source,*prior,surface=self.output,flags=2)
        try:
            time.sleep(.035)
            self.rotate_receiver()
        finally:
            if foreground_window() == self.source:
                if 'rotation' in self.report:
                    safe = picture_point((300,480),(720,960),self.current_picture)
                    absolute_game_pointer(self.source,*safe,surface=self.output,flags=4)
                elif input_surface_at(self.source,self.output,*prior):
                    mouse_transition(4)
        self.check_geometry()
        # Guest position (232,184) in the centered portrait video, away from
        # the third click and fourth target. This marker travels as pure hover.
        hover = picture_point((261,417),(720,960),self.current_picture)
        absolute_game_pointer(self.source,*hover,surface=self.output)
        self.last_pointer = list(hover)
        self.report['rotation'].update(pressed_before=prior,hover_after=hover)

    def send_pointer_step(self, step):
        self.check_geometry()
        if any(key_state(key) < 0 for key in (1, 2, 4, 5, 6, 16, 17, 18, 91, 92)):
            raise RuntimeError("A Windows pointer button or modifier is already held")
        left, top, right, bottom = self.client_area
        width, height = right - left, bottom - top
        if (width, height) == (1280, 720):
            video = (160, 0, 960, 720)
            bars = [(80, 360), (1200, 360), (1120, 360)]
        elif (width, height) == (720, 960) and 'rotation' in self.report:
            video = (0, 210, 720, 540)
            bars = [(360, 105), (360, 855), (360, 750)]
        else:
            raise RuntimeError("Unexpected client geometry in the Windows pointer lab")
        if step <= 9:
            vx, vy, vw, vh = video
            x, y = vx + vw * ((step - 1) % 3 + 1) // 4, vy + vh * ((step - 1) // 3 + 1) // 4
        else:
            x, y = bars[step - 10] if 10 <= step <= 12 else (width // 2, height // 2)
        release = bars[0] if step == 13 else (x, y)

        def move(cx, cy):
            point = (list(picture_point((cx, cy), (width, height), self.current_picture)) if self.projected
                     else [left + cx, top + cy])
            normalized = absolute_game_pointer(self.source, *point, surface=self.output if self.projected else None)
            if native_cursor() != point:
                raise RuntimeError("Windows did not place the pointer at the requested receiver pixel")
            self.last_pointer = point
            return normalized

        normalized = move(x, y)
        initial_point = self.last_pointer
        time.sleep(0.055)
        self.check_geometry()
        observed = native_cursor()
        if observed != self.last_pointer:
            native = [left+x, top+y]
            if not self.projected or observed != native or foreground_window() != self.source:
                raise RuntimeError(f"Step {step} saw desktop {observed}, expected {self.last_pointer} or mapped hover {native}")
            # This probe clicked after a dwell. A real projected hover can
            # occupy its mapped game pixel while the receiver processes it.
            def returned():
                at = native_cursor()
                if foreground_window() != self.source or at not in (native, self.last_pointer):
                    raise RuntimeError(f"An independent movement interrupted step {step}")
                return at == self.last_pointer and input_surface_at(self.source,self.output,*self.last_pointer)
            wait_for(returned,'the measured hover returning to the same display point',.6)
            self.report.setdefault('hover_settled_before_click',[]).append(step)
        if step in (14, 15):
            mouse_transition(0x0800, 120 if step == 14 else -120)
        else:
            mouse_transition(0x0002)
            try:
                time.sleep(0.055)
                if step == 13:
                    move(*release)
                    time.sleep(0.075)
            finally:
                mouse_transition(0x0004)
        self.report["desktop_steps"].append(dict(step=step, client=[x, y], release=list(release), virtual_absolute=normalized,
                                                 initial_physical=initial_point, final_physical=self.last_pointer,
                                                 displayed_picture=self.current_picture if self.projected else None))

    def send_hover(self):
        self.check_geometry()
        point = list(picture_point((472,264),(1280,720),self.current_picture))
        absolute_game_pointer(self.source,*point,surface=self.output)
        self.last_pointer = point
        self.report["hover_without_click"] = dict(physical=point, receiver=[472,264], host=[208,176])

    def send_newer_motion(self):
        self.check_geometry()
        l,t,r,b = self.client_area
        extent = (r-l,b-t)
        if extent == (720,960):
            first, latest = (180,480), (486,552)
        elif extent == (1280,720):
            first, latest = (400,360), (808,456)
        else:
            raise RuntimeError("Unexpected receiver shape during motion")
        if any(key_state(key) < 0 for key in (1,2,4,5,6,16,17,18,91,92)):
            raise RuntimeError("The mouse was already held before the scoped gesture")
        display_a = picture_point(first,extent,self.current_picture)
        display_b = picture_point(latest,extent,self.current_picture)
        wait_for(lambda: native_cursor() == self.last_pointer and
                 input_surface_at(self.source,self.output,*self.last_pointer) == self.output,
                 "the last wheel returned to its visible point",1)
        absolute_game_pointer(self.source,*display_a,surface=self.output,flags=2)
        try:
            time.sleep(.035)
        finally:
            if foreground_window() == self.source:
                mouse_transition(4)
        # Move while Windows is actually on A in the native SDL window. A
        # move after the cursor has returned would miss the reported race.
        native_a = [l+first[0], t+first[1]]
        deadline = time.monotonic()+.5
        while native_cursor() != native_a and time.monotonic() < deadline:
            time.sleep(.001)
        if native_cursor() != native_a:
            raise RuntimeError("The test missed the native delivery of the original click")
        absolute_game_pointer(self.source,*display_b,surface=self.output)
        self.last_pointer = list(display_b)
        self.report["newer_motion"] = dict(click_client=first,latest_client=latest,
            click_picture=display_a,latest_picture=display_b,native_during_click=native_a)

    def _capture_frames(self,state):
        self.check_geometry()
        capture = PROJECT_ROOT / ("artifacts/stream-cursor-probe" if self.projected else "artifacts/stream-probe") / "OutputCapture.exe"
        command = [str(capture), "--sample-player-receiver", str(self.output), str(self.runtime / "VnUpscaler.exe"),
                   str(self.client.pid), str(self.executable), state]
        result = subprocess.run(command, cwd=self.folder, stdin=subprocess.DEVNULL, capture_output=True,
                                timeout=7, creationflags=subprocess.CREATE_NO_WINDOW)
        if result.returncode:
            raise RuntimeError("Player WGC sample failed: " + result.stderr.decode(errors="replace").strip())
        lines = result.stdout.splitlines()
        if len(lines) != 2:
            raise RuntimeError(f"WGC returned {len(lines)} of two required pixel samples for {state} at {self.current_picture}")
        raw, picture = (json.loads(line) for line in lines)
        # The middle row intersects the actual remote cursor. Compare with
        # decoded receiver pixels, alongside the separate solid-color scan.
        if raw.get('scan_axis') != picture.get('scan_axis'):
            raise RuntimeError("The remote picture and the receiver have different orientations")
        line = 'middle_column_rgb' if raw.get('scan_axis') == 'y' else 'middle_row_rgb'
        middle_error = max(abs(a - b) for src, dst in zip(raw[line], picture[line], strict=True)
                           for a, b in zip(src, dst))
        comparison = 'middle_column_max_delta' if raw.get('scan_axis') == 'y' else 'middle_row_max_delta'
        sampled = {'raw': raw, 'picture': picture, comparison: middle_error}
        if middle_error > 36:
            raise RuntimeError(f"Receiver centerline differed in the registered output by {middle_error} levels")
        return sampled

    def sample(self, state, *, before_resize=False):
        sampled = self._capture_frames(state)
        if before_resize:
            self.report['frame_before_resize'] = sampled
        else:
            self.report["frames"].append(sampled)
        completed = len(self.report.get("desktop_steps", []))
        if self.projected and 1 <= completed <= 9:
            # The guest paints its four-part game cursor from evdev readback.
            # Infer its displayed hotspot from the independently decoded pixels.
            src = (160 * (1 + (completed-1) % 3), 120 * (1 + (completed-1) // 3))
            observation = self._measure_cursor(sampled,src)
            observation['step'] = completed
            last = self.report['desktop_steps'][-1]
            if last['displayed_picture'] == self.current_picture:
                actual = [self.current_picture[i] + observation["enlarged"]["measured"][i] for i in (0,1)]
                delta = max(abs(a-b) for a,b in zip(actual,last['initial_physical']))
                observation.update(physical_click=last['initial_physical'], visible_hotspot=actual, screen_error=delta)
                if delta > 4:
                    raise RuntimeError(f"Returned visual pointer missed the actual Windows click by {delta:.1f} pixels")
                def on_picture():
                    pos = native_cursor()
                    return pos if pos == last['initial_physical'] and input_surface_at(self.source,self.output,*pos) == self.output else None
                observation['restored_desktop_pointer'] = wait_for(on_picture,"desktop pointer restored on the displayed click",1)
            if before_resize:
                self.report['cursor_before_resize'] = observation
            else:
                self.report.setdefault("returned_game_cursor",[]).append(observation)

    def _measure_cursor(self,sampled,src):
        observation = dict(source=src)
        for label, frame in (("receiver",sampled["raw"]),("enlarged",sampled["picture"])):
            bounds = frame.get("game_pointer_bounds")
            if not bounds:
                raise RuntimeError(f"No returned game pointer was visible on {label} for {src}")
            x0,y0,x1,y1 = bounds
            center = ((x0+x1)/2,(y0+y1)/2)
            if frame['scan_axis'] == 'y':
                video = (0,frame['first_video_y'],frame['width'],frame['last_video_y']+1)
            else:
                video = (frame['first_video_x'],0,frame['last_video_x']+1,frame['height'])
            expected = tuple(a+(v+.5)*(b-a)/extent-.5 for a,b,v,extent in
                             zip(video[:2],video[2:],src,(640,480),strict=True))
            error = max(abs(a-b) for a,b in zip(expected,center))
            observation[label] = dict(expected=expected,measured=center,error=error,bounds=bounds)
            if error > 4:
                raise RuntimeError(f"The remote game pointer drifted by {error:.1f} physical pixels on {label}")
        return observation

    def sample_newer_motion(self):
        motion = self.report["newer_motion"]
        # The serial confirmation is independent of H.264 reception. Allow a
        # frame still in flight, only accepting one that shows the new marker.
        deadline = time.monotonic()+2
        while True:
            sampled = self._capture_frames('R')
            try:
                observation = self._measure_cursor(sampled,(432,304))
                break
            except RuntimeError:
                if time.monotonic() >= deadline:
                    raise
        visible = [self.current_picture[i]+observation["enlarged"]["measured"][i] for i in (0,1)]
        delta = max(abs(a-b) for a,b in zip(visible,motion['latest_picture']))
        if delta > 4 or native_cursor() != self.last_pointer:
            raise RuntimeError("The later real movement, desktop cursor and returned game marker disagree")
        observation.update(visible_hotspot=visible,screen_error=delta,desktop=native_cursor())
        motion["returned_cursor"] = observation

    def receiver_closed(self):
        if self.client.is_running():
            raise RuntimeError("Moonlight has not exited")
        wait_for(lambda: not presentation(self.worker, self.source, (1, 2, 3, 4), visible=False),
                 "registered picture released after the receiver closed", 5)
        self.report["released_on_receiver_exit"] = True

    def __exit__(self, *_):
        if self.last_pointer and self.original_pointer and native_cursor() == self.last_pointer:
            from ctypes import windll
            windll.user32.SetCursorPos(*self.original_pointer)
        if self.ui.is_running():
            close_window(self.ui, self.home)
