// SPDX-License-Identifier: GPL-3.0-only
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11_1.h>
#include <dcomp.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace {

using Microsoft::WRL::ComPtr;
constexpr wchar_t SourceClass[] = L"VnDCompProbe.Source";
constexpr wchar_t ChildClass[] = L"VnDCompProbe.Child";
constexpr wchar_t OverlayClass[] = L"VnDCompProbe.Overlay";
constexpr COLORREF SourceColor = RGB(220, 48, 28);
constexpr COLORREF ChildColor = RGB(186, 96, 40);
constexpr BYTE VisualRed = 20, VisualGreen = 178, VisualBlue = 224;
constexpr COLORREF VisualColor = RGB(VisualRed, VisualGreen, VisualBlue);

void Require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void RequireSuccess(HRESULT result, const char* message) {
    if (FAILED(result)) {
        std::fprintf(stderr, "%s failed with 0x%08lx\n", message, static_cast<unsigned long>(result));
        throw std::runtime_error(message);
    }
}

struct WindowSetup {
    bool source;
    bool allowActivation;
    bool clickThrough;
    bool ncTransparent;
    bool useDcomp;
};

class DCompVisual {
public:
    DCompVisual(HWND window, UINT width, UINT height) : _width(width), _height(height) {
        ComPtr<ID3D11DeviceContext> context;
        RequireSuccess(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            nullptr, 0, D3D11_SDK_VERSION, &_device, nullptr, &context), "D3D11CreateDevice");
        RequireSuccess(context.As(&_context), "ID3D11DeviceContext1");
        RequireSuccess(DCompositionCreateDevice3(_device.Get(), IID_PPV_ARGS(&_composition)),
            "DCompositionCreateDevice3");
        RequireSuccess(_composition->CreateTargetForHwnd(window, TRUE, &_target), "CreateTargetForHwnd");
        RequireSuccess(_composition->CreateVisual(&_visual), "CreateVisual");
        RequireSuccess(_composition->CreateVirtualSurface(width, height, DXGI_FORMAT_B8G8R8A8_UNORM,
            DXGI_ALPHA_MODE_PREMULTIPLIED, &_surface), "CreateVirtualSurface");
        RequireSuccess(_visual->SetContent(_surface.Get()), "SetContent");
        RequireSuccess(_target->SetRoot(_visual.Get()), "SetRoot");
        Redraw(width, height);
    }

    void Redraw(UINT width, UINT height) {
        if (!width || !height) return;
        if (width != _width || height != _height) {
            RequireSuccess(_surface->Resize(width, height), "Resize virtual surface");
            _width = width;
            _height = height;
        }
        const RECT content{0, 0, LONG(width), LONG(height)};
        POINT offset{};
        ComPtr<ID3D11Texture2D> texture;
        RequireSuccess(_surface->BeginDraw(&content, IID_PPV_ARGS(&texture), &offset), "BeginDraw");
        ComPtr<ID3D11RenderTargetView> rtv;
        const HRESULT view = _device->CreateRenderTargetView(texture.Get(), nullptr, &rtv);
        if (SUCCEEDED(view)) {
            const RECT area{offset.x, offset.y, offset.x + LONG(width), offset.y + LONG(height)};
            const float rgba[]{VisualRed / 255.0f, VisualGreen / 255.0f, VisualBlue / 255.0f, 1.0f};
            _context->ClearView(rtv.Get(), rgba, &area, 1);
        }
        const HRESULT end = _surface->EndDraw();
        RequireSuccess(view, "CreateRenderTargetView");
        RequireSuccess(end, "EndDraw");
        RequireSuccess(_composition->Commit(), "Commit");
    }

private:
    UINT _width, _height;
    ComPtr<ID3D11Device> _device;
    ComPtr<ID3D11DeviceContext1> _context;
    ComPtr<IDCompositionDesktopDevice> _composition;
    ComPtr<IDCompositionTarget> _target;
    ComPtr<IDCompositionVisual2> _visual;
    ComPtr<IDCompositionVirtualSurface> _surface;
};

WindowSetup settings{};
std::unique_ptr<DCompVisual> visual;
HWND sourceChild = nullptr;
HWND topLevel = nullptr;

void Input(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_CHAR:
    case WM_POINTERDOWN:
    case WM_POINTERUP:
        std::printf("input %s %u %llu %lld\n", window == topLevel ? "root" : "child", message,
            static_cast<unsigned long long>(wParam), static_cast<long long>(lParam));
        std::fflush(stdout);
        break;
    }
}

LRESULT CALLBACK Procedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    Input(window, message, wParam, lParam);
    switch (message) {
    case WM_MOUSEACTIVATE:
        if (!settings.allowActivation) return MA_NOACTIVATE;
        break;
    case WM_NCHITTEST:
        if (settings.ncTransparent) return HTTRANSPARENT;
        break;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        const HDC dc = BeginPaint(window, &ps);
        if (!settings.useDcomp) {
            const auto color = settings.source ? (window == topLevel ? SourceColor : ChildColor) : VisualColor;
            const HBRUSH brush = CreateSolidBrush(color);
            FillRect(dc, &ps.rcPaint, brush);
            DeleteObject(brush);
        }
        EndPaint(window, &ps);
        return 0;
    }
    case WM_SIZE:
        if (window == topLevel && wParam != SIZE_MINIMIZED) {
            const auto width = LOWORD(lParam);
            const auto height = HIWORD(lParam);
            if (sourceChild) {
                SetWindowPos(sourceChild, nullptr, width / 3, height / 3, width / 3, height / 3,
                    SWP_NOACTIVATE | SWP_NOZORDER);
            }
            if (visual) {
                try {
                    visual->Redraw(width, height);
                } catch (const std::exception& error) {
                    std::fprintf(stderr, "Resize: %s\n", error.what());
                    PostQuitMessage(1);
                }
            }
        }
        return 0;
    case WM_DESTROY:
        if (window == topLevel) PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

void Register(HINSTANCE instance, const wchar_t* name) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = Procedure;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = name;
    Require(RegisterClassW(&wc) != 0, "RegisterClassW");
}

int Coordinate(const wchar_t* arg) {
    wchar_t* end = nullptr;
    const long result = std::wcstol(arg, &end, 10);
    Require(arg != end && !*end && result >= -30000 && result <= 30000, "Invalid fixture coordinate");
    return static_cast<int>(result);
}

}

int wmain(int argc, wchar_t** argv) {
    if (argc != 7) {
        std::fprintf(stderr, "LayeredVisual <source|source-activatable|dcomp-through|dcomp-opaque|dcomp-ht|gdi-opaque> "
            "<unique title> <left> <top> <width> <height>\n");
        return 2;
    }
    try {
        const std::wstring_view mode = argv[1];
        settings = {mode == L"source" || mode == L"source-activatable", mode == L"source-activatable",
            mode == L"dcomp-through", mode == L"dcomp-ht", mode.starts_with(L"dcomp-")};
        Require(settings.source || settings.clickThrough || settings.ncTransparent || mode == L"dcomp-opaque"
            || mode == L"gdi-opaque", "Unknown fixture window mode");
        Require(SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE,
            "SetProcessDpiAwarenessContext");
        const int x = Coordinate(argv[3]), y = Coordinate(argv[4]);
        const int width = Coordinate(argv[5]), height = Coordinate(argv[6]);
        Require(width >= 32 && height >= 32 && width <= 512 && height <= 512, "Unsupported fixture dimensions");
        const auto instance = GetModuleHandleW(nullptr);
        Register(instance, settings.source ? SourceClass : OverlayClass);
        DWORD exStyle = WS_EX_TOOLWINDOW;
        if (!settings.allowActivation) exStyle |= WS_EX_NOACTIVATE;
        if (!settings.source) exStyle |= WS_EX_LAYERED;
        if (settings.clickThrough) exStyle |= WS_EX_TRANSPARENT;
        if (settings.useDcomp) exStyle |= WS_EX_NOREDIRECTIONBITMAP;
        topLevel = CreateWindowExW(exStyle, settings.source ? SourceClass : OverlayClass, argv[2],
            WS_POPUP | WS_CLIPCHILDREN, x, y, width, height, nullptr, nullptr, instance, nullptr);
        Require(topLevel != nullptr, "CreateWindowExW");
        if (settings.source) {
            Register(instance, ChildClass);
            sourceChild = CreateWindowExW(0, ChildClass, nullptr, WS_CHILD | WS_VISIBLE,
                width / 3, height / 3, width / 3, height / 3, topLevel, nullptr, instance, nullptr);
            Require(sourceChild != nullptr, "Create source child");
        } else {
            Require(SetLayeredWindowAttributes(topLevel, 0, 255, LWA_ALPHA) != FALSE, "SetLayeredWindowAttributes");
        }
        if (settings.useDcomp) visual = std::make_unique<DCompVisual>(topLevel, UINT(width), UINT(height));
        Require(SetWindowPos(topLevel, HWND_TOP, 0, 0, 0, 0,
            SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE) != FALSE, "Show fixture without activation");
        MSG message{};
        int status;
        while ((status = GetMessageW(&message, nullptr, 0, 0)) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        visual.reset();
        return status < 0 ? 1 : int(message.wParam);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
