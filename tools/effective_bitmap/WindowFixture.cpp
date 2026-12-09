// SPDX-License-Identifier: GPL-3.0-only
// Owned, nonactivating WGC fixture. Its captured texture is exact point-scaled SDR.
#include <Windows.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>

namespace {

constexpr UINT ChangeFixture = WM_APP + 42;
constexpr LONG Width = 320;
constexpr LONG Height = 240;
constexpr wchar_t ClassName[] = L"VN_EffectiveBitmapFixture";
struct Pixel {
    uint8_t b;
    uint8_t g;
    uint8_t r;
    uint8_t a = 255;
};
std::array<Pixel, Width * Height> frame;

void Prepare(bool damaged) {
    for (LONG y = 0; y < Height; ++y) {
        for (LONG x = 0; x < Width; ++x) {
            const LONG u = x / 2;
            const LONG v = y / 2;
            Pixel color{uint8_t(16 + (u * 7 + v * 3) % 215), uint8_t(12 + (u * 5 + v * 7) % 217),
                        uint8_t(9 + (u * 9 + v * 11) % 213)};
            if (u >= 12 && u < 150 && v >= 70 && v < 113) {
                const bool ink = u >= 22 && u < 134 && v >= 77 && v < 105 &&
                    (u % 8 != 0) && ((3 * u + v + u / 8) % 9 < 3);
                color = ink ? Pixel{194, 225, 235} : Pixel{43, 33, 25};
            }
            if (damaged && x == 87 && y == 167) {
                color.r = uint8_t(color.r ^ 63);
            }
            frame[size_t(y) * Width + x] = color;
        }
    }
}

LRESULT CALLBACK Proc(HWND window, UINT message, WPARAM state, LPARAM parameter) {
    switch (message) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_ERASEBKGND:
        return 1;
    case ChangeFixture:
        if (state <= 1) {
            Prepare(state != 0);
            InvalidateRect(window, nullptr, FALSE);
            UpdateWindow(window);
            GdiFlush();
            return 1;
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT painting{};
        HDC dc = BeginPaint(window, &painting);
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = Width;
        info.bmiHeader.biHeight = -Height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        SetDIBitsToDevice(dc, 0, 0, Width, Height, 0, 0, 0, Height, frame.data(), &info, DIB_RGB_COLORS);
        EndPaint(window, &painting);
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, state, parameter);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) {
        std::cerr << "Usage: BitmapWindowFixture <scoped ready JSON file>\n";
        return 2;
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSW name{};
    name.hInstance = instance;
    name.lpszClassName = ClassName;
    name.lpfnWndProc = Proc;
    if (!RegisterClassW(&name)) {
        return 3;
    }
    Prepare(false);
    RECT desktop{};
    POINT pointer{};
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &desktop, 0) || !GetPhysicalCursorPos(&pointer) ||
        desktop.right - desktop.left < Width + 56 || desktop.bottom - desktop.top < Height + 56) {
        return 3;
    }
    const RECT preferred{desktop.left + 28, desktop.top + 28, desktop.left + 28 + Width, desktop.top + 28 + Height};
    const RECT alternate{desktop.right - 28 - Width, desktop.bottom - 28 - Height, desktop.right - 28, desktop.bottom - 28};
    const RECT placement = PtInRect(&preferred, pointer) ? alternate : preferred;
    if (PtInRect(&placement, pointer)) {
        return 3;
    }
    const HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, ClassName,
        L"VN Effective Bitmap Fixture", WS_POPUP, placement.left, placement.top, Width, Height, nullptr, nullptr, instance, nullptr);
    if (!window) {
        return 3;
    }
    ShowWindow(window, SW_SHOWNOACTIVATE);
    UpdateWindow(window);
    GdiFlush();
    {
        std::ofstream status(std::filesystem::path(argv[1]), std::ios::binary);
        status << "{\"hwnd\":" << reinterpret_cast<uintptr_t>(window) << ",\"pid\":" << GetCurrentProcessId()
               << ",\"width\":" << Width << ",\"height\":" << Height << "}\n";
        if (!status) {
            DestroyWindow(window);
            return 4;
        }
    }
    MSG event{};
    while (GetMessageW(&event, nullptr, 0, 0) > 0) {
        TranslateMessage(&event);
        DispatchMessageW(&event);
    }
}
