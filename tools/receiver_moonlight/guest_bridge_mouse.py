"""Observe actual Sunshine virtual mouse events on the isolated Windows-input route."""

from contextlib import ExitStack
import os
import subprocess
import time

from guest_input_events import (
    ABSOLUTE, KEY, LEFT_BUTTON, RELATIVE, SOURCE, WHEEL, WHEEL_HIGH_RES, SourceMouse,
)
from guest_pixels import FixtureVideo


PREFIX = "VN_WIN_GUEST:"
TARGETS = tuple((SOURCE[0] * x // 4, SOURCE[1] * y // 4) for y in (1, 2, 3) for x in (1, 2, 3))
COLORS = ("#2fdb2f", "#2f2fdb", "#db2f2f")


def mark(label):
    print(PREFIX + label, flush=True)


def expect_position(mouse, expected):
    actual = mouse.source_position()
    if any(abs(seen - target) > 1.5 for seen, target in zip(actual, expected)):
        raise RuntimeError(f"actual source position {actual} differs from {expected}")
    return ",".join(f"{value:.3f}" for value in actual)


def collect_until(mouse, condition, seconds=4, observe=None):
    events = []
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        events.extend(mouse.collect(0.12, observe))
        if condition(events):
            return events
    return events


def verify():
    portrait = os.environ.get('VN_ROTATE_RECEIVER') == '1'
    with ExitStack() as cleanup:
        deadline = time.monotonic() + 8
        while True:
            try:
                mouse = SourceMouse(cleanup)
            except (FileNotFoundError, PermissionError, RuntimeError):
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.15)
            else:
                break
        fixture = FixtureVideo(cleanup, None, displays=(b":88",))
        mouse.collect(0.25)

        def paint(color):
            subprocess.run(["xsetroot", "-display", ":88", "-solid", color], check=True, timeout=3)
            expected = tuple(bytes.fromhex(color[1:]))
            if fixture.at(b":88", 160, 120) != expected:
                raise RuntimeError("the guest source did not paint its selected RGB value")

        for step, expected in enumerate(TARGETS, start=1):
            mark(f"input-step-ready:{step}")
            if step == 1 and os.environ.get("VN_PROJECTED_POINTER") == "1":
                # The Windows driver moves only. No click can satisfy this step.
                hover = (208, 176)
                events = collect_until(mouse, lambda _: all(abs(x-y) <= 1.5 for x,y in
                                       zip(mouse.source_position(),hover)), seconds=18)
                if mouse.buttons(events):
                    raise RuntimeError("A hover over the enlarged receiver generated a button")
                mark("input-hover:" + expect_position(mouse,hover))
            if step == 4 and portrait and os.environ.get("VN_PROJECTED_POINTER") == "1":
                # The receiver rotates while a real press on the old picture
                # is held. Its release must not select content in the new layout.
                target = (232,184)
                events = collect_until(mouse,lambda _: all(abs(a-b)<=1.5 for a,b in
                    zip(mouse.source_position(),target)), seconds=10)
                events.extend(mouse.collect(.13))
                if mouse.buttons(events):
                    raise RuntimeError(f"rotation forwarded a canceled button: {mouse.buttons(events)}")
                mark("input-rotation-canceled:" + expect_position(mouse,target))
            first_wait = 18 if os.environ.get("VN_REGISTERED_PLAYER") == "1" else 8
            seconds = first_wait if step == 1 else 10 if portrait and step == 4 else 4
            reports = []
            def sample_position(stamp, fd, kind, code, value):
                # EV_SYN/SYN_REPORT commits both absolute axes together.
                if fd == mouse.absolute and kind == 0 and code == 0:
                    reports.append(mouse.source_position())
            projected = os.environ.get("VN_PROJECTED_POINTER") == "1"
            result = collect_until(mouse, lambda events: len(mouse.buttons(events)) >= 2,
                                   seconds=seconds,observe=sample_position if projected else None)
            if projected:
                # Allow even a delayed mouse-leave round trip to reach evdev.
                # The driver waits for the guest colour before its next step.
                result.extend(mouse.collect(.13,sample_position))
                errors = [max(abs(a-b) for a,b in zip(pos,expected)) for pos in reports]
                first = next((i for i,delta in enumerate(errors) if delta <= 1.5),None)
                if first is None or any(delta > 1.5 for delta in errors[first:]):
                    raise RuntimeError(f"host cursor left its selected target {step}: {reports}")
                mark(f"input-stable-target:{step}:{len(errors)-first}:{max(errors[first:]):.3f}")
            if mouse.buttons(result) != [1, 0]:
                raise RuntimeError(f"guest target {step} received buttons {mouse.buttons(result)}")
            point = expect_position(mouse, expected)
            actual = mouse.source_position()
            column = round(actual[0] * 4 / SOURCE[0])
            row = round(actual[1] * 4 / SOURCE[1])
            hit = TARGETS.index((SOURCE[0] * column // 4, SOURCE[1] * row // 4)) + 1
            color = COLORS[(hit - 1) % len(COLORS)]
            paint(color)
            if os.environ.get("VN_PROJECTED_POINTER") == "1":
                x, y = fixture.mark_game_pointer(b":88", actual)
                mark(f"game-pointer:{step}:{x}:{y}")
            mark(f"input-selection:{step}:{point}:{color}")

        bar_offsets = (105, 855, 750) if portrait else (80, 1200, 1120)
        for step, offset in enumerate(bar_offsets, start=10):
            mark(f"input-step-ready:{step}")
            buttons = mouse.buttons(mouse.collect(1.0))
            if buttons not in ([], [0]):
                raise RuntimeError(f"bar {offset} forwarded a press or duplicate release: {buttons}")
            mark(f"input-bar:{step}:{offset}:press-rejected:{str(buttons).replace(' ', '')}")

        marks = []
        mark("input-step-ready:13")
        result = collect_until(mouse, lambda events: len(mouse.buttons(events)) >= 2,
                               observe=lambda *entry: marks.append(entry))
        if mouse.buttons(result) != [1, 0]:
            raise RuntimeError("guest drag did not deliver a balanced press and release")
        press, release = (stamp for stamp, _, kind, code, _ in marks if kind == KEY and code == LEFT_BUTTON)
        axis = 1 if portrait else 0  # evdev ABS_Y or ABS_X
        edge_during_hold = any(fd == mouse.absolute and kind == ABSOLUTE and code == axis and value == 0
                               and press < stamp < release for stamp, fd, kind, code, value in marks)
        if not edge_during_hold:
            raise RuntimeError("guest did not observe the clamped video edge while the button was held")
        mark("input-outside-release:13:balanced:" + expect_position(mouse, (320, 0) if portrait else (0, 240)))

        for step, sign in ((14, 1), (15, -1)):
            mark(f"input-step-ready:{step}")

            def ticks(events):
                return [value for fd, kind, code, value in events
                        if fd == mouse.relative and kind == RELATIVE and code in (WHEEL, WHEEL_HIGH_RES)]

            result = collect_until(mouse, lambda events: len(ticks(events)) >= 2)
            if ticks(result) != [sign, sign * 120]:
                raise RuntimeError(f"guest saw incorrect wheel direction or units: {ticks(result)}")
            mark(f"input-wheel:{step}:{sign}:{sign * 120}")

        mark("input-step-ready:16")
        if os.environ.get("VN_PROJECTED_POINTER") == "1":
            # The user clicks A, then moves to B before the receiver has finished
            # handling A. Reconstruct the button locations by kernel timestamp,
            # since the relative and absolute evdev nodes are drained separately.
            first, latest = (160, 240), (432, 304)
            reports, transitions = [], []

            def observe_newer_motion(stamp, fd, kind, code, value):
                if fd == mouse.absolute and kind == 0 and code == 0:
                    reports.append((stamp, mouse.source_position()))
                if kind == KEY and code == LEFT_BUTTON:
                    transitions.append((stamp, value))

            def on_target(position, target):
                return max(abs(a-b) for a,b in zip(position,target)) <= 1.5

            collect_until(mouse, lambda _: len(transitions) >= 2 and on_target(mouse.source_position(), latest),
                          seconds=5, observe=observe_newer_motion)
            mouse.collect(.15, observe_newer_motion)
            reports.sort()
            transitions.sort()
            if [state for _,state in transitions] != [1,0]:
                raise RuntimeError(f"wrong remote buttons during the later move: {transitions}")
            for stamp, state in transitions:
                preceding = [pos for at,pos in reports if at <= stamp]
                if not preceding or not on_target(preceding[-1], first):
                    raise RuntimeError(f"remote button {state} missed its original position: {preceding}")
            reached = next((i for i,(_,pos) in enumerate(reports) if on_target(pos,latest)),None)
            if reached is None or any(not on_target(pos,latest) for _,pos in reports[reached:]):
                raise RuntimeError(f"remote cursor returned to an old click after moving: {reports}")
            point = expect_position(mouse,latest)
            paint(COLORS[-1])
            fixture.mark_game_pointer(b":88", mouse.source_position())
            mark(f"input-newer-motion:160,240:{point}:balanced")
        mark("input:pass")


if __name__ == "__main__":
    verify()
