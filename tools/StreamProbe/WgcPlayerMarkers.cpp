// SPDX-License-Identifier: GPL-3.0-only
#include "WgcPlayerMarkers.h"
#include <d3d11.h>
#include <dwmapi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <stdexcept>

namespace {
using namespace winrt::Windows::Graphics;
using namespace winrt::Windows::Graphics::Capture;
using namespace winrt::Windows::Graphics::DirectX;
using namespace winrt::Windows::Graphics::DirectX::Direct3D11;
using namespace winrt::Windows::Foundation::Metadata;

struct MarkerStream {
    GraphicsCaptureItem item{nullptr};
    Direct3D11CaptureFramePool pool{nullptr};
    GraphicsCaptureSession session{nullptr};
    std::shared_ptr<winrt::handle> event;
    POINT sample{};
    int previous = -1;
    bool sawLast = false;

    void Start(HWND window, RECT content, const IDirect3DDevice& device) {
        auto factory = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        winrt::check_hresult(factory->CreateForWindow(window, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item)));
        const auto size = item.Size();
        RECT frame{};
        winrt::check_hresult(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame)));
        const auto matches = [&](const RECT& r) {
            return size.Width == r.right - r.left && size.Height == r.bottom - r.top;
        };
        if (!matches(frame) && !GetWindowRect(window, &frame)) throw std::runtime_error("Cannot map captured frame");
        if (!matches(frame) && matches(content)) frame = content;
        if (!matches(frame) || IsRectEmpty(&content) || content.left < frame.left || content.top < frame.top ||
            content.right > frame.right || content.bottom > frame.bottom)
            throw std::runtime_error("Frame extent differs from the fixture's known physical geometry");
        sample = {content.left - frame.left + (content.right - content.left) / 8,
                  content.top - frame.top + (content.bottom - content.top) / 8};
        event = std::make_shared<winrt::handle>(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!*event) winrt::throw_last_error();
        pool = Direct3D11CaptureFramePool::CreateFreeThreaded(device, DirectXPixelFormat::B8G8R8A8UIntNormalized, 3, size);
        pool.FrameArrived([signal = event](const auto&, const auto&) { SetEvent(signal->get()); });
        session = pool.CreateCaptureSession(item);
        if (ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsCursorCaptureEnabled"))
            session.IsCursorCaptureEnabled(false);
        if (ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"MinUpdateInterval"))
            session.MinUpdateInterval(std::chrono::milliseconds(1));
        session.StartCapture();
    }

    void Read(const char* side, ID3D11DeviceContext* context, ID3D11Texture2D* stage) {
        // Alternate streams even if a high-refresh source keeps producing frames.
        for (int i = 0; i < 3; ++i) {
            auto frame = pool.TryGetNextFrame();
            if (!frame) break;
            const auto size = frame.ContentSize();
            if (sample.x < 0 || sample.y < 0 || sample.x >= size.Width || sample.y >= size.Height)
                throw std::runtime_error("Captured marker moved outside the frame");
            winrt::com_ptr<ID3D11Texture2D> texture;
            auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(texture.put())));
            const D3D11_BOX box{UINT(sample.x), UINT(sample.y), 0, UINT(sample.x + 1), UINT(sample.y + 1), 1};
            context->CopySubresourceRegion(stage, 0, 0, 0, 0, texture.get(), 0, &box);
            D3D11_MAPPED_SUBRESOURCE mapped{};
            winrt::check_hresult(context->Map(stage, 0, D3D11_MAP_READ, 0, &mapped));
            const auto p = static_cast<const BYTE*>(mapped.pData);
            const std::array<int, 3> rgb{p[2], p[1], p[0]};
            context->Unmap(stage, 0);
            // The authored game encodes nine bits as eight widely spaced levels per channel.
            int marker = 0;
            bool valid = true;
            for (int channel = 0; channel < 3; ++channel) {
                const int digit = (rgb[channel] - 18 + 16) / 32;
                if (digit < 0 || digit > 7 || std::abs(rgb[channel] - (18 + 32 * digit)) > 8) valid = false;
                else marker |= digit << (3 * channel);
            }
            if (!valid || marker == previous) continue;
            previous = marker;
            const long long compositorTime = frame.SystemRelativeTime().count();
            std::printf("{\"side\":\"%s\",\"marker\":%d,\"compositor_100ns\":%lld}\n", side, marker, compositorTime);
            std::fflush(stdout);
            if (marker == 511) sawLast = true;
        }
    }
};
}

void WatchPlayerMarkers(HWND source, RECT gameClient, HWND output, RECT picture) {
    winrt::com_ptr<ID3D11Device> device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    winrt::check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, context.put()));
    winrt::com_ptr<::IInspectable> interop;
    winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(device.as<IDXGIDevice>().get(), interop.put()));
    const auto direct = interop.as<IDirect3DDevice>();
    D3D11_TEXTURE2D_DESC desc{.Width=1, .Height=1, .MipLevels=1, .ArraySize=1, .Format=DXGI_FORMAT_B8G8R8A8_UNORM,
        .SampleDesc={1, 0}, .Usage=D3D11_USAGE_STAGING, .CPUAccessFlags=D3D11_CPU_ACCESS_READ};
    winrt::com_ptr<ID3D11Texture2D> stage;
    winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, stage.put()));
    MarkerStream original, enlarged;
    original.Start(source, gameClient, direct);
    enlarged.Start(output, picture, direct);
    const HANDLE signals[]{original.event->get(), enlarged.event->get()};
    std::puts("{\"ready\":true}");
    std::fflush(stdout);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    while (!original.sawLast || !enlarged.sawLast) {
        if (GetForegroundWindow() != source || GetPropW(output, L"VN.PresentationReady") != source ||
            !IsWindowVisible(output)) throw std::runtime_error("The owned game or presentation changed");
        if (std::chrono::steady_clock::now() >= until) throw std::runtime_error("Both surfaces must show the final marker");
        if (WaitForMultipleObjects(2, signals, FALSE, 60) == WAIT_FAILED) winrt::throw_last_error();
        original.Read("game", context.get(), stage.get());
        enlarged.Read("picture", context.get(), stage.get());
    }
    original.session.Close();
    enlarged.session.Close();
    original.pool.Close();
    enlarged.pool.Close();
}
