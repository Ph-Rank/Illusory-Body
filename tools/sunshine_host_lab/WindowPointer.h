// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "EncoderGeometry.h"
#include "StreamingInput.h"
#include "VnSharedViewport.h"

namespace vn_lab {

bool read_pointer_layout(HWND source, Magpie::VnSharedTextureInfo& texture, Magpie::VnSharedViewportInfo& viewport) noexcept;

// One paired transport controls one explicitly verified original window.
// The caller serializes packets and supplies the actual host-video geometry.
class window_pointer final {
public:
    window_pointer() = default;
    ~window_pointer();
    window_pointer(const window_pointer&) = delete;
    window_pointer& operator=(const window_pointer&) = delete;

    bool bind(HWND verified_source, SIZE capture, SIZE encoding,
              const Magpie::VnSharedViewportInfo* published = nullptr) noexcept;
    void reset() noexcept;
    void leave() noexcept;
    bool move(short x, short y, short last_x, short last_y) noexcept;
    bool button(unsigned number, bool down) noexcept;
    bool wheel(short delta, bool horizontal) noexcept;
    bool bound() const noexcept { return _window != nullptr; }
    HWND source() const noexcept { return _window; }

private:
    bool owns_window() const noexcept;
    std::optional<RECT> client_screen() const noexcept;
    bool route(UINT message, WPARAM buttons) noexcept;

    Magpie::StreamingInput _route;
    HWND _window = nullptr;
    HANDLE _process = nullptr;
    DWORD _pid = 0;
    SIZE _client{};
    SIZE _encoding{};
    RECT _content{};
    RECT _capture{};
    std::optional<POINT> _point;
    WPARAM _buttons = 0;
};

}
