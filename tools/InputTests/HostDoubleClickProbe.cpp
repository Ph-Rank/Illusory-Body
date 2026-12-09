// SPDX-License-Identifier: GPL-3.0-only
#include "../sunshine_host_lab/WindowPointer.h"

#include <windowsx.h>
#include <cstdio>
#include <initializer_list>
#include <stdexcept>
#include <vector>

namespace {

struct InputEvent {
    UINT message;
    WPARAM flags;
    LONG x;
    LONG y;
    bool operator==(const InputEvent&) const = default;
};

struct Scene {
    std::vector<InputEvent> buttons;
    bool selected = false;
    unsigned opened = 0;
};

void Require(bool condition, const char* error) {
    if (!condition) {
        throw std::runtime_error(error);
    }
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM state, LPARAM position) {
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(position);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto* scene = reinterpret_cast<Scene*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (scene && (message == WM_LBUTTONDOWN || message == WM_LBUTTONUP || message == WM_LBUTTONDBLCLK)) {
        scene->buttons.push_back({message, state, GET_X_LPARAM(position), GET_Y_LPARAM(position)});
        if (message == WM_LBUTTONDOWN) {
            scene->selected = true;
        } else if (message == WM_LBUTTONDBLCLK && scene->selected) {
            ++scene->opened;
        }
        return 0;
    }
    return DefWindowProcW(window, message, state, position);
}

void Drain(HWND window) {
    MSG message{};
    while (PeekMessageW(&message, window, 0, 0, PM_REMOVE)) {
        DispatchMessageW(&message);
    }
}

void Receipt(const char* route, Scene& scene, std::initializer_list<UINT> expected, unsigned opens) {
    std::vector<InputEvent> events;
    for (UINT message : expected) {
        events.push_back({message, message == WM_LBUTTONUP ? 0u : MK_LBUTTON, 120, 90});
    }
    Require(scene.buttons == events && scene.selected && scene.opened == opens,
        "button sequence or actual scene action differed");
    std::printf("%s %04x %04x %04x %04x  selected=%d opened=%u\n", route,
        scene.buttons[0].message, scene.buttons[1].message,
        scene.buttons[2].message, scene.buttons[3].message, scene.selected, scene.opened);
    scene = {};
}

}

int main() {
    Scene scene;
    HWND window = nullptr;
    try {
        Require(SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2),
            "cannot select PMv2 physical coordinates");
        const HWND foreground = GetForegroundWindow();
        const HWND focus = GetFocus();
        const HWND capture = GetCapture();
        POINT previousCursor{};
        Require(GetCursorPos(&previousCursor), "cannot sample physical pointer");
        WNDCLASSW cls{};
        cls.style = CS_DBLCLKS;
        cls.lpfnWndProc = WindowProc;
        cls.hInstance = GetModuleHandleW(nullptr);
        cls.lpszClassName = L"VnHostDoubleClickFixture";
        Require(RegisterClassW(&cls), "cannot register original double-click window");
        const int left = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int x = left - 500;
        const int y = GetSystemMetrics(SM_YVIRTUALSCREEN);
        window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, cls.lpszClassName,
            L"VN Host Double-Click Fixture", WS_POPUP | WS_VISIBLE, x, y, 240, 180,
            nullptr, nullptr, cls.hInstance, &scene);
        Require(window != nullptr && IsWindowVisible(window), "cannot create original offscreen window");
        RECT source{};
        Require(GetWindowRect(window, &source) && source.right <= left && GetForegroundWindow() == foreground,
            "fixture is outside the display and did not activate");

        {
            vn_lab::window_pointer host;
            Require(host.bind(window, {240, 180}, {240, 180}) && host.move(120, 90, 239, 179),
                "cannot map exact encoded source point");
            Require(host.button(1, true) && host.button(1, false) &&
                    host.button(1, true) && host.button(1, false), "host button routing rejected a packet");
            Drain(window);
            Receipt("host down/up packets", scene, {WM_LBUTTONDOWN, WM_LBUTTONUP, WM_LBUTTONDOWN, WM_LBUTTONUP}, 0);
        }
        Drain(window);
        Magpie::StreamingInput explicitDouble;
        for (UINT message : {WM_LBUTTONDOWN, WM_LBUTTONUP, WM_LBUTTONDBLCLK, WM_LBUTTONUP}) {
            Require(explicitDouble.HandleSourcePoint(window, {0, 0, 240, 180}, source,
                message, message == WM_LBUTTONUP ? 0 : MK_LBUTTON, {120, 90}), "core rejected explicit double-click");
        }
        Drain(window);
        Receipt("explicit WM_LBUTTONDBLCLK", scene, {WM_LBUTTONDOWN, WM_LBUTTONUP, WM_LBUTTONDBLCLK, WM_LBUTTONUP}, 1);
        explicitDouble.Cancel(nullptr);
        Drain(window);
        DestroyWindow(window);
        window = nullptr;

        POINT cursor{};
        Require(GetCursorPos(&cursor) && cursor.x == previousCursor.x && cursor.y == previousCursor.y &&
            GetCapture() == capture && GetFocus() == focus && GetForegroundWindow() == foreground,
            "cursor, focus or capture changed");
        std::puts("PASS: exact button sequence, scene action, unchanged cursor/focus/capture");
        return 0;
    } catch (const std::exception& error) {
        if (window) {
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            DestroyWindow(window);
        }
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
}