"""Verify that a receiver's virtual X11 display follows another display's colors."""

from contextlib import ExitStack
import ctypes as C
import os
import subprocess
import sys
import time


def x11_function(library, name, result, *args):
    function = getattr(library, name)
    function.restype = result
    function.argtypes = args
    return function


class FixtureVideo:
    def __init__(self, windows, client_pid, displays=(b":88", b":89")):
        xlib = C.CDLL("libX11.so.6")
        pointer, ulong, integer, unsigned = C.c_void_p, C.c_ulong, C.c_int, C.c_uint
        opened = x11_function(xlib, "XOpenDisplay", pointer, C.c_char_p)
        closed = x11_function(xlib, "XCloseDisplay", integer, pointer)
        self.root = x11_function(xlib, "XDefaultRootWindow", ulong, pointer)
        self.image = x11_function(xlib, "XGetImage", pointer, pointer, ulong,
                                  integer, integer, unsigned, unsigned, ulong, integer)
        self.pixel = x11_function(xlib, "XGetPixel", ulong, pointer, integer, integer)
        self.destroy = x11_function(xlib, "XDestroyImage", integer, pointer)
        self.gc = x11_function(xlib, "XDefaultGC", pointer, pointer, integer)
        self.set_ink = x11_function(xlib, "XSetForeground", integer, pointer, pointer, ulong)
        self.fill = x11_function(xlib, "XFillRectangle", integer, pointer, ulong, pointer,
                                 integer, integer, unsigned, unsigned)
        self.sync = x11_function(xlib, "XSync", integer, pointer, integer)
        self.client_pid = client_pid
        self.displays = {}
        for name in displays:
            display = opened(name)
            if not display:
                raise RuntimeError(f"cannot open virtual X11 display {name!r}")
            windows.callback(closed, display)
            self.displays[name] = display

    def at(self, name, x, y):
        display = self.displays[name]
        pixels = self.image(display, self.root(display), x, y, 1, 1, C.c_ulong(-1).value, 2)
        if not pixels:
            raise RuntimeError("XGetImage failed")
        try:
            value = self.pixel(pixels, 0, 0)
            return tuple((value >> bits) & 255 for bits in (16, 8, 0))
        finally:
            self.destroy(pixels)

    def mark_game_pointer(self, name, observed):
        """Draw an in-game cursor around the position observed on the remote input device."""
        x, y = map(round, observed)
        display = self.displays[name]
        root, brush = self.root(display), self.gc(display, 0)
        self.set_ink(display, brush, 0x00fef8)
        for dx in (-11, 11):
            for dy in (-11, 11):
                self.fill(display, root, brush, x + dx - 2, y + dy - 2, 5, 5)
        self.sync(display, 0)
        if self.at(name, x - 11, y - 11) != (0, 254, 248):
            raise RuntimeError("the game pointer was not drawn at the observed input position")
        return x, y

    def paint_and_verify(self, color, timeout):
        subprocess.run(
            ["xsetroot", "-display", ":88", "-solid", color], check=True, timeout=5,
        )
        expected = tuple(bytes.fromhex(color[1:]))
        sent = self.at(b":88", 320, 240)
        if sent != expected:
            raise RuntimeError(f"host's isolated fixture could not paint exact color: {sent}")
        channel = expected.index(max(expected))
        deadline = time.monotonic() + timeout
        samples = []
        while time.monotonic() < deadline:
            os.kill(self.client_pid, 0)
            samples = [self.at(b":89", x, y) for x, y in ((360, 290), (500, 360), (600, 430))]
            if all(rgb[channel] >= 130 and rgb[channel] - max(c for i, c in enumerate(rgb) if i != channel) >= 65
                   for rgb in samples):
                return sent, samples
            time.sleep(0.25)
        raise RuntimeError(f"receiver never reached channel {channel} at all pixels: {samples}")


def verify(client_pid):
    with ExitStack() as windows:
        fixture = FixtureVideo(windows, client_pid)
        for index, color in enumerate(("#db2f2f", "#2fdb2f", "#2f2fdb", "#db2f2f")):
            sent, samples = fixture.paint_and_verify(color, 90 if index == 0 else 15)
            print(f"VN_GUEST:pixels:{sent}:{samples}", flush=True)


if __name__ == "__main__":
    verify(int(sys.argv[1]))
