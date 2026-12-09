// SPDX-License-Identifier: GPL-3.0-only
#include "WindowPointer.h"

#include <array>
#include <cstdint>

namespace vn_lab {
namespace {

class physical_dpi final {
public:
    physical_dpi() : _prior(SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {}
    ~physical_dpi() {
        if (_prior) {
            SetThreadDpiAwarenessContext(_prior);
        }
    }
    explicit operator bool() const noexcept { return _prior != nullptr; }

private:
    DPI_AWARENESS_CONTEXT _prior;
};

struct mouse_button {
    UINT down;
    UINT up;
    WORD flag;
    WORD side = 0;
};

constexpr std::array buttons{
    mouse_button{WM_LBUTTONDOWN, WM_LBUTTONUP, MK_LBUTTON},
    mouse_button{WM_MBUTTONDOWN, WM_MBUTTONUP, MK_MBUTTON},
    mouse_button{WM_RBUTTONDOWN, WM_RBUTTONUP, MK_RBUTTON},
    mouse_button{WM_XBUTTONDOWN, WM_XBUTTONUP, MK_XBUTTON1, XBUTTON1},
    mouse_button{WM_XBUTTONDOWN, WM_XBUTTONUP, MK_XBUTTON2, XBUTTON2},
};

LONG to_encoded(short coordinate, short last, LONG extent) noexcept {
    if (coordinate < 0) {
        return -1;
    }
    if (coordinate > last) {
        return extent;
    }
    return LONG((std::int64_t(coordinate) * (extent - 1) + last / 2) / last);
}

}

window_pointer::~window_pointer() {
    reset();
}

bool window_pointer::bind(HWND verified_source, SIZE capture, SIZE encoding,
                          const Magpie::VnSharedViewportInfo* published) noexcept {
    reset();
    const physical_dpi dpi;
    const auto content = exact_encoded_viewport(capture, encoding);
    if (!dpi || !content || !verified_source || !GetWindowThreadProcessId(verified_source, &_pid)) {
        return false;
    }
    _process = OpenProcess(SYNCHRONIZE, FALSE, _pid);
    _window = verified_source;
    const auto client = client_screen();
    if (!client) {
        reset();
        return false;
    }
    _client = {client->right - client->left, client->bottom - client->top};
    if (!valid_video_extent(_client)) {
        reset();
        return false;
    }
    if (published) {
        const RECT crop = published->captured;
        if (published->source != _window || published->sourcePid != _pid || published->client.cx != _client.cx ||
            published->client.cy != _client.cy || crop.left < 0 || crop.top < 0 || crop.right > _client.cx ||
            crop.bottom > _client.cy || crop.right <= crop.left || crop.bottom <= crop.top) {
            reset();
            return false;
        }
        _capture = crop;
    } else {
        if (std::int64_t(_client.cx) * capture.cy != std::int64_t(_client.cy) * capture.cx) {
            reset();
            return false;
        }
        _capture = {0, 0, _client.cx, _client.cy};
    }
    _content = *content;
    _encoding = encoding;
    return true;
}

void window_pointer::reset() noexcept {
    leave();
    if (_process) {
        CloseHandle(_process);
        _process = nullptr;
    }
    _window = nullptr;
    _pid = 0;
}

void window_pointer::leave() noexcept {
    const physical_dpi dpi;
    if (dpi && owns_window()) {
        _route.Cancel(nullptr);
    } else {
        _route = {};
    }
    _point.reset();
    _buttons = 0;
}

bool window_pointer::owns_window() const noexcept {
    DWORD current_pid = 0;
    return _window && _process && WaitForSingleObject(_process, 0) == WAIT_TIMEOUT &&
        GetAncestor(_window, GA_ROOT) == _window && GetWindowThreadProcessId(_window, &current_pid) &&
        current_pid == _pid;
}

std::optional<RECT> window_pointer::client_screen() const noexcept {
    RECT client{};
    if (!owns_window() || !IsWindowVisible(_window) || IsIconic(_window) || !GetClientRect(_window, &client)) {
        return std::nullopt;
    }
    POINT first{client.left, client.top};
    POINT past{client.right, client.bottom};
    if (!ClientToScreen(_window, &first) || !ClientToScreen(_window, &past)) {
        return std::nullopt;
    }
    return RECT{first.x, first.y, past.x, past.y};
}

bool window_pointer::route(UINT message, WPARAM buttons_and_data) noexcept {
    const physical_dpi dpi;
    const auto client = dpi ? client_screen() : std::nullopt;
    if (!client || client->right - client->left != _client.cx || client->bottom - client->top != _client.cy) {
        leave();
        return false;
    }
    const RECT cropped{client->left + _capture.left, client->top + _capture.top,
                       client->left + _capture.right, client->top + _capture.bottom};
    return _point && _route.HandleSourcePoint(_window, _content, cropped, message, buttons_and_data, *_point);
}

bool window_pointer::move(short x, short y, short last_x, short last_y) noexcept {
    if (!_window || last_x <= 0 || last_y <= 0) {
        leave();
        return false;
    }
    _point = POINT{to_encoded(x, last_x, _encoding.cx), to_encoded(y, last_y, _encoding.cy)};
    return route(WM_MOUSEMOVE, _buttons);
}

bool window_pointer::button(unsigned number, bool down) noexcept {
    if (!_point || number == 0 || number > buttons.size()) {
        return false;
    }
    const auto& button = buttons[number - 1];
    if (bool(_buttons & button.flag) == down) {
        return false;
    }
    if (down) {
        _buttons |= button.flag;
    } else {
        _buttons &= ~WPARAM(button.flag);
    }
    return route(down ? button.down : button.up, MAKEWPARAM(_buttons, button.side));
}

bool window_pointer::wheel(short delta, bool horizontal) noexcept {
    if (!_point || !delta) {
        return false;
    }
    return route(horizontal ? WM_MOUSEHWHEEL : WM_MOUSEWHEEL, MAKEWPARAM(_buttons, static_cast<WORD>(delta)));
}

}
