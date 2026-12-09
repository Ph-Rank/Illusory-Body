"""Generate native Windows touch frames confined to a foreground, self-authored test scene."""
import ctypes as C
from ctypes import wintypes as W
import time

from fixture_input import point_window, window_ancestor
from run_fixture import bind, foreground_window


class PointerInfo(C.Structure):
    _fields_ = [
        ("type", W.DWORD), ("id", W.DWORD), ("frame", W.DWORD), ("flags", W.DWORD),
        ("device", W.HANDLE), ("window", W.HWND),
        ("pixel", W.POINT), ("himetric", W.POINT), ("raw_pixel", W.POINT), ("raw_himetric", W.POINT),
        ("time", W.DWORD), ("history", W.DWORD), ("data", W.LONG), ("keys", W.DWORD),
        ("performance_count", C.c_uint64), ("button", W.DWORD),
    ]


class TouchInfo(C.Structure):
    _fields_ = [
        ("pointer", PointerInfo), ("flags", W.DWORD), ("mask", W.DWORD),
        ("area", W.RECT), ("raw_area", W.RECT), ("orientation", W.DWORD), ("pressure", W.DWORD),
    ]


initialize_touch = bind("InitializeTouchInjection", W.BOOL, W.DWORD, W.DWORD)
inject_touch = bind("InjectTouchInput", W.BOOL, W.DWORD, C.POINTER(TouchInfo))
DOWN = 0x10000 | 0x2 | 0x4
MOVE = 0x20000 | 0x2 | 0x4
UP = 0x40000
CANCELED = 0x8000


def start_touch():
    if not initialize_touch(2, 3):  # Up to two contacts, no touch feedback drawing.
        raise C.WinError(C.get_last_error())


def _frame(positions, flags):
    contacts = (TouchInfo * len(positions))()
    for index, (x, y) in enumerate(positions):
        contact = contacts[index]
        contact.pointer.type = 2  # PT_TOUCH
        contact.pointer.id = index
        contact.pointer.flags = flags
        contact.pointer.pixel = W.POINT(x, y)
        contact.mask = 1  # TOUCH_MASK_CONTACTAREA
        contact.area = W.RECT(x - 2, y - 2, x + 2, y + 2)
    for _ in range(5):
        if inject_touch(len(contacts), contacts):
            return
        error = C.get_last_error()
        if error != 21:  # ERROR_NOT_READY permits retrying the same frame.
            raise RuntimeError(f"Windows rejected touch frame {flags:#x} at {positions}: {C.WinError(error)}")
        time.sleep(0.004)
    raise C.WinError(21)


def gesture(source, target, steps, *, cancel=False, drag_canvas=None, after_down=None):
    """Send one or two simultaneous contacts along equal-length physical screen paths."""
    if not target or not steps or len(steps[0]) not in (1, 2) or any(len(p) != len(steps[0]) for p in steps):
        raise ValueError("A touch gesture needs one or two continuous paths")

    def within(positions, continuing):
        if foreground_window() != source:
            raise RuntimeError("The original fixture lost foreground")
        for x, y in positions:
            under = window_ancestor(point_window(W.POINT(x, y)), 2)
            if under != target and not (continuing and drag_canvas and under == drag_canvas):
                raise RuntimeError(f"Contact at ({x}, {y}) would leave the verified window")

    held = None
    try:
        for index, positions in enumerate(steps):
            within(positions, index != 0)
            _frame(positions, DOWN if index == 0 else MOVE)
            held = positions
            time.sleep(0.035)
            if index == 0 and after_down:
                after_down()
        # Windows requires the release at exactly the location of the last update.
        within(held, True)
        _frame(held, MOVE)
        time.sleep(0.018)
        _frame(held, UP | (CANCELED if cancel else 0))
        held = None
    finally:
        if held is not None:
            try:
                _frame(held, UP | CANCELED)
            except RuntimeError:
                # A previously rejected Win32 frame may already have canceled every contact.
                pass
