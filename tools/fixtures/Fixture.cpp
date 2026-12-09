#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <d3d9.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include "DirectDrawPresenter.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <cwchar>
#include <exception>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

using Microsoft::WRL::ComPtr;

namespace {

constexpr wchar_t WindowClass[] = L"VNUpscalerOriginalFixture";
constexpr wchar_t CanvasClass[] = L"VNUpscalerOriginalFixtureCanvas";
constexpr wchar_t BackdropClass[] = L"VNUpscalerOriginalFixtureBackdrop";
constexpr int FixtureCanvasId = 101;
constexpr RECT HostMargins{48, 60, 24, 24};
constexpr UINT_PTR AnimationTimer = 1;
constexpr UINT_PTR DeadlineTimer = 2;
constexpr UINT_PTR SelfTestTimer = 3;
constexpr UINT TimingMarkerMessage = WM_APP + 0x32;
constexpr UINT DialogueMarkerMessage = WM_APP + 0x33;
constexpr UINT MenuAdvance = 0x531;

enum class Renderer { Gdi, Ddraw, D3d9, D3d11 };
enum class LayeredSurface { None, Uniform, PerPixel };

constexpr const char* RendererId(Renderer renderer) {
    switch (renderer) {
    case Renderer::Ddraw: return "ddraw";
    case Renderer::D3d9: return "d3d9";
    case Renderer::D3d11: return "d3d11";
    default: return "gdi";
    }
}

constexpr const wchar_t* RendererLabel(Renderer renderer) {
    switch (renderer) {
    case Renderer::Ddraw: return L"DirectDraw 7";
    case Renderer::D3d9: return L"D3D9";
    case Renderer::D3d11: return L"D3D11";
    default: return L"GDI";
    }
}
enum class Panel { Dialogue, Menu, Backlog };

struct Options {
    Renderer renderer = Renderer::Gdi;
    LayeredSurface layered = LayeredSurface::None;
    int width = 800;
    int height = 600;
    int x = CW_USEDEFAULT;
    int y = CW_USEDEFAULT;
    int duration = 0;
    int firstFrameReplyMs = 0;
    bool legacyDpi = false;
    bool nvl = false;
    bool logMove = false;
    bool rawContacts = false;
    bool captureDrag = false;
    bool pollCursor = false;
    bool cursorTargets = false;
    bool solidCursorScene = false;
    bool cursorFramePulse = false;
    bool exitOnPress = false;
    bool doubleClicks = false;
    bool childClient = false;
    bool changingViewport = false;
    bool letterboxed = false;
    bool fixedCanvas = false;
    bool blankStart = false;
    bool borderless = false;
    bool nativeMenu = false;
    bool handoff = false;
    bool noActivate = false;
    bool zeroOwner = false;
    bool selfTest = false;
    bool timingMarker = false;
    bool inputTimestamps = false;
    bool observeMouseDevice = false;
    std::filesystem::path log;
    std::filesystem::path rememberedWindow;
    bool mappedWindow = false;
    std::wstring profileCaption;
};

constexpr std::array<std::wstring_view, 5> Dialogue = {
    L"海边来了一封信。信纸太薄，折痕在灯下显出来。",
    L"古い駅で待っていた。遠くで波の音がする。",
    L"The last tram will leave when the clock strikes nine.",
    L"字形细节  斜线／折线  轮廓  樹  鬱  體  かな・ヴ",
    L"窗外的光慢慢暗下去。下一页写的是回程的路。"
};

int Number(std::wstring_view value, int minimum, int maximum) {
    size_t end = 0;
    const int number = std::stoi(std::wstring(value), &end);
    if (end != value.size() || number < minimum || number > maximum) {
        throw std::invalid_argument("numeric argument outside range");
    }
    return number;
}

Options ParseOptions(int count, wchar_t** args) {
    Options result;
    for (int index = 1; index < count; ++index) {
        const std::wstring_view arg(args[index]);
        auto value = [&] {
            if (++index == count) {
                throw std::invalid_argument("missing argument value");
            }
            return std::wstring_view(args[index]);
        };
        if (arg == L"--renderer") {
            const auto name = value();
            if (name == L"gdi") result.renderer = Renderer::Gdi;
            else if (name == L"ddraw") result.renderer = Renderer::Ddraw;
            else if (name == L"d3d9") result.renderer = Renderer::D3d9;
            else if (name == L"d3d11") result.renderer = Renderer::D3d11;
            else throw std::invalid_argument("renderer must be gdi, ddraw, d3d9, or d3d11");
        } else if (arg == L"--layered") {
            const auto name = value();
            if (name == L"uniform") result.layered = LayeredSurface::Uniform;
            else if (name == L"per-pixel") result.layered = LayeredSurface::PerPixel;
            else throw std::invalid_argument("layered surface must be uniform or per-pixel");
        } else if (arg == L"--width") result.width = Number(value(), 320, 3840);
        else if (arg == L"--height") result.height = Number(value(), 240, 2160);
        else if (arg == L"--x") result.x = Number(value(), -32768, 32767);
        else if (arg == L"--y") result.y = Number(value(), -32768, 32767);
        else if (arg == L"--log") result.log = value();
        else if (arg == L"--remember-window") result.rememberedWindow = value();
        else if (arg == L"--mapped-window") result.mappedWindow = true;
        else if (arg == L"--profile-caption") result.profileCaption = value();
        else if (arg == L"--duration") result.duration = Number(value(), 1, 3600);
        else if (arg == L"--first-frame-reply-ms") result.firstFrameReplyMs = Number(value(), 1, 5000);
        else if (arg == L"--legacy-dpi") result.legacyDpi = true;
        else if (arg == L"--nvl") result.nvl = true;
        else if (arg == L"--native-menu") result.nativeMenu = true;
        else if (arg == L"--log-move") result.logMove = true;
        else if (arg == L"--raw-contacts") result.rawContacts = true;
        else if (arg == L"--capture-drag") result.captureDrag = true;
        else if (arg == L"--poll-cursor") result.pollCursor = true;
        else if (arg == L"--cursor-targets") result.cursorTargets = true;
        else if (arg == L"--solid-cursor-scene") { result.solidCursorScene = true; result.cursorTargets = true; }
        else if (arg == L"--cursor-frame-pulse") result.cursorFramePulse = true;
        else if (arg == L"--exit-on-press") result.exitOnPress = true;
        else if (arg == L"--double-clicks") result.doubleClicks = true;
        else if (arg == L"--child-client") result.childClient = true;
        else if (arg == L"--changing-viewport") result.changingViewport = true;
        else if (arg == L"--letterboxed") result.letterboxed = true;
        else if (arg == L"--fixed-canvas") result.fixedCanvas = true;
        else if (arg == L"--blank-start") result.blankStart = true;
        else if (arg == L"--borderless") result.borderless = true;
        else if (arg == L"--handoff") result.handoff = true;
        else if (arg == L"--no-activate") result.noActivate = true;
        else if (arg == L"--zero-owner") result.zeroOwner = true;
        else if (arg == L"--self-test") result.selfTest = true;
        else if (arg == L"--timing-marker") result.timingMarker = true;
        else if (arg == L"--input-timestamps") result.inputTimestamps = true;
        else if (arg == L"--observe-mouse-device") result.observeMouseDevice = true;
        else throw std::invalid_argument("unknown option");
    }
    if ((result.x == CW_USEDEFAULT) != (result.y == CW_USEDEFAULT)) {
        throw std::invalid_argument("provide both --x and --y");
    }
    if (result.selfTest && result.log.empty()) {
        throw std::invalid_argument("--self-test requires --log");
    }
    if (result.cursorFramePulse && !result.solidCursorScene) {
        throw std::invalid_argument("--cursor-frame-pulse requires --solid-cursor-scene");
    }
    if (result.changingViewport && (result.childClient || result.layered != LayeredSurface::None || result.renderer != Renderer::Gdi)) {
        throw std::invalid_argument("the changing viewport needs a top-level GDI fixture");
    }
    if (!result.rememberedWindow.empty() && std::filesystem::exists(result.rememberedWindow)) {
        std::ifstream previous(result.rememberedWindow);
        if (!(previous >> result.x >> result.y >> result.width >> result.height) ||
            result.width <= 0 || result.height <= 0) throw std::invalid_argument("invalid remembered window");
    }
    if (result.timingMarker && (result.log.empty() || result.renderer != Renderer::Gdi || result.blankStart)) {
        throw std::invalid_argument("--timing-marker requires a visible GDI scene and --log");
    }
    if (result.layered != LayeredSurface::None && (result.renderer != Renderer::Gdi || result.childClient)) {
        throw std::invalid_argument("the layered fixture requires a top-level GDI surface");
    }
    if (result.handoff && (result.renderer != Renderer::Gdi || result.layered != LayeredSurface::None ||
        result.childClient || result.duration || result.selfTest)) {
        throw std::invalid_argument("the handoff fixture requires an interactive top-level GDI surface");
    }
    if (result.zeroOwner && (result.renderer != Renderer::Gdi || result.layered != LayeredSurface::None ||
        result.childClient)) {
        throw std::invalid_argument("the zero-size owner fixture requires a top-level GDI surface");
    }
    return result;
}

class Canvas {
public:
    ~Canvas() { Reset(); }

    bool Resize(int width, int height) {
        if (width == width_ && height == height_ && dc_) return true;
        Reset();
        BITMAPINFO bitmap{};
        bitmap.bmiHeader.biSize = sizeof(bitmap.bmiHeader);
        bitmap.bmiHeader.biWidth = width;
        bitmap.bmiHeader.biHeight = -height;
        bitmap.bmiHeader.biPlanes = 1;
        bitmap.bmiHeader.biBitCount = 32;
        bitmap.bmiHeader.biCompression = BI_RGB;
        dc_ = CreateCompatibleDC(nullptr);
        if (!dc_) return false;
        bitmap_ = CreateDIBSection(dc_, &bitmap, DIB_RGB_COLORS, &pixels_, nullptr, 0);
        if (!bitmap_ || !pixels_) {
            Reset();
            return false;
        }
        previous_ = SelectObject(dc_, bitmap_);
        width_ = width;
        height_ = height;
        return true;
    }

    HDC Dc() const { return dc_; }
    const void* Pixels() const { return pixels_; }
    UINT Pitch() const { return static_cast<UINT>(width_) * sizeof(DWORD); }

    BOOL UpdateLayered(HWND window) {
        GdiFlush();
        auto* pixels = static_cast<DWORD*>(pixels_);
        for (int y = 0; y < height_; ++y) {
            for (int x = 0; x < width_; ++x) {
                DWORD& pixel = pixels[size_t(y) * width_ + x];
                const bool cutout = y < height_ / 6 && (x < width_ / 8 || x >= width_ * 7 / 8);
                const DWORD alpha = cutout ? 0 : x < width_ / 3 ? 150 : 255;
                const auto channel = [&](int shift) {
                    return ((((pixel >> shift) & 255) * alpha + 127) / 255) << shift;
                };
                pixel = (alpha << 24) | channel(16) | channel(8) | channel(0);
            }
        }
        RECT bounds{};
        if (!GetWindowRect(window, &bounds)) return FALSE;
        POINT destination{bounds.left, bounds.top};
        SIZE size{width_, height_};
        POINT origin{};
        BLENDFUNCTION blend{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        return UpdateLayeredWindow(window, nullptr, &destination, &size, dc_, &origin, 0, &blend, ULW_ALPHA);
    }

private:
    void Reset() {
        if (previous_) SelectObject(dc_, previous_);
        if (bitmap_) DeleteObject(bitmap_);
        if (dc_) DeleteDC(dc_);
        dc_ = nullptr;
        bitmap_ = nullptr;
        previous_ = nullptr;
        pixels_ = nullptr;
        width_ = 0;
        height_ = 0;
    }

    HDC dc_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    HGDIOBJ previous_ = nullptr;
    void* pixels_ = nullptr;
    int width_ = 0;
    int height_ = 0;
};

class D3d9Presenter {
public:
    HRESULT Present(HWND hwnd, const Canvas& canvas, int width, int height) {
        if (!device_) {
            const HRESULT result = Initialize(hwnd, width, height);
            if (FAILED(result)) return result;
        }
        const HRESULT state = device_->TestCooperativeLevel();
        if (state == D3DERR_DEVICELOST) return state;
        if (state == D3DERR_DEVICENOTRESET || width != width_ || height != height_) {
            upload_.Reset();
            auto parameters = Parameters(hwnd, width, height);
            const HRESULT result = device_->Reset(&parameters);
            if (FAILED(result)) return result;
            width_ = width;
            height_ = height;
        } else if (FAILED(state)) {
            return state;
        }

        if (!upload_) {
            const HRESULT result = device_->CreateOffscreenPlainSurface(width, height, D3DFMT_X8R8G8B8,
                D3DPOOL_SYSTEMMEM, &upload_, nullptr);
            if (FAILED(result)) return result;
        }
        D3DLOCKED_RECT uploadBits{};
        HRESULT result = upload_->LockRect(&uploadBits, nullptr, 0);
        if (FAILED(result)) return result;
        GdiFlush();
        auto destination = static_cast<unsigned char*>(uploadBits.pBits);
        auto source = static_cast<const unsigned char*>(canvas.Pixels());
        for (int row = 0; row < height; ++row) {
            std::memcpy(destination, source, canvas.Pitch());
            destination += uploadBits.Pitch;
            source += canvas.Pitch();
        }
        upload_->UnlockRect();

        ComPtr<IDirect3DSurface9> backBuffer;
        result = device_->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer);
        if (FAILED(result)) return result;
        result = device_->UpdateSurface(upload_.Get(), nullptr, backBuffer.Get(), nullptr);
        if (FAILED(result)) return result;
        return device_->Present(nullptr, nullptr, nullptr, nullptr);
    }

private:
    static D3DPRESENT_PARAMETERS Parameters(HWND hwnd, int width, int height) {
        D3DPRESENT_PARAMETERS params{};
        params.BackBufferWidth = static_cast<UINT>(width);
        params.BackBufferHeight = static_cast<UINT>(height);
        params.BackBufferFormat = D3DFMT_X8R8G8B8;
        params.BackBufferCount = 1;
        params.SwapEffect = D3DSWAPEFFECT_DISCARD;
        params.hDeviceWindow = hwnd;
        params.Windowed = TRUE;
        params.PresentationInterval = D3DPRESENT_INTERVAL_ONE;
        return params;
    }

    HRESULT Initialize(HWND hwnd, int width, int height) {
        d3d_.Attach(Direct3DCreate9(D3D_SDK_VERSION));
        if (!d3d_) return D3DERR_NOTAVAILABLE;
        auto params = Parameters(hwnd, width, height);
        const HRESULT result = d3d_->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
            D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &params, &device_);
        if (FAILED(result)) return result;
        width_ = width;
        height_ = height;
        return S_OK;
    }

    ComPtr<IDirect3D9> d3d_;
    ComPtr<IDirect3DDevice9> device_;
    ComPtr<IDirect3DSurface9> upload_;
    int width_ = 0;
    int height_ = 0;
};
class D3dPresenter {
public:
    HRESULT Present(HWND hwnd, const Canvas& canvas, int width, int height) {
        if (!swapChain_) {
            const HRESULT result = Initialize(hwnd, width, height);
            if (FAILED(result)) return result;
        }
        if (width != width_ || height != height_) {
            const HRESULT result = swapChain_->ResizeBuffers(
                0, static_cast<UINT>(width), static_cast<UINT>(height), DXGI_FORMAT_UNKNOWN, 0);
            if (FAILED(result)) return result;
            width_ = width;
            height_ = height;
        }
        ComPtr<ID3D11Texture2D> backBuffer;
        const HRESULT result = swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
        if (FAILED(result)) return result;
        GdiFlush();
        context_->UpdateSubresource(backBuffer.Get(), 0, nullptr, canvas.Pixels(), canvas.Pitch(), 0);
        return swapChain_->Present(1, 0);
    }

    bool UsesWarp() const { return warp_; }

private:
    HRESULT Initialize(HWND hwnd, int width, int height) {
        // Use the hardware adapter when available. WARP still exercises DXGI presentation.
        HRESULT result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
            &device_, nullptr, &context_);
        if (FAILED(result)) {
            warp_ = true;
            result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                &device_, nullptr, &context_);
        }
        if (FAILED(result)) return result;

        ComPtr<IDXGIDevice> dxgiDevice;
        result = device_.As(&dxgiDevice);
        if (FAILED(result)) return result;

        ComPtr<IDXGIAdapter> adapter;
        result = dxgiDevice->GetAdapter(&adapter);
        if (FAILED(result)) return result;

        ComPtr<IDXGIFactory2> factory;
        result = adapter->GetParent(IID_PPV_ARGS(&factory));
        if (FAILED(result)) return result;

        DXGI_SWAP_CHAIN_DESC1 description{};
        description.Width = static_cast<UINT>(width);
        description.Height = static_cast<UINT>(height);
        description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        description.SampleDesc.Count = 1;
        description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        description.BufferCount = 2;
        description.Scaling = DXGI_SCALING_STRETCH;
        description.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        description.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        result = factory->CreateSwapChainForHwnd(device_.Get(), hwnd, &description,
            nullptr, nullptr, &swapChain_);
        if (FAILED(result)) return result;

        factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
        width_ = width;
        height_ = height;
        return S_OK;
    }

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGISwapChain1> swapChain_;
    int width_ = 0;
    int height_ = 0;
    bool warp_ = false;
};

void Fill(HDC dc, RECT bounds, COLORREF color) {
    const HBRUSH brush = CreateSolidBrush(color);
    FillRect(dc, &bounds, brush);
    DeleteObject(brush);
}

void Outline(HDC dc, RECT bounds, COLORREF color) {
    const HBRUSH brush = CreateSolidBrush(color);
    FrameRect(dc, &bounds, brush);
    DeleteObject(brush);
}

void Label(HDC dc, RECT bounds, std::wstring_view text, int size, COLORREF color,
    UINT flags = DT_LEFT | DT_WORDBREAK, const wchar_t* face = L"Microsoft YaHei UI") {
    const HFONT font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, face);
    const auto previousFont = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    DrawTextW(dc, text.data(), static_cast<int>(text.size()), &bounds, flags | DT_NOPREFIX);
    SelectObject(dc, previousFont);
    DeleteObject(font);
}

constexpr const char* PanelName(Panel panel) {
    switch (panel) {
    case Panel::Menu: return "menu";
    case Panel::Backlog: return "backlog";
    default: return "dialogue";
    }
}

constexpr int FirstDrawingArea = 701;
constexpr int SecondDrawingArea = 702;
constexpr UINT DrawingDown = WM_APP + 0x41;
constexpr UINT DrawingUp = WM_APP + 0x42;

LRESULT CALLBACK DrawingAreaProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP) {
        SendMessageW(GetParent(hwnd), msg == WM_LBUTTONDOWN ? DrawingDown : DrawingUp,
            reinterpret_cast<WPARAM>(hwnd), lp);
        return 0;
    }
    if (msg == WM_PAINT) {
        PAINTSTRUCT paint{};
        const HDC dc = BeginPaint(hwnd, &paint);
        RECT area{};
        GetClientRect(hwnd, &area);
        Fill(dc, area, GetDlgCtrlID(hwnd) == FirstDrawingArea ? RGB(32, 94, 116) : RGB(106, 60, 118));
        for (int row = 0; row < 3; ++row) {
            for (int column = 0; column < 4; ++column) {
                const RECT cell{ column * area.right / 4 + 6, row * area.bottom / 3 + 6,
                    (column + 1) * area.right / 4 - 6, (row + 1) * area.bottom / 3 - 6 };
                Outline(dc, cell, RGB(150, 218, 215));
                Label(dc, cell, std::to_wstring(1 + row * 4 + column), 17, RGB(247, 244, 223), DT_CENTER | DT_SINGLELINE | DT_VCENTER);
            }
        }
        EndPaint(hwnd, &paint);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

class Fixture {
public:
    explicit Fixture(Options options) : options_(std::move(options)) {
        if (options_.cursorTargets) {
            ICONINFO info{};
            if (!GetIconInfo(LoadCursorW(nullptr,IDC_CROSS),&info)) throw std::runtime_error("cannot create test cursor");
            info.fIcon = FALSE;
            info.xHotspot = 3;
            info.yHotspot = 9;
            targetCursor_ = static_cast<HCURSOR>(CreateIconIndirect(&info));
            if (info.hbmColor) DeleteObject(info.hbmColor);
            if (info.hbmMask) DeleteObject(info.hbmMask);
            if (!targetCursor_) throw std::runtime_error("cannot create the asymmetric cursor");
        }
        if (!options_.log.empty()) {
            log_.open(options_.log, std::ios::out | std::ios::trunc);
            if (!log_) throw std::runtime_error("cannot open JSONL log");
        }
    }

    ~Fixture() { if (targetCursor_) DestroyCursor(targetCursor_); }

    bool HasLog() const { return log_.is_open(); }

    void Event(const char* kind, const std::string& fields = {}) {
        if (!HasLog()) return;
        LARGE_INTEGER timestamp{};
        if (options_.inputTimestamps) QueryPerformanceCounter(&timestamp);
        log_ << "{\"event\":\"" << kind << "\",\"tick_ms\":" << GetTickCount64()
            << ",\"pid\":" << GetCurrentProcessId() << ",\"synthetic\":" << (synthetic_ ? "true" : "false");
        if (options_.inputTimestamps) log_ << ",\"qpc_event\":" << timestamp.QuadPart;
        log_ << fields << "}\n" << std::flush;
    }

    void Geometry(HWND hwnd, const char* kind) {
        RECT client{};
        GetClientRect(hwnd, &client);
        POINT start{client.left, client.top};
        POINT end{client.right, client.bottom};
        ClientToScreen(hwnd, &start);
        ClientToScreen(hwnd, &end);
        POINT physicalStart = start;
        POINT physicalEnd = end;
        const BOOL firstMapped = LogicalToPhysicalPointForPerMonitorDPI(hwnd, &physicalStart);
        const BOOL endMapped = LogicalToPhysicalPointForPerMonitorDPI(hwnd, &physicalEnd);

        std::ostringstream fields;
        fields << ",\"hwnd\":" << reinterpret_cast<UINT_PTR>(hwnd)
            << ",\"root_hwnd\":" << reinterpret_cast<UINT_PTR>(GetAncestor(hwnd, GA_ROOT))
            << ",\"renderer\":\""
            << RendererId(options_.renderer) << '"'
            << ",\"width\":" << client.right << ",\"height\":" << client.bottom
            << ",\"left\":" << start.x << ",\"top\":" << start.y
            << ",\"right\":" << end.x << ",\"bottom\":" << end.y
            << ",\"dpi\":" << GetDpiForWindow(hwnd)
            << ",\"legacy_dpi\":" << (options_.legacyDpi ? "true" : "false");
        if (firstMapped && endMapped) {
            fields << ",\"physical_left\":" << physicalStart.x << ",\"physical_top\":" << physicalStart.y
                << ",\"physical_right\":" << physicalEnd.x << ",\"physical_bottom\":" << physicalEnd.y;
        }
        Event(kind, fields.str());
    }

    LRESULT Message(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
        switch (message) {
        case WM_NULL:
            if (options_.firstFrameReplyMs) {
                const HWND overlay = FindWindowW(L"VN_Upscaler_Scaling", nullptr);
                if (overlay && GetWindow(overlay, GW_OWNER) == hwnd && GetPropW(overlay, L"Magpie.SrcHWND") == hwnd) {
                    const int delay = std::exchange(options_.firstFrameReplyMs, 0);
                    Event("first-frame-reply-begin", ",\"delay_ms\":" + std::to_string(delay));
                    Sleep(DWORD(delay));
                    Event("first-frame-reply-end");
                }
            }
            return 0;
        case TimingMarkerMessage:
            if (options_.timingMarker && !lParam && wParam > 0 && wParam < 512) {
                LARGE_INTEGER stamp{};
                QueryPerformanceCounter(&stamp);
                marker_ = unsigned(wParam);
                markerPending_ = true;
                Event("timing-dispatched", ",\"marker\":" + std::to_string(marker_) + ",\"qpc\":" +
                    std::to_string(stamp.QuadPart));
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case DialogueMarkerMessage:
            if (options_.timingMarker && !lParam && wParam < 3) {
                dialogueMarker_ = unsigned(wParam);
                Event("dialogue-marker", ",\"marker\":" + std::to_string(dialogueMarker_));
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_SETCURSOR:
            if (options_.cursorTargets && LOWORD(lParam) == HTCLIENT) {
                RECT area{};
                POINT at{};
                if (GetClientRect(hwnd,&area) && GetCursorPos(&at) && ScreenToClient(hwnd,&at)) {
                    const int zone = at.x < area.right / 3 ? 0 : at.x < 2 * area.right / 3 ? 1 : 2;
                    SetCursor(zone == 0 ? LoadCursorW(nullptr,IDC_HAND) : zone == 1 ? nullptr : targetCursor_);
                    return TRUE;
                }
            }
            break;
        case DrawingDown:
        case DrawingUp: {
            const HWND child = reinterpret_cast<HWND>(wParam);
            if (!options_.changingViewport || !child || GetParent(child) != hwnd ||
                (child != GetDlgItem(hwnd, FirstDrawingArea) && child != GetDlgItem(hwnd, SecondDrawingArea))) return 0;
            POINT cursor{};
            if (!GetCursorPos(&cursor) || !ScreenToClient(child, &cursor)) return 0;
            std::ostringstream fields;
            fields << ",\"child\":" << reinterpret_cast<UINT_PTR>(child)
                << ",\"x\":" << GET_X_LPARAM(lParam) << ",\"y\":" << GET_Y_LPARAM(lParam)
                << ",\"polled_x\":" << cursor.x << ",\"polled_y\":" << cursor.y;
            Event(message == DrawingDown ? "drawing-down" : "drawing-up", fields.str());
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            Paint(hwnd);
            return 0;
        case WM_SIZE:
        case WM_MOVE:
            Geometry(hwnd, message == WM_SIZE ? "size" : "move");
            RememberWindow(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        case WM_DPICHANGED: {
            const auto& rect = *reinterpret_cast<const RECT*>(lParam);
            SetWindowPos(hwnd, nullptr, rect.left, rect.top, rect.right - rect.left,
                rect.bottom - rect.top, SWP_NOZORDER | SWP_NOACTIVATE);
            Geometry(hwnd, "dpi");
            return 0;
        }
        case WM_SETFOCUS:
            Event("focus");
            break;
        case WM_KILLFOCUS:
            Event("blur");
            break;
        case WM_INPUT:
            if (options_.observeMouseDevice && GetForegroundWindow() == GetAncestor(hwnd, GA_ROOT)) {
                RAWINPUT raw{};
                UINT size = sizeof(raw);
                if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, &raw, &size,
                                    sizeof(RAWINPUTHEADER)) == sizeof(raw) && raw.header.dwType == RIM_TYPEMOUSE &&
                    (raw.data.mouse.lLastX || raw.data.mouse.lLastY)) {
                    std::ostringstream fields;
                    fields << ",\"absolute\":" << ((raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) ? "true" : "false")
                           << ",\"device_handle\":" << (raw.header.hDevice ? "true" : "false")
                           << ",\"extra\":" << raw.data.mouse.ulExtraInformation
                           << ",\"dx\":" << raw.data.mouse.lLastX << ",\"dy\":" << raw.data.mouse.lLastY;
                    Event("mouse-device-motion", fields.str());
                }
            }
            break;
        case WM_POINTERENTER: case WM_POINTERLEAVE: case WM_POINTERCAPTURECHANGED:
            if (options_.rawContacts) return 0;
            break;
        case WM_POINTERDOWN: case WM_POINTERUPDATE: case WM_POINTERUP:
            if (options_.rawContacts) {
                POINTER_INFO info{};
                if (GetPointerInfo(GET_POINTERID_WPARAM(wParam), &info)) {
                    POINT local = info.ptPixelLocation;
                    ScreenToClient(hwnd, &local);
                    std::ostringstream fields;
                    fields << ",\"id\":" << info.pointerId << ",\"kind\":" << info.pointerType
                        << ",\"flags\":" << info.pointerFlags << ",\"screen_x\":" << info.ptPixelLocation.x
                        << ",\"screen_y\":" << info.ptPixelLocation.y << ",\"x\":" << local.x << ",\"y\":" << local.y;
                    Event(message == WM_POINTERDOWN ? "contact-down" : message == WM_POINTERUP ? "contact-up" : "contact-move",
                        fields.str());
                }
                return 0;
            }
            break;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
            if (options_.captureDrag) {
                SetCapture(hwnd);
                Event("game-drag-start", GetCapture() == hwnd ? ",\"captured\":true" : ",\"captured\":false");
            }
            Mouse(hwnd, message == WM_LBUTTONDBLCLK ? "left-double" : "left-down", FromLParam(lParam), wParam);
            if (options_.exitOnPress) PostMessageW(hwnd,WM_CLOSE,0,0);
            return 0;
        case WM_LBUTTONUP:
            if (options_.captureDrag && GetCapture() == hwnd) ReleaseCapture();
            if (Mouse(hwnd, "left-up", FromLParam(lParam), wParam) == 0 && options_.pollCursor) return 0;
            if (panel_ == Panel::Dialogue) Advance(hwnd);
            else SetPanel(hwnd, Panel::Dialogue);
            return 0;
        case WM_RBUTTONDOWN:
            Mouse(hwnd, "right-down", FromLParam(lParam), wParam);
            return 0;
        case WM_RBUTTONUP:
            Mouse(hwnd, "right-up", FromLParam(lParam), wParam);
            SetPanel(hwnd, panel_ == Panel::Menu ? Panel::Dialogue : Panel::Menu);
            return 0;
        case WM_MOUSEMOVE:
            if (options_.logMove && GetTickCount64() - lastMove_ >= 35) {
                lastMove_ = GetTickCount64();
                Mouse(hwnd, "mouse-move", FromLParam(lParam), wParam);
            }
            return 0;
        case WM_XBUTTONDOWN: case WM_XBUTTONUP:
            Mouse(hwnd, message == WM_XBUTTONDOWN ? "extra-down" : "extra-up", FromLParam(lParam),
                GET_KEYSTATE_WPARAM(wParam), 0, GET_XBUTTON_WPARAM(wParam));
            return TRUE;
        case WM_MOUSEHWHEEL: case WM_MOUSEWHEEL: {
            POINT client = FromLParam(lParam);
            ScreenToClient(hwnd, &client);
            const int amount = GET_WHEEL_DELTA_WPARAM(wParam);
            Mouse(hwnd, message == WM_MOUSEHWHEEL ? "wheel-horizontal" : "wheel", client, GET_KEYSTATE_WPARAM(wParam), amount);
            if (message == WM_MOUSEWHEEL) SetPanel(hwnd, amount > 0 ? Panel::Backlog : Panel::Dialogue);
            return 0;
        }
        case WM_KEYUP:
        case WM_COMMAND:
            if (!lParam && LOWORD(wParam) == MenuAdvance && options_.nativeMenu) {
                Event("menu-command");
                Advance(hwnd);
                return 0;
            }
            break;
        case WM_KEYDOWN:
            Event(message == WM_KEYDOWN ? "key-down" : "key-up", ",\"vk\":" + std::to_string(wParam));
            if (message == WM_KEYDOWN) {
                switch (wParam) {
                case VK_RETURN:
                case VK_SPACE: Advance(hwnd); break;
                case VK_ESCAPE: SetPanel(hwnd, Panel::Dialogue); break;
                case VK_F1: options_.nvl = !options_.nvl; InvalidateRect(hwnd, nullptr, FALSE); break;
                case VK_F2: animate_ = !animate_; InvalidateRect(hwnd, nullptr, FALSE); break;
                case VK_F12:
                case VK_APPS: {
                    // Use an actual Win32 menu loop as legacy engines do. The game
                    // stays foreground while this separate popup receives input.
                    HMENU menu = CreatePopupMenu();
                    if (!menu) break;
                    AppendMenuW(menu, MF_STRING, 1, L"Chart");
                    AppendMenuW(menu, MF_STRING, 2, L"Logbook");
                    RECT client{};
                    GetClientRect(hwnd, &client);
                    POINT anchor{client.right / 2, client.bottom / 2};
                    ClientToScreen(hwnd, &anchor);
                    Event("native-menu-open");
                    const int selection = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_NONOTIFY,
                        anchor.x, anchor.y, GetAncestor(hwnd, GA_ROOT), nullptr);
                    DestroyMenu(menu);
                    Event("native-menu-close", ",\"selection\":" + std::to_string(selection));
                    if (selection == 2) SetPanel(hwnd, Panel::Backlog);
                    break;
                }
                case VK_F5:
                    if (options_.blankStart && opening_ != Opening::Scene) {
                        opening_ = Opening::Scene;
                        InvalidateRect(hwnd, nullptr, FALSE);
                        Event("blank-revealed");
                    }
                    break;
                case VK_F4:
                case VK_F7:
                    if (options_.blankStart) {
                        opening_ = wParam == VK_F4 ? Opening::DimMark : Opening::Black;
                        InvalidateRect(hwnd, nullptr, FALSE);
                        Event(wParam == VK_F4 ? "dim-mark" : "fade-to-black");
                    }
                    break;
                case VK_F8:
                    if (options_.changingViewport && !(lParam & (LPARAM(1) << 30))) ChangeDrawingAreas(hwnd);
                    break;
                case VK_F9:
                    if (options_.changingViewport && !(lParam & (LPARAM(1) << 30))) ChangeDrawingAreas(hwnd, true);
                    break;
                case VK_F6:
                    if (options_.handoff && !(lParam & (LPARAM(1) << 30))) {
                        recreate_ = true;
                        Event("recreate-window");
                        DestroyWindow(hwnd);
                    }
                    break;
                case VK_F3:
                    if (!(lParam & (LPARAM(1) << 30))) {
                        Event("modal-open");
                        MessageBoxW(GetAncestor(hwnd, GA_ROOT), L"The pier office is closed until morning.",
                            L"VN Engine Fixture [Owned Modal]", MB_OK | MB_APPLMODAL);
                        Event("modal-close");
                    }
                    break;
                }
            }
            return 0;
        case WM_TIMER:
            if (wParam == AnimationTimer) {
                const auto characters = Dialogue[dialogue_].size();
                bool changed = false;
                if (panel_ == Panel::Dialogue && revealed_ < characters) {
                    ++revealed_;
                    changed = true;
                }
                if (animate_ || options_.cursorFramePulse) {
                    phase_ = (phase_ + 1) % 50;
                    changed = true;
                }
                if (changed || renderFailure_ == D3DERR_DEVICELOST) InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (wParam == SelfTestTimer) {
                KillTimer(hwnd, SelfTestTimer);
                SelfTest(hwnd);
                return 0;
            }
            if (wParam == DeadlineTimer) {
                DestroyWindow(GetAncestor(hwnd, GA_ROOT));
                return 0;
            }
            break;
        case WM_CLOSE:
            RememberWindow(hwnd);
            break;
        case WM_DESTROY:
            if (options_.solidCursorScene) RemovePropW(hwnd, L"VN.SolidCursorFixture");
            Event("exit");
            PostQuitMessage(FAILED(renderFailure_) ? 1 : 0);
            return 0;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    void Start(HWND hwnd) {
        started_ = true;
        if (options_.solidCursorScene) SetPropW(hwnd, L"VN.SolidCursorFixture", reinterpret_cast<HANDLE>(1));
        RememberWindow(hwnd);
        Geometry(hwnd, "ready");
        SetTimer(hwnd, AnimationTimer, options_.cursorFramePulse ? 16 : 45, nullptr);
        if (options_.duration > 0) SetTimer(hwnd, DeadlineTimer, options_.duration * 1000, nullptr);
        if (options_.selfTest) SetTimer(hwnd, SelfTestTimer, 250, nullptr);
    }

    bool ConsumeRecreateRequest() noexcept { return std::exchange(recreate_, false); }

    void PrimeLayered(HWND hwnd) { Render(hwnd); }

private:
    void RememberWindow(HWND hwnd) const {
        if (!started_ || options_.rememberedWindow.empty() || IsIconic(hwnd)) return;
        RECT frame{}, client{};
        if (GetWindowRect(hwnd, &frame) && GetClientRect(hwnd, &client)) {
            std::ofstream(options_.rememberedWindow) << frame.left << ' ' << frame.top << ' '
                << client.right << ' ' << client.bottom << '\n';
        }
    }

    bool started_ = false;
    static POINT FromLParam(LPARAM value) {
        return {GET_X_LPARAM(value), GET_Y_LPARAM(value)};
    }

    static RECT Target(const RECT& content, int index) {
        const int x = content.right * (index % 3 * 3 + 2) / 10;
        const int y = content.bottom * (index / 3 * 3 + 2) / 10;
        const int radius = std::max(6L, std::min(content.right, content.bottom) / 42);
        return {x - radius, y - radius, x + radius + 1, y + radius + 1};
    }

    static int HitTarget(const RECT& content, POINT point) {
        for (int index = 0; index < 9; ++index) {
            const RECT bounds = Target(content, index);
            if (PtInRect(&bounds, point)) return index + 1;
        }
        return 0;
    }

    int Mouse(HWND hwnd, const char* kind, POINT point, WPARAM flags, int wheel = 0, WORD extraButton = 0) {
        RECT content{};
        GetClientRect(hwnd, &content);
        const int target = HitTarget(content, point);
        POINT screen = point;
        ClientToScreen(hwnd, &screen);
        POINT physical = screen;
        const BOOL mapped = LogicalToPhysicalPointForPerMonitorDPI(hwnd, &physical);
        POINT cursor{};
        const BOOL hasCursor = GetCursorPos(&cursor);
        // The unaware fixture's input coordinates are virtualized. Sample again on a V2 thread.
        POINT physicalCursor{};
        const auto previousContext = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        BOOL hasPhysicalCursor = FALSE;
        if (previousContext) {
            hasPhysicalCursor = GetCursorPos(&physicalCursor);
            SetThreadDpiAwarenessContext(previousContext);
        }
        POINT polledClient = cursor;
        const bool hasPolledClient = hasCursor && ScreenToClient(hwnd, &polledClient);
        const int polledTarget = hasPolledClient ? HitTarget(content, polledClient) : 0;
        const int effectiveTarget = options_.pollCursor ? polledTarget : target;
        std::ostringstream fields;
        fields << ",\"x\":" << point.x << ",\"y\":" << point.y << ",\"screen_x\":" << screen.x
            << ",\"screen_y\":" << screen.y << ",\"inside\":" << (PtInRect(&content, point) ? "true" : "false")
            << ",\"target\":" << target << ",\"flags\":" << flags << ",\"wheel\":" << wheel
            << ",\"panel\":\"" << PanelName(panel_) << '"';
        if (extraButton) fields << ",\"button\":" << extraButton;
        if (mapped) fields << ",\"physical_x\":" << physical.x << ",\"physical_y\":" << physical.y;
        if (hasCursor) fields << ",\"cursor_x\":" << cursor.x << ",\"cursor_y\":" << cursor.y;
        if (hasPhysicalCursor) {
            fields << ",\"physical_cursor_x\":" << physicalCursor.x << ",\"physical_cursor_y\":" << physicalCursor.y;
        }
        if (options_.pollCursor) {
            fields << ",\"polled_target\":" << polledTarget << ",\"effective_target\":" << effectiveTarget;
            if (hasPolledClient) fields << ",\"polled_x\":" << polledClient.x << ",\"polled_y\":" << polledClient.y;
        }
        Event(kind, fields.str());
        if (std::string_view(kind) != "mouse-move") {
            lastInput_ = L"input " + std::to_wstring(point.x) + L"," + std::to_wstring(point.y)
                + L"  target " + std::to_wstring(effectiveTarget);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return effectiveTarget;
    }

    void SetPanel(HWND hwnd, Panel panel) {
        panel_ = panel;
        Event("panel", std::string(",\"panel\":\"") + PanelName(panel) + '"');
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void Advance(HWND hwnd) {
        if (panel_ != Panel::Dialogue) {
            SetPanel(hwnd, Panel::Dialogue);
            return;
        }
        dialogue_ = (dialogue_ + 1) % Dialogue.size();
        revealed_ = 0;
        Event("advance", ",\"line\":" + std::to_string(dialogue_));
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void SelfTest(HWND hwnd) {
        // These are deliberately window messages to the fixture itself, not remote or physical input.
        synthetic_ = true;
        RECT content{};
        GetClientRect(hwnd, &content);
        RECT target = Target(content, 4);
        const auto x = (target.left + target.right) / 2;
        const auto y = (target.top + target.bottom) / 2;
        POINT screen{x, y};
        ClientToScreen(hwnd, &screen);
        SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, y));
        SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(x, y));
        SendMessageW(hwnd, WM_RBUTTONDOWN, MK_RBUTTON, MAKELPARAM(x, y));
        SendMessageW(hwnd, WM_RBUTTONUP, 0, MAKELPARAM(x, y));
        SendMessageW(hwnd, WM_MOUSEWHEEL, MAKEWPARAM(0, WHEEL_DELTA), MAKELPARAM(screen.x, screen.y));
        SendMessageW(hwnd, WM_KEYDOWN, VK_ESCAPE, 0);
        SendMessageW(hwnd, WM_KEYUP, VK_ESCAPE, 0);
        Event("self-test-completed");
        synthetic_ = false;
    }

    void ChangeDrawingAreas(HWND root, bool keepLayout = false) {
        if (!keepLayout) viewportStage_ = (viewportStage_ + 1) % 5;
        for (const int id : { FirstDrawingArea, SecondDrawingArea }) {
            if (const HWND old = GetDlgItem(root, id)) DestroyWindow(old);
        }
        RECT client{};
        GetClientRect(root, &client);
        const int top = viewportStage_ == 4 ? 24 : 48;
        const int bottom = client.bottom - (viewportStage_ == 2 ? 70 : 0);
        const int count = viewportStage_ == 3 ? 2 : viewportStage_ == 0 ? 0 : 1;
        for (int i = 0; i < count; ++i) {
            const auto name = viewportStage_ == 4 ? L"AppRender" : L"Chrome_RenderWidgetHostHWND";
            HWND child = CreateWindowExW(0, name, L"Tide Station map", WS_VISIBLE | WS_CHILD | WS_CLIPSIBLINGS,
                0, top, client.right, bottom - top, root, reinterpret_cast<HMENU>(INT_PTR(FirstDrawingArea + i)),
                GetModuleHandleW(nullptr), nullptr);
            if (!child) { Event("viewport-error"); return; }
        }
        InvalidateRect(root, nullptr, TRUE);
        std::ostringstream data;
        data << ",\"stage\":" << viewportStage_ << ",\"canvases\":" << count << ",\"top\":" << top << ",\"bottom\":" << bottom;
        Event("viewport-stage", data.str());
    }

    void Draw(const RECT& bounds) {
        const HDC dc = canvas_.Dc();
        if (options_.solidCursorScene) {
            Fill(dc, bounds, RGB(54, 87, 114));
            if (options_.cursorFramePulse) {
                const LONG x = bounds.right / 2, y = bounds.bottom / 2;
                const auto level = BYTE(40 + phase_ * 4);
                Fill(dc, {x - 4, y - 4, x + 4, y + 4}, RGB(level, level, level));
            }
            return;
        }
        const auto w = bounds.right;
        const auto h = bounds.bottom;
        if (options_.blankStart && opening_ != Opening::Scene) {
            Fill(dc, bounds, RGB(0, 0, 0));
            if (opening_ == Opening::DimMark) SetPixelV(dc, w - 9, h - 13, RGB(1, 0, 0));
            return;
        }
        if (options_.changingViewport) {
            Fill(dc, bounds, RGB(65, 81, 109));
            Fill(dc, {0, 0, w, 48}, RGB(146, 87, 43));
            Fill(dc, {0, h - 70, w, h}, RGB(48, 112, 76));
            Label(dc, {w / 3, 0, w * 2 / 3, 48}, L"Tide Station", 19, RGB(250, 242, 226), DT_CENTER | DT_SINGLELINE | DT_VCENTER);
            Label(dc, {w / 3, h - 70, w * 2 / 3, h}, L"Supply / End turn", 18, RGB(249, 244, 220), DT_CENTER | DT_SINGLELINE | DT_VCENTER);
            return;
        }
        const int smallText = std::clamp(static_cast<int>(h / 54), 9, 16);
        const int normal = std::clamp(static_cast<int>(h / 39), 11, 23);
        const int title = std::clamp(static_cast<int>(h / 23), 14, 40);
        const long inset = std::max(8L, w / 48);
        const COLORREF paper = RGB(244, 237, 219);
        const COLORREF paleBlue = RGB(199, 213, 227);
        const COLORREF gold = RGB(232, 184, 100);

        for (int band = 0; band < 32; ++band) {
            Fill(dc, {0, h * band / 32, w, h * (band + 1) / 32},
                RGB(18 + band, 29 + band, 50 + band * 2));
        }

        const HPEN linePen = CreatePen(PS_SOLID, 1, RGB(89, 142, 171));
        const auto priorPen = SelectObject(dc, linePen);
        for (int n = 0; n < 20; ++n) {
            const int start = static_cast<int>(w / 8 + n * w / 36 + phase_);
            MoveToEx(dc, start, h / 8, nullptr);
            LineTo(dc, start - w / 6, h * 3 / 4);
        }
        SelectObject(dc, priorPen);
        DeleteObject(linePen);

        RECT moon{w * 64 / 100 + phase_, h * 16 / 100, w * 79 / 100 + phase_, h * 43 / 100};
        const HBRUSH halo = CreateSolidBrush(RGB(211, 173, 114));
        const auto oldBrush = SelectObject(dc, halo);
        const auto oldPen = SelectObject(dc, GetStockObject(NULL_PEN));
        Ellipse(dc, moon.left, moon.top, moon.right, moon.bottom);
        SelectObject(dc, oldPen);
        SelectObject(dc, oldBrush);
        DeleteObject(halo);

        for (int n = 0; n < 17; ++n) {
            const auto x = w / 12 + n * w / 41;
            const auto y = h * (51 + n % 5) / 100;
            RECT pier{x, y, x + std::max(1L, w / 210), h * 3 / 4};
            Fill(dc, pier, RGB(16, 25, 35));
        }

        const long panelTop = options_.nvl ? h / 8 : h * 76 / 100;
        const RECT panel{inset, panelTop, w - inset, h - inset};
        Fill(dc, panel, RGB(16, 23, 38));
        Outline(dc, panel, RGB(117, 153, 189));
        Label(dc, {panel.left + inset, panel.top + smallText / 2, panel.right - inset, panel.bottom},
            options_.nvl ? L"潮汐站 / STORY LOG" : L"潮汐站 / DIALOGUE", smallText, gold);

        const auto line = Dialogue[dialogue_].substr(0, revealed_);
        std::wstring body;
        if (options_.nvl) {
            body = L"旅人站在渡口，等第一班早船。\r\n夕暮れの桟橋。指先に残ったのは潮風だけ。\r\n"
                   L"03:17  The pier light shivered in the fog.\r\n\r\n";
        }
        body.append(line);
        Label(dc, {panel.left + inset, panel.top + smallText * 2, panel.right - inset, panel.bottom},
            body, normal, paper);

        if (panel_ != Panel::Dialogue) {
            RECT sheet{w / 5, h / 4, w * 4 / 5, h * 3 / 4};
            Fill(dc, sheet, RGB(22, 29, 44));
            Outline(dc, sheet, gold);
            Label(dc, {sheet.left + inset, sheet.top + inset, sheet.right - inset, sheet.bottom},
                panel_ == Panel::Menu ? L"菜单  /  MENU" : L"对话回看  /  BACKLOG", title, gold);
            Label(dc, {sheet.left + inset, sheet.top + inset + title * 2L, sheet.right - inset, sheet.bottom},
                panel_ == Panel::Menu ? L"返回故事\r\n继续阅读\r\nEsc 关闭" :
                    L"1. 扉が開いた。\r\n2. 桌上有一张落款模糊的便条。\r\n3. A distant lamp lit the water.",
                normal, paper);
        }

        for (int index = 0; index < 9; ++index) {
            const RECT target = Target(bounds, index);
            Outline(dc, target, RGB(130, 210, 215));
            Label(dc, target, std::to_wstring(index + 1), smallText, paleBlue,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE, L"Segoe UI");
        }

        Fill(dc, {0, 0, w, smallText * 2L}, RGB(11, 17, 27));
        std::wstring header = RendererLabel(options_.renderer);
        header += L"  " + std::to_wstring(w) + L" × " + std::to_wstring(h)
            + L"  |  " + lastInput_ + L"  |  F1 NVL  F2 motion";
        Label(dc, {inset, 0, w - inset, smallText * 2L}, header, smallText, paper,
            DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, L"Segoe UI");
        if (options_.childClient || options_.layered != LayeredSurface::None || options_.renderer == Renderer::Ddraw) {
            constexpr std::array<COLORREF, 5> lamps{
                RGB(75, 116, 147), RGB(216, 135, 95), RGB(126, 156, 104), RGB(171, 120, 183), RGB(228, 194, 116)
            };
            Fill(dc, {w / 16, h / 18, w * 15 / 16, h / 8}, lamps[dialogue_]);
        }
        if (options_.letterboxed) {
            Fill(dc, {0, 0, w, h / 8}, RGB(0, 0, 0));
            Fill(dc, {0, h - h / 8, w, h}, RGB(0, 0, 0));
        }
        if (options_.timingMarker) {
            const auto channel = [marker = marker_](unsigned shift) { return 18 + 32 * ((marker >> shift) & 7); };
            Fill(dc, {w / 16, h / 16, w * 3 / 16, h * 3 / 16}, RGB(channel(0), channel(3), channel(6)));
            if (dialogueMarker_) {
                const auto x = w / 2;
                const auto y = h * 7 / 8;
                Fill(dc, {x, y, x + 1, y + 1}, RGB(247, 87, 163));
                if (dialogueMarker_ == 2) {
                    Fill(dc, {x - 6, y - 8, x + 7, y + 9}, RGB(36, 183, 232));
                }
            }
        }
    }

    void Render(HWND hwnd, HDC windowDc = nullptr) {
        RECT bounds{};
        GetClientRect(hwnd, &bounds);
        if (bounds.right > 0 && bounds.bottom > 0) {
            HRESULT result = E_FAIL;
            if (canvas_.Resize(bounds.right, bounds.bottom)) {
                if (options_.fixedCanvas) {
                    Fill(canvas_.Dc(), bounds, RGB(0, 0, 0));
                    Draw({0, 0, std::min<LONG>(bounds.right, options_.width),
                          std::min<LONG>(bounds.bottom, options_.height)});
                } else {
                    Draw(bounds);
                }
                if (options_.layered == LayeredSurface::PerPixel) {
                    if (canvas_.UpdateLayered(hwnd)) {
                        result = S_OK;
                    } else if (const DWORD error = GetLastError()) {
                        result = HRESULT_FROM_WIN32(error);
                    }
                } else if (options_.renderer == Renderer::Gdi) {
                    result = BitBlt(windowDc, 0, 0, bounds.right, bounds.bottom,
                        canvas_.Dc(), 0, 0, SRCCOPY) ? S_OK : E_FAIL;
                } else if (options_.renderer == Renderer::Ddraw) {
                    result = directDraw_.Present(hwnd, canvas_.Dc(), bounds.right, bounds.bottom);
                } else if (options_.renderer == Renderer::D3d9) {
                    result = d3d9_.Present(hwnd, canvas_, bounds.right, bounds.bottom);
                } else {
                    result = d3d_.Present(hwnd, canvas_, bounds.right, bounds.bottom);
                }
            }
            if (FAILED(result)) {
                if (result != renderFailure_) {
                    Event("render-error", ",\"hresult\":" + std::to_string(result));
                }
                renderFailure_ = result;
            } else if (result == S_OK) {
                renderFailure_ = S_OK;
                if (markerPending_ && GdiFlush()) {
                    LARGE_INTEGER stamp{};
                    QueryPerformanceCounter(&stamp);
                    markerPending_ = false;
                    Event("timing-drawn", ",\"marker\":" + std::to_string(marker_) + ",\"qpc\":" +
                        std::to_string(stamp.QuadPart));
                }
                if (!presented_) {
                    presented_ = true;
                    Event("render-ready", std::string(",\"warp\":") + (d3d_.UsesWarp() ? "true" : "false"));
                }
            }
        }
    }

    void Paint(HWND hwnd) {
        PAINTSTRUCT paint{};
        const HDC windowDc = BeginPaint(hwnd, &paint);
        if (options_.layered == LayeredSurface::PerPixel) {
            EndPaint(hwnd, &paint);
            Render(hwnd);
        } else {
            Render(hwnd, windowDc);
            EndPaint(hwnd, &paint);
        }
    }

    Options options_;
    HCURSOR targetCursor_{};
    std::ofstream log_;
    Canvas canvas_;
    DirectDrawPresenter directDraw_;
    D3d9Presenter d3d9_;
    D3dPresenter d3d_;
    enum class Opening { Black, DimMark, Scene };
    Opening opening_ = Opening::Black;
    Panel panel_ = Panel::Dialogue;
    size_t dialogue_ = 0;
    size_t revealed_ = 0;
    int phase_ = 0;
    ULONGLONG lastMove_ = 0;
    HRESULT renderFailure_ = S_OK;
    bool animate_ = false;
    bool presented_ = false;
    bool synthetic_ = false;
    bool recreate_ = false;
    int viewportStage_ = 0;
    unsigned marker_ = 0;
    unsigned dialogueMarker_ = 0;
    bool markerPending_ = false;
    std::wstring lastInput_ = L"input —";
};

LRESULT CALLBACK WindowProcedure(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        const auto create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto fixture = reinterpret_cast<Fixture*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (fixture) return fixture->Message(hwnd, message, wParam, lParam);
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT CALLBACK HostProcedure(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_SIZE:
        if (const HWND canvas = GetDlgItem(hwnd, FixtureCanvasId)) {
            RECT frame{};
            GetClientRect(hwnd, &frame);
            MoveWindow(canvas, HostMargins.left, HostMargins.top,
                std::max(1L, frame.right - HostMargins.left - HostMargins.right),
                std::max(1L, frame.bottom - HostMargins.top - HostMargins.bottom), TRUE);
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        const HDC dc = BeginPaint(hwnd, &paint);
        RECT frame{};
        GetClientRect(hwnd, &frame);
        Fill(dc, frame, RGB(30, 46, 61));
        Label(dc, RECT{18, 0, frame.right - 18, HostMargins.top}, L"Tide Station    F3 opens an owned dialog",
            19, RGB(233, 213, 165), DT_SINGLELINE | DT_VCENTER);
        EndPaint(hwnd, &paint);
        return 0;
    }
    case WM_SETFOCUS:
        if (const HWND canvas = GetDlgItem(hwnd, FixtureCanvasId)) SetFocus(canvas);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

HWND CreateBackdrop(HINSTANCE instance, HWND source) {
    WNDCLASSW backdrop{};
    backdrop.hInstance = instance;
    backdrop.lpszClassName = BackdropClass;
    backdrop.lpfnWndProc = DefWindowProcW;
    backdrop.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    if (!RegisterClassW(&backdrop)) return nullptr;
    RECT bounds{};
    if (!GetWindowRect(source, &bounds)) return nullptr;
    const HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, BackdropClass, L"VN Engine Fixture Backdrop",
        WS_POPUP, bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top,
        nullptr, nullptr, instance, nullptr);
    if (window && !SetWindowPos(window, source, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOMOVE | SWP_SHOWWINDOW)) {
        DestroyWindow(window);
        return nullptr;
    }
    return window;
}

int RunWindow(HINSTANCE instance, int show, const Options& options, Fixture& fixture) {
    const DWORD style = options.borderless || options.layered == LayeredSurface::PerPixel ? WS_POPUP :
        WS_OVERLAPPEDWINDOW | (options.childClient || options.changingViewport ? WS_CLIPCHILDREN : 0);
    const DWORD extendedStyle = options.layered == LayeredSurface::None ? 0 : WS_EX_LAYERED;
    RECT outer{0, 0, options.width, options.height};
    if (options.childClient) {
        outer.right += HostMargins.left + HostMargins.right;
        outer.bottom += HostMargins.top + HostMargins.bottom;
    }
    const UINT dpi = options.legacyDpi ? 96 : GetDpiForSystem();
    if (!AdjustWindowRectExForDpi(&outer, style, options.nativeMenu, extendedStyle, dpi)) return 4;
    const wchar_t* variant = options.childClient ? L" child]" :
        options.layered == LayeredSurface::Uniform ? L" uniform alpha]" :
        options.layered == LayeredSurface::PerPixel ? L" per-pixel alpha]" : L"]";
    const std::wstring title = options.profileCaption.empty()
        ? std::wstring(L"VN Engine Fixture [") + RendererLabel(options.renderer) + variant
        : options.profileCaption;
    HWND owner = nullptr;
    if (options.zeroOwner) {
        owner = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"VN Engine Fixture Owner", WS_POPUP,
            0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
        if (!owner) return 5;
        ShowWindow(owner, SW_SHOWNOACTIVATE);
    }
    HMENU menu = nullptr;
    if (options.nativeMenu) {
        menu = CreateMenu();
        if (!menu || !AppendMenuW(menu, MF_STRING, MenuAdvance, L"Next page")) {
            if (menu) DestroyMenu(menu);
            if (owner) DestroyWindow(owner);
            return 5;
        }
    }
    HWND hwnd = CreateWindowExW(extendedStyle, options.mappedWindow ? L"TVPMainWindow" : WindowClass,
        title.c_str(), style, options.x, options.y,
        outer.right - outer.left, outer.bottom - outer.top, owner, menu, instance,
        options.childClient ? nullptr : &fixture);
    if (!hwnd) {
        if (menu) DestroyMenu(menu);
        if (owner) DestroyWindow(owner);
        return 5;
    }
    HWND backdrop = nullptr;
    if (options.layered != LayeredSurface::None) {
        backdrop = CreateBackdrop(instance, hwnd);
        if (!backdrop || (options.layered == LayeredSurface::Uniform &&
            !SetLayeredWindowAttributes(hwnd, 0, 175, LWA_ALPHA))) {
            if (backdrop) DestroyWindow(backdrop);
            DestroyWindow(hwnd);
            return 5;
        }
    }
    HWND canvas = hwnd;
    if (options.childClient) {
        canvas = CreateWindowExW(0, CanvasClass, L"VN Engine Fixture Canvas", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
            HostMargins.left, HostMargins.top, options.width, options.height, hwnd,
            reinterpret_cast<HMENU>(INT_PTR(FixtureCanvasId)), instance, &fixture);
        if (!canvas) {
            DestroyWindow(hwnd);
            return 5;
        }
    }

    if (options.layered == LayeredSurface::PerPixel) fixture.PrimeLayered(hwnd);
    // A duration-bound run defaults to non-activating. Manual runs can be selected normally.
    ShowWindow(hwnd, options.duration || options.noActivate ? SW_SHOWNOACTIVATE : show);
    if (backdrop) SetWindowPos(backdrop, hwnd, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOMOVE);
    InvalidateRect(hwnd, nullptr, FALSE);
    UpdateWindow(hwnd);
    if (options.observeMouseDevice) {
        const RAWINPUTDEVICE mouse{1, 2, RIDEV_INPUTSINK, canvas};
        const bool registered = RegisterRawInputDevices(&mouse, 1, sizeof(mouse)) != FALSE;
        fixture.Event("mouse-device-monitor", registered ? ",\"ready\":true" : ",\"ready\":false");
    }
    fixture.Start(canvas);

    MSG message{};
    BOOL read = 0;
    while ((read = GetMessageW(&message, nullptr, 0, 0)) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    if (backdrop) DestroyWindow(backdrop);
    if (owner) DestroyWindow(owner);
    return read == -1 ? 6 : static_cast<int>(message.wParam);
}

int Run(HINSTANCE instance, int show) {
    int count = 0;
    wchar_t** args = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!args) return 2;

    Options options;
    try {
        options = ParseOptions(count, args);
    } catch (...) {
        LocalFree(args);
        throw;
    }
    LocalFree(args);

    SetProcessDpiAwarenessContext(options.legacyDpi ?
        DPI_AWARENESS_CONTEXT_UNAWARE : DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    Fixture fixture(options);
    WNDCLASSW windowClass{};
    windowClass.hInstance = instance;
    windowClass.lpszClassName = options.mappedWindow ? L"TVPMainWindow" : WindowClass;
    windowClass.lpfnWndProc = options.childClient ? HostProcedure : WindowProcedure;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.style = CS_HREDRAW | CS_VREDRAW | (options.doubleClicks ? CS_DBLCLKS : 0);
    if (!RegisterClassW(&windowClass)) return 3;
    if (options.childClient) {
        windowClass.lpszClassName = CanvasClass;
        windowClass.lpfnWndProc = WindowProcedure;
        if (!RegisterClassW(&windowClass)) return 3;
    }

    if (options.changingViewport) {
        windowClass.lpfnWndProc = DrawingAreaProc;
        for (const auto name : { L"Chrome_RenderWidgetHostHWND", L"AppRender" }) {
            windowClass.lpszClassName = name;
            if (!RegisterClassW(&windowClass)) return 3;
        }
    }
    int result = RunWindow(instance, show, options, fixture);
    while (result == 0 && fixture.ConsumeRecreateRequest()) {
        result = RunWindow(instance, SW_SHOWNORMAL, options, fixture);
    }
    return result;
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    try {
        return Run(instance, show);
    } catch (const std::exception& error) {
        OutputDebugStringA(error.what());
        return 2;
    }
}
