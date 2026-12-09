#include "UipiVisualCapture.h"

#include <d3d11.h>
#include <dxgi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <chrono>
#include <cstdint>
#include <thread>

namespace UipiFixture {
namespace {

using namespace winrt::Windows::Graphics::Capture;
using namespace winrt::Windows::Graphics::DirectX;
using namespace winrt::Windows::Graphics::DirectX::Direct3D11;

bool HasMarker(ID3D11Device* device, ID3D11DeviceContext* context, const Direct3D11CaptureFrame& frame) {
	const auto size = frame.ContentSize();
	if (size.Width != Width || size.Height != Height) {
		return false;
	}
	const auto surface = frame.Surface();
	if (!surface) {
		return false;
	}
	const auto access = surface.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
	winrt::com_ptr<ID3D11Texture2D> texture;
	winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(texture.put())));
	if (!texture) {
		return false;
	}
	D3D11_TEXTURE2D_DESC desc{};
	texture->GetDesc(&desc);
	if (desc.Width < UINT(Width) || desc.Height < UINT(Height) || desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
		return false;
	}
	desc.Usage = D3D11_USAGE_STAGING;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	desc.BindFlags = 0;
	desc.MiscFlags = 0;
	winrt::com_ptr<ID3D11Texture2D> staging;
	winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, staging.put()));
	context->CopyResource(staging.get(), texture.get());
	D3D11_MAPPED_SUBRESOURCE mapped{};
	winrt::check_hresult(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
	if (!mapped.pData || mapped.RowPitch < UINT(4 * Width)) {
		context->Unmap(staging.get(), 0);
		return false;
	}
	bool matches = true;
	for (const LONG y : { Height / 4, Height / 2, 3 * Height / 4 }) {
		const auto* row = static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch;
		for (size_t bar = 0; bar < Colors.size(); ++bar) {
			const auto* pixel = row + 4 * ((2 * bar + 1) * size_t(Width) / (2 * Colors.size()));
			matches = matches && RGB(pixel[2], pixel[1], pixel[0]) == Colors[bar];
		}
	}
	context->Unmap(staging.get(), 0);
	return matches;
}

HRESULT ReadWgc(HWND verifiedTarget, CaptureStage& stage) {
	stage = CaptureStage::Apartment;
	// Each probe role uses one WGC session. Keep its apartment alive through process exit.
	winrt::init_apartment(winrt::apartment_type::multi_threaded);
	stage = CaptureStage::Item;
	const auto factory = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
	GraphicsCaptureItem item{ nullptr };
	winrt::check_hresult(factory->CreateForWindow(
		verifiedTarget, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item)));
	const auto size = item.Size();
	if (size.Width != Width || size.Height != Height) {
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	}
	stage = CaptureStage::Device;
	winrt::com_ptr<ID3D11Device> device;
	winrt::com_ptr<ID3D11DeviceContext> context;
	winrt::check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
		D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, context.put()));
	winrt::com_ptr<::IInspectable> inspectable;
	winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(device.as<IDXGIDevice>().get(), inspectable.put()));
	stage = CaptureStage::FramePool;
	auto pool = Direct3D11CaptureFramePool::CreateFreeThreaded(inspectable.as<IDirect3DDevice>(),
		DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, size);
	stage = CaptureStage::Session;
	auto session = pool.CreateCaptureSession(item);
	session.IsCursorCaptureEnabled(false);
	session.StartCapture();

	stage = CaptureStage::Readback;
	HRESULT outcome = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
	while (std::chrono::steady_clock::now() < deadline) {
		if (const auto frame = pool.TryGetNextFrame()) {
			const bool matches = HasMarker(device.get(), context.get(), frame);
			frame.Close();
			outcome = matches ? S_OK : HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
			if (matches) {
				break;
			}
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(15));
	}
	session.Close();
	pool.Close();
	return outcome;
}

}

HRESULT ReadMarkerWithWgc(HWND verifiedTarget, CaptureStage& stage) noexcept {
	try {
		return ReadWgc(verifiedTarget, stage);
	} catch (const winrt::hresult_error& error) {
		return error.code();
	} catch (...) {
		return E_FAIL;
	}
}

const char* CaptureStageName(CaptureStage stage) noexcept {
	switch (stage) {
	case CaptureStage::Apartment: return "WinRT apartment";
	case CaptureStage::Item: return "window capture item";
	case CaptureStage::Device: return "D3D11 capture device";
	case CaptureStage::FramePool: return "frame pool";
	case CaptureStage::Session: return "capture session";
	case CaptureStage::Readback: return "frame readback";
	default: return "unknown stage";
	}
}

}
