"""Drive only the guest Moonlight window and sample Sunshine's guest virtual mouse."""

from contextlib import ExitStack
import fcntl
import os
from pathlib import Path
import select
import struct
import subprocess
import sys
import time
from guest_pixels import FixtureVideo


RECEIVER = ":89"
WINDOW = (1280, 720)
VIDEO = (160, 0, 960, 720)
SOURCE = (640, 480)
EVENT = struct.Struct("@llHHi")
ABS_INFO = struct.Struct("@6i")
KEY, RELATIVE, ABSOLUTE = 1, 2, 3
LEFT_BUTTON, WHEEL, WHEEL_HIGH_RES = 0x110, 8, 11
MOUSE_NAME = "libvirtualhid Mouse"


def xdotool(*args, capture=False):
    return subprocess.run(
        ["xdotool", *map(str, args)],
        env={**os.environ, "DISPLAY": RECEIVER},
        capture_output=capture,
        check=True,
        text=True,
        timeout=7,
    ).stdout


def own_receiver(client_pid):
    matches = []
    observed = []
    for window in xdotool("search", "--onlyvisible", "--pid", client_pid, capture=True).split():
        title = xdotool("getwindowname", window, capture=True).strip()
        geometry = xdotool("getwindowgeometry", "--shell", window, capture=True)
        fields = dict(line.split("=", 1) for line in geometry.splitlines() if "=" in line)
        size = int(fields["WIDTH"]), int(fields["HEIGHT"])
        observed.append((window, title, size))
        if title == "VN Loopback Guest - Moonlight" and size in (SOURCE, WINDOW):
            matches.append(window)
    if len(matches) != 1:
        raise RuntimeError(f"could not identify the exact owned Moonlight SDL window: {observed}")
    print(f"VN_GUEST:input:receiver-window:{observed}", flush=True)
    chosen = next(entry for entry in observed if entry[0] == matches[0])
    return chosen[0], chosen[2]


def fit_receiver(window, size, fixture):
    if size != WINDOW:
        xdotool("windowmove", window, 0, 0, "windowsize", "--sync", window, *WINDOW)
    geometry = xdotool("getwindowgeometry", "--shell", window, capture=True)
    fields = dict(line.split("=", 1) for line in geometry.splitlines() if "=" in line)
    if (int(fields["WIDTH"]), int(fields["HEIGHT"])) != WINDOW or (int(fields["X"]), int(fields["Y"])) != (0, 0):
        raise RuntimeError("owned SDL window did not reach the requested size")
    print(f"VN_GUEST:input:resized:{fields}", flush=True)
    fixture.paint_and_verify("#2fdb2f", 15)
    fixture.paint_and_verify("#db2f2f", 15)
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        inner = [fixture.at(b":89", x, y) for x, y in ((220, 200), (620, 420), (1050, 500))]
        bars = [fixture.at(b":89", x, 360) for x in (80, 1200)]
        if all(pixel[0] >= 160 for pixel in inner) and all(max(pixel) <= 20 for pixel in bars):
            print(f"VN_GUEST:input:receiver-bars:{bars}:video:{inner}", flush=True)
            return
        time.sleep(0.25)
    raise RuntimeError(f"owned window did not display the expected pillarbox: {bars}, {inner}")


def source_mouse_nodes():
    result = {}
    for node in Path("/sys/class/input").glob("event*"):
        name = (node / "device" / "name").read_text(encoding="utf-8").strip()
        if name in {MOUSE_NAME, MOUSE_NAME + " (Absolute)"}:
            if name in result:
                raise RuntimeError(f"unexpected duplicate virtual source device: {name}")
            result[name] = Path("/dev/input") / node.name
    if len(result) != 2:
        raise RuntimeError(f"expected the two named guest-only Sunshine devices, found {result}")
    return result[MOUSE_NAME], result[MOUSE_NAME + " (Absolute)"]


def axis(fd, index):
    get_absolute = (2 << 30) | (ABS_INFO.size << 16) | (ord("E") << 8) | (0x40 + index)
    current, minimum, maximum, *_ = ABS_INFO.unpack(fcntl.ioctl(fd, get_absolute, b"\0" * ABS_INFO.size))
    if minimum != 0 or maximum < 1000:
        raise RuntimeError("unexpected Sunshine absolute mouse range")
    return current, maximum


class SourceMouse:
    def __init__(self, cleanup):
        relative, absolute = source_mouse_nodes()
        self.relative = os.open(relative, os.O_RDONLY | os.O_NONBLOCK)
        cleanup.callback(os.close, self.relative)
        self.absolute = os.open(absolute, os.O_RDONLY | os.O_NONBLOCK)
        cleanup.callback(os.close, self.absolute)
        self.fds = {self.relative, self.absolute}
        initial = [axis(self.absolute, index) for index in range(2)]
        self.position = [value for value, _ in initial]
        self.maximum = [maximum for _, maximum in initial]

    def collect(self, duration, observe=None):
        batches = []
        deadline = time.monotonic() + duration
        while (remaining := deadline - time.monotonic()) > 0:
            ready, _, _ = select.select(self.fds, (), (), remaining)
            for fd in ready:
                packet = os.read(fd, 64 * EVENT.size)
                for seconds, microseconds, kind, code, value in EVENT.iter_unpack(packet):
                    if observe is not None:
                        observe(seconds * 1000000 + microseconds, fd, kind, code, value)
                    if fd == self.absolute and kind == ABSOLUTE and code in (0, 1):
                        self.position[code] = value
                    if kind in (KEY, RELATIVE):
                        batches.append((fd, kind, code, value))
        return batches

    def source_position(self):
        return tuple(value * extent / maximum for value, extent, maximum in zip(self.position, SOURCE, self.maximum))

    def buttons(self, events):
        return [value for _, kind, code, value in events if kind == KEY and code == LEFT_BUTTON]


def verify(client_pid):
    window, size = own_receiver(client_pid)
    with ExitStack() as cleanup:
        mouse = SourceMouse(cleanup)
        fixture = FixtureVideo(cleanup, client_pid)
        fit_receiver(window, size, fixture)

        def deliver(*args):
            if (xdotool("getwindowpid", window, capture=True).strip() != str(client_pid)
                    or xdotool("getwindowfocus", capture=True).strip() != window):
                raise RuntimeError("owned virtual receiver window changed identity or lost focus")
            xdotool(*args)

        def pointer_position():
            pointer = xdotool("getmouselocation", "--shell", capture=True)
            fields = dict(line.split("=", 1) for line in pointer.splitlines() if "=" in line)
            return int(fields["X"]), int(fields["Y"])

        def move(x, y, check=True):
            deliver("mousemove", "--window", window, x, y)
            actual = pointer_position()
            if check and actual != (x, y):
                raise RuntimeError(f"guest pointer reached {actual} instead of {(x, y)}")
            return actual

        xdotool("windowfocus", "--sync", window)
        move(520, 270)
        start = time.monotonic()
        while time.monotonic() - start < 4:
            mouse.collect(0.25)
            x, y = mouse.source_position()
            if abs(x - 240) <= 3 and abs(y - 180) <= 3:
                break
        else:
            raise RuntimeError("the guest did not acquire absolute movement before the click test")
        mouse.collect(0.33)
        grid = tuple((x, y) for y in (1, 2, 3) for x in (1, 2, 3))
        for index, (x, y) in enumerate(grid, start=1):
            receiver_x = VIDEO[0] + VIDEO[2] * x // 4
            receiver_y = VIDEO[1] + VIDEO[3] * y // 4
            expected = (SOURCE[0] * x / 4, SOURCE[1] * y / 4)
            move(receiver_x, receiver_y)
            mouse.collect(0.4)
            deliver("click", 1)
            clicks = mouse.collect(0.55)
            position = mouse.source_position()
            if (mouse.buttons(clicks) != [1, 0] or any(
                    abs(actual - wanted) > 3 for actual, wanted in zip(position, expected)
            )):
                raise RuntimeError(f"guest target {index} received {position}, {mouse.buttons(clicks)}; expected {expected}")
            print(f"VN_GUEST:input:grid:{index}:{position[0]:.2f},{position[1]:.2f}:down-up", flush=True)
            source_x, source_y = position
            hit_column = round(4 * source_x / SOURCE[0])
            hit_row = round(4 * source_y / SOURCE[1])
            accepted = grid.index((hit_column, hit_row)) + 1
            color = ("#2fdb2f", "#2f2fdb", "#db2f2f")[(accepted - 1) % 3]
            sent, samples = fixture.paint_and_verify(color, 15)
            print(f"VN_GUEST:input:fixture-update:{accepted}:{sent}:{samples}", flush=True)

        move(80, 360, check=False)
        mouse.collect(0.35)
        initial_bar_pointer = pointer_position()
        print(f"VN_GUEST:input:stock-pointer-lock:requested80,360:actual{initial_bar_pointer}", flush=True)
        # Stock Moonlight's single-display fullscreen mode enables pointer confinement.
        # Its own guest-only shortcut allows us to deliver an actual pixel in the bar.
        deliver("key", "ctrl+alt+shift+l")
        time.sleep(0.5)
        forwarded_bars = []
        for x in (80, 1200):
            move(x, 360)
            mouse.collect(0.35)
            if pointer_position() != (x, 360):
                raise RuntimeError(f"the guest client moved the pointer before bar test {x}: {pointer_position()}")
            entry_position = mouse.source_position()
            deliver("click", 1)
            bar_buttons = mouse.buttons(mouse.collect(0.5))
            if bar_buttons not in ([], [0], [1, 0]):
                raise RuntimeError(f"bar {x} produced an unbalanced mouse transition: {bar_buttons}")
            outcome = "forwarded" if 1 in bar_buttons else "rejected"
            if 1 in bar_buttons:
                forwarded_bars.append(x)
            print(f"VN_GUEST:input:bar:{x}:{outcome}:source{entry_position}:buttons{bar_buttons}", flush=True)

        right_edge = VIDEO[0] + VIDEO[2]
        move(right_edge, 360)
        mouse.collect(0.35)
        outside = fixture.at(b":89", right_edge, 360)
        inside = fixture.at(b":89", right_edge - 1, 360)
        if pointer_position() != (right_edge, 360) or max(outside) > 20 or inside[0] < 160:
            raise RuntimeError(f"guest frame did not verify the first trailing bar pixel: {inside}, {outside}")
        print(f"VN_GUEST:input:trailing-edge-pixels:{inside}:{outside}", flush=True)
        deliver("click", 1)
        trailing = mouse.buttons(mouse.collect(0.5))
        if trailing not in ([], [0], [1, 0]):
            raise RuntimeError("trailing edge produced an unbalanced click")
        print("VN_GUEST:input:stock-trailing-edge:" + ("accepted" if 1 in trailing else "rejected"), flush=True)

        move(640, 360)
        mouse.collect(0.35)
        deliver("mousedown", 1)
        press = mouse.collect(0.4)
        try:
            move(80, 360)
            mouse.collect(0.35)
        finally:
            xdotool("mouseup", 1)
        release = mouse.collect(0.55)
        if mouse.buttons(press) != [1] or mouse.buttons(release) != [0]:
            raise RuntimeError("guest drag did not balance its release outside the video")
        print("VN_GUEST:input:release-outside:balanced", flush=True)

        move(640, 360)
        mouse.collect(0.4)
        for control, sign in ((4, 1), (5, -1)):
            deliver("click", control)
            ticks = [value for fd, kind, code, value in mouse.collect(0.55)
                     if fd == mouse.relative and kind == RELATIVE and code in (WHEEL, WHEEL_HIGH_RES)]
            if not ticks or any(value * sign <= 0 for value in ticks):
                raise RuntimeError(f"guest wheel {control} produced {ticks}")
            print(f"VN_GUEST:input:wheel:{ticks}", flush=True)
        if forwarded_bars:
            raise RuntimeError(f"confirmed bar interiors forwarded guest presses at {forwarded_bars}")


if __name__ == "__main__":
    verify(int(sys.argv[1]))
