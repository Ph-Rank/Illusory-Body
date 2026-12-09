"""Physical input used by desktop probes after identifying an original fixture HWND."""
import ctypes as C
from ctypes import wintypes as W
import time

from run_fixture import bind, foreground_window, get_property, window_pid


class KeyboardInput(C.Structure):
    _fields_ = [("key", W.WORD), ("scan", W.WORD), ("flags", W.DWORD),
                ("time", W.DWORD), ("extra", C.c_size_t)]


class MouseInput(C.Structure):
    _fields_ = [("dx", W.LONG), ("dy", W.LONG), ("data", W.DWORD), ("flags", W.DWORD),
                ("time", W.DWORD), ("extra", C.c_size_t)]


class InputData(C.Union):
    _fields_ = [("key", KeyboardInput), ("mouse", MouseInput)]


class HardwareInput(C.Structure):
    _fields_ = [("type", W.DWORD), ("data", InputData)]


send_input = bind("SendInput", W.UINT, W.UINT, C.POINTER(HardwareInput), C.c_int)
map_key = bind("MapVirtualKeyW", W.UINT, W.UINT, W.UINT)
key_state = bind("GetAsyncKeyState", W.SHORT, C.c_int)
system_metric = bind("GetSystemMetrics", C.c_int, C.c_int)
point_window = bind("WindowFromPoint", W.HWND, W.POINT)
physical_cursor = bind("GetPhysicalCursorPos", W.BOOL, C.POINTER(W.POINT))
window_ancestor = bind("GetAncestor", W.HWND, W.HWND, W.UINT)
window_class = bind("GetClassNameW", C.c_int, W.HWND, W.LPWSTR, C.c_int)


def input_surface_at(source, surface, x, y):
    hit = window_ancestor(point_window(W.POINT(x, y)), 2)
    if not hit or foreground_window() != source:
        return None
    if hit == (surface or source):
        return hit
    # During a projected action the registered renderer's input window can
    # cover the same visible picture. Never address an unrelated overlay.
    if surface and get_property(surface, "VN.PresentationReady") == source and window_pid(hit) == window_pid(surface):
        name = C.create_unicode_buffer(96)
        if window_class(hit, name, len(name)) and name.value == "VN_Upscaler_PointerSurface":
            return hit
    return None


def _send(event):
    if send_input(1, C.byref(event), C.sizeof(event)) != 1:
        raise RuntimeError("Windows rejected the scoped test input")


def press_game_key(source, key, modifiers=()):
    if foreground_window() != source or any(key_state(vk) < 0 for vk in (key, 16, 17, 18, 91, 92)):
        raise RuntimeError("Keyboard input would leave the original scene or modify an existing chord")
    def transition(vk, extra):
        scan = map_key(vk, 4)  # MAPVK_VK_TO_VSC_EX includes the prefix for extended keys.
        flags = 1 if (scan >> 8) == 0xE0 else 0
        _send(HardwareInput(1, InputData(key=KeyboardInput(key=vk, scan=scan & 255, flags=flags | extra))))
    pressed = []
    try:
        for vk in (*modifiers, key):
            if foreground_window() != source:
                raise RuntimeError("The original scene lost the keyboard")
            transition(vk, 0)
            pressed.append(vk)
        time.sleep(0.10)
    finally:
        for vk in reversed(pressed):
            transition(vk, 2)


def mouse_transition(flags, data=0):
    _send(HardwareInput(0, InputData(mouse=MouseInput(flags=flags, data=data))))


def absolute_game_pointer(source, x, y, *, surface=None, flags=0, data=0, extra=0):
    """Point at the foreground fixture or its validated scaler surface using one OS packet."""
    if not input_surface_at(source, surface, x, y):
        raise RuntimeError("Absolute pointer input would miss the verified foreground fixture surface")
    left, top, width, height = (system_metric(i) for i in (76, 77, 78, 79))
    if not (0 <= x - left < width and 0 <= y - top < height):
        raise ValueError("Point is outside the virtual desktop")
    # Windows resolves a normalized 16-bit coordinate to a pixel bucket.
    # Select that bucket's centre, including on monitors left of the primary.
    nx = ((2 * (x - left) + 1) * 65536) // (2 * width)
    ny = ((2 * (y - top) + 1) * 65536) // (2 * height)
    _send(HardwareInput(0, InputData(mouse=MouseInput(dx=nx, dy=ny, flags=0xC001 | flags,
                                                    data=data & 0xffffffff, extra=extra))))
    return [nx, ny]


def picture_point(client_point, client_size, picture):
    """Independently select the output pixel nearest a known original client pixel."""
    return tuple(origin + round(pos * (end - origin - 1) / (span - 1)) if span > 1 else (origin + end - 1) // 2
                 for pos, span, origin, end in zip(client_point, client_size, picture[:2], picture[2:], strict=True))


def point_on_picture(source, output, point):
    """Wait for the app to finish handling the hover before pressing its picture."""
    absolute_game_pointer(source, *point, surface=output)
    arrived = time.monotonic()
    until = arrived + .85
    observed = None
    while time.monotonic() < until:
        if foreground_window() != source:
            raise RuntimeError("The authored scene lost focus")
        current = W.POINT()
        if physical_cursor(C.byref(current)):
            observed = (current.x, current.y)
        # Wait through one scheduled hover, which can temporarily own the real cursor.
        if (time.monotonic() - arrived > .10 and observed == tuple(point) and
                input_surface_at(source, output, *point) == output):
            return
        time.sleep(.007)
    raise RuntimeError(f"The cursor did not settle at {point} on the picture, last observed at {observed}")


def projected_mouse_sequence(source, output, point, actions):
    if not get_property(output, "VN.ProjectedInput"):
        raise RuntimeError("The verified picture has no projected input")
    if any(key_state(key) < 0 for key in (1, 2, 4)):
        raise RuntimeError("A physical button is already held")
    release = None
    try:
        for index, (flags, data) in enumerate(actions):
            if not index:
                absolute_game_pointer(source, *point, surface=output, flags=flags, data=data)
            elif input_surface_at(source, output, *point):
                mouse_transition(flags, data)
            else:
                raise RuntimeError("The verified picture changed during input")
            if flags in (2, 8, 0x20):
                release = (flags << 1, data)
                time.sleep(.045)
            elif release and flags == release[0]:
                release = None
    finally:
        if release:
            mouse_transition(*release)
