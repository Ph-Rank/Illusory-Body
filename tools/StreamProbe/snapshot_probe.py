"""Validate the snapshot rectangle picker against the original local fixture."""

import argparse
import ctypes as C
import ctypes.wintypes as W
import json
import time

import stream_probe as probe


PICKER_CLASS = "VN_Upscaler_DialoguePicker"
PICKER_TITLES = {"Choose dialogue rectangle", "框选对白区域"}
CROP_TITLES = {"Crop source image", "裁剪源画面"}
CONTROL_CLASS = "VN_Upscaler_Control"
PICK_COMMAND = 105
CROP_COMMAND = 107
WM_COMMAND = 0x0111
WM_GETTEXT = 0x000D
WM_KEYDOWN = 0x0100
VK_RETURN = 0x0D

user32 = probe.user32
gdi32 = C.WinDLL("gdi32", use_last_error=True)
find_top = probe.bind(user32, "FindWindowW", W.HWND, W.LPCWSTR, W.LPCWSTR)
get_owner = probe.bind(user32, "GetWindow", W.HWND, W.HWND, W.UINT)
get_window_dpi = probe.bind(user32, "GetDpiForWindow", W.UINT, W.HWND)
get_dc = probe.bind(user32, "GetDC", W.HDC, W.HWND)
release_dc = probe.bind(user32, "ReleaseDC", C.c_int, W.HWND, W.HDC)
get_pixel = probe.bind(gdi32, "GetPixel", W.COLORREF, W.HDC, C.c_int, C.c_int)
get_message_text = probe.bind(
    user32, "SendMessageTimeoutW", C.c_size_t, W.HWND, W.UINT, W.WPARAM, W.LPARAM,
    W.UINT, W.UINT, C.POINTER(C.c_size_t),
)


def wait_for(predicate, label):
    deadline = time.monotonic() + 6
    while time.monotonic() < deadline:
        result = predicate()
        if result:
            return result
        time.sleep(0.05)
    raise RuntimeError(f"timeout waiting for {label}")


def picker_image_bounds(window):
    rect = W.RECT()
    probe.win_check(probe.get_client_rect(window, C.byref(rect)), "GetClientRect picker")
    margin = (12 * get_window_dpi(window) + 48) // 96
    width = rect.right - 2 * margin
    height = rect.bottom - 5 * margin
    # Our fixture capture is 800×600. Fit the pixel dimensions into the pane.
    if width * 600 > height * 800:
        fitted_width = (height * 800 + 300) // 600
        fitted_height = height
    else:
        fitted_width = width
        fitted_height = (width * 600 + 400) // 800
    x = margin + (width - fitted_width) // 2
    y = margin + (height - fitted_height) // 2
    return probe.geometry((x, y, x + fitted_width, y + fitted_height))


def colored_samples(window, image):
    context = get_dc(window)
    probe.win_check(context, "GetDC picker")
    try:
        color_count = 0
        for j in range(1, 8):
            for i in range(1, 8):
                x = image[0] + (image[2] - image[0]) * i // 8
                y = image[1] + (image[3] - image[1]) * j // 8
                color = get_pixel(context, x, y)
                if color == 0xFFFFFFFF:
                    continue
                rgb = ((color >> shift) & 0xFF for shift in (0, 8, 16))
                red, green, blue = rgb
                color_count += max(red, green, blue) - min(red, green, blue) > 12
        return color_count
    finally:
        release_dc(window, context)


def editor_state(panel):
    editors = []
    previous = None
    while edit := probe.find_child(panel, previous, "Edit", None):
        previous = edit
        text = C.create_unicode_buffer(32)
        size = C.c_size_t()
        probe.win_check(
            get_message_text(edit, WM_GETTEXT, len(text), C.addressof(text), 2, 1000, C.byref(size)),
            "read normalized coordinate edit control",
        )
        editors.append((probe.client_bounds(edit)[0], float(text.value)))
    probe.require(len(editors) == 4, f"expected four coordinate edits, got {len(editors)}")
    return [value for _, value in sorted(editors)]


def crop_outline(picker, image):
    x = (image[0] + image[2]) // 2
    height = image[3] - image[1]
    top = image[1] + (height + 4) // 8 + 1
    bottom = image[1] + (7 * height + 4) // 8 - 2
    context = get_dc(picker)
    probe.win_check(context, "GetDC crop picker")
    try:
        return [get_pixel(context, x, y) for y in (top, bottom)]
    finally:
        release_dc(picker, context)


def run_synthetic_picker(scaler_exe, fixture_exe, report, suggest_crop=False):
    scaler = probe.locate_scaler(scaler_exe)
    scaler_pid = probe.window_pid(scaler)
    fixture = probe.get_property(scaler, "Magpie.SrcHWND")
    probe.require(
        fixture and probe.window_string(probe.get_class, fixture) == probe.FIXTURE_CLASS
        and probe.window_image(fixture).samefile(fixture_exe),
        "snapshot source does not match original fixture",
    )
    control = find_top(CONTROL_CLASS, None)
    probe.require(control and probe.window_pid(control) == scaler_pid, "snapshot control is not exact candidate")

    config = scaler_exe.parent / "config" / "vn-profiles.json"
    original_profile = config.read_bytes() if config.exists() else None
    command = CROP_COMMAND if suggest_crop else PICK_COMMAND
    before = None if suggest_crop else editor_state(control)
    probe.win_check(probe.post_message(control, WM_COMMAND, command, 0), "request fixture snapshot")
    allowed_titles = CROP_TITLES if suggest_crop else PICKER_TITLES

    def visible_owned_picker():
        handle = find_top(PICKER_CLASS, None)
        if not handle or probe.window_pid(handle) != scaler_pid:
            return None
        title = probe.window_string(probe.get_title, handle)
        visible = bool(probe.is_visible(handle))
        owner = get_owner(handle, 4)
        report["observed_picker_identity"] = {
            "title": title, "visible": visible, "owner": owner, "expected_owner": control,
        }
        return handle if title in allowed_titles and visible and owner == control else None

    picker = wait_for(visible_owned_picker, "the candidate's exact snapshot picker")
    image = picker_image_bounds(picker)
    width, height = image[2] - image[0], image[3] - image[1]
    center = W.POINT(image[0] + width // 2, image[1] + height // 2)
    probe.win_check(probe.client_to_screen(picker, C.byref(center)), "map picker center to screen")
    report.update(picker_hwnd=picker, image_client_rect=image, before_percent=before)
    try:
        wait_for(lambda: probe.window_from_point(center) == picker, "the selectable image above the scaler")
    finally:
        report["center_hit_is_picker"] = probe.window_from_point(center) == picker
    report["colored_samples"] = wait_for(
        lambda: count if (count := colored_samples(picker, image)) >= 12 else None,
        "visible copied fixture colors",
    )

    if suggest_crop:
        yellow = 0x0048D7FF
        before_edges = crop_outline(picker, image)
        probe.require(before_edges != [yellow, yellow], "suggested outline should not exist before B")
        probe.win_check(probe.post_message(picker, WM_KEYDOWN, ord("B"), 1), "suggest visible dark bars")
        wait_for(lambda: crop_outline(picker, image) == [yellow, yellow], "outline at both exact eighth-frame edges")
        report.update(actual_outline=crop_outline(picker, image), expected_crop=[0.0, 0.125, 1.0, 0.875])
        probe.win_check(probe.post_message(picker, WM_KEYDOWN, VK_RETURN, 1), "apply the suggested crop")
        wait_for(lambda: not probe.is_window(picker), "suggested crop confirmation")
        current_profile = config.read_bytes() if config.exists() else None
        report["profile_unchanged_without_save"] = current_profile == original_profile
        probe.require(report["profile_unchanged_without_save"], "crop unexpectedly saved disk profile")
        return

    # Exercise the normal picker event paths with an explicitly directed drag
    # and Enter. Do not move the system cursor or send keyboard input globally.
    begin = (width // 10, height * 7 // 10)
    end = (width * 17 // 20, height * 93 // 100)
    for message, flags, position in (
        (probe.WM_LBUTTONDOWN, 1, begin),
        (probe.WM_MOUSEMOVE, 1, end),
        (probe.WM_LBUTTONUP, 0, end),
    ):
        packet = probe.packed((image[0] + position[0], image[1] + position[1]))
        probe.win_check(probe.post_message(picker, message, flags, packet), "post fixture picker drag")
    probe.win_check(probe.post_message(picker, WM_KEYDOWN, VK_RETURN, 1), "apply picker rectangle")
    wait_for(lambda: not probe.is_window(picker), "applied picker dismissal")
    after = editor_state(control)
    expected = [
        100.0 * begin[0] / width,
        100.0 * begin[1] / height,
        100.0 * (end[0] + 1) / width,
        100.0 * (end[1] + 1) / height,
    ]
    report.update(observed_percent=after, expected_percent=expected)
    probe.require(all(abs(a - b) <= 0.002 for a, b in zip(after, expected)), "picker did not apply dragged rectangle")
    current_profile = config.read_bytes() if config.exists() else None
    report["profile_unchanged_without_save"] = current_profile == original_profile
    probe.require(report["profile_unchanged_without_save"], "picker unexpectedly saved disk profile")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scaler-exe", required=True)
    parser.add_argument("--fixture-exe", required=True)
    parser.add_argument("--output", required=True, help="New JSON file within the E: test directory")
    parser.add_argument("--suggest-crop", action="store_true")
    args = parser.parse_args()
    output = probe.drive_e_path(args.output, existing=False)
    report = {"status": "failed", "test": ("snapshot black-border proposal" if args.suggest_crop
                                           else "local snapshot picker and synthetic dialog selection")}
    with output.open("x", encoding="utf-8") as stream:
        try:
            probe.win_check(probe.set_thread_dpi(W.HANDLE(-4)), "SetThreadDpiAwarenessContext")
            run_synthetic_picker(
                probe.drive_e_path(args.scaler_exe, existing=True),
                probe.drive_e_path(args.fixture_exe, existing=True),
                report, args.suggest_crop,
            )
            report["status"] = "pass"
        except (RuntimeError, OSError, ValueError) as error:
            report["error"] = str(error)
        serialized = json.dumps(report, ensure_ascii=False, indent=2)
        stream.write(serialized + "\n")
        print(serialized)
    return 0 if report["status"] == "pass" else 1


if __name__ == "__main__":
    raise SystemExit(main())
