// SPDX-License-Identifier: GPL-3.0-only
#include "WgcSourceColor.h"

#include <d3d11.h>
#include <DirectXPackedVector.h>
#include <dxgi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <thread>

namespace {

using namespace winrt::Windows::Graphics;
using namespace winrt::Windows::Graphics::Capture;
using namespace winrt::Windows::Graphics::DirectX;
using namespace winrt::Windows::Graphics::DirectX::Direct3D11;
using namespace winrt::Windows::Foundation::Metadata;

constexpr int SamplesPerSide = 16;

struct ColorSamples {
	SizeInt32 size{};
	std::array<std::array<float, 4>, SamplesPerSide * SamplesPerSide> rgba{};
};

ColorSamples CaptureColors(HWND window, DirectXPixelFormat format) {
	auto factory = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
	GraphicsCaptureItem item{ nullptr };
	winrt::check_hresult(factory->CreateForWindow(
		window, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item)
	));
	winrt::com_ptr<ID3D11Device> device;
	winrt::com_ptr<ID3D11DeviceContext> context;
	winrt::check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
		D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, context.put()
	));
	winrt::com_ptr<::IInspectable> inspectable;
	winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(device.as<IDXGIDevice>().get(), inspectable.put()));
	auto pool = Direct3D11CaptureFramePool::CreateFreeThreaded(inspectable.as<IDirect3DDevice>(), format, 2, item.Size());
	auto session = pool.CreateCaptureSession(item);
	if (ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsCursorCaptureEnabled")) {
		session.IsCursorCaptureEnabled(false);
	}
	session.StartCapture();

	Direct3D11CaptureFrame frame{ nullptr };
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
	while (!(frame = pool.TryGetNextFrame()) && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	if (!frame) {
		throw std::runtime_error("Original fixture did not produce a color frame");
	}
	const SizeInt32 size = frame.ContentSize();
	winrt::com_ptr<ID3D11Texture2D> input;
	auto surface = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
	winrt::check_hresult(surface->GetInterface(IID_PPV_ARGS(input.put())));
	D3D11_TEXTURE2D_DESC desc{};
	input->GetDesc(&desc);
	const bool linear = format == DirectXPixelFormat::R16G16B16A16Float;
	const auto textureFormat = linear ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
	if (size.Width < 32 || size.Height < 32 || UINT(size.Width) > desc.Width ||
		UINT(size.Height) > desc.Height || desc.Format != textureFormat) {
		throw std::runtime_error("Unexpected WGC color dimensions or DXGI format");
	}
	desc.Usage = D3D11_USAGE_STAGING;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	desc.BindFlags = 0;
	desc.MiscFlags = 0;
	winrt::com_ptr<ID3D11Texture2D> readback;
	winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, readback.put()));
	context->CopyResource(readback.get(), input.get());

	ColorSamples output{ size };
	D3D11_MAPPED_SUBRESOURCE mapped{};
	winrt::check_hresult(context->Map(readback.get(), 0, D3D11_MAP_READ, 0, &mapped));
	for (int y = 1; y <= SamplesPerSide; ++y) {
		const auto* row = static_cast<const uint8_t*>(mapped.pData) + size_t(y * size.Height / 17) * mapped.RowPitch;
		for (int x = 1; x <= SamplesPerSide; ++x) {
			const int index = 4 * (x * size.Width / 17);
			auto& result = output.rgba[size_t(y - 1) * SamplesPerSide + (x - 1)];
			if (linear) {
				const auto* pixel = reinterpret_cast<const uint16_t*>(row) + index;
				using ::DirectX::PackedVector::XMConvertHalfToFloat;
				result = { XMConvertHalfToFloat(pixel[0]), XMConvertHalfToFloat(pixel[1]),
					XMConvertHalfToFloat(pixel[2]), XMConvertHalfToFloat(pixel[3]) };
			} else {
				const auto* pixel = row + index;
				result = { float(pixel[2]), float(pixel[1]), float(pixel[0]), float(pixel[3]) / 255.0f };
			}
		}
	}
	context->Unmap(readback.get(), 0);
	frame.Close();
	session.Close();
	pool.Close();
	return output;
}

}

void ProbeSourceColor(HWND knownFixture, float referenceWhiteNits) {
	const auto encoded = CaptureColors(knownFixture, DirectXPixelFormat::B8G8R8A8UIntNormalized);
	const auto linear = CaptureColors(knownFixture, DirectXPixelFormat::R16G16B16A16Float);
	const auto encodedAfter = CaptureColors(knownFixture, DirectXPixelFormat::B8G8R8A8UIntNormalized);
	if (encoded.size.Width != linear.size.Width || encoded.size.Height != linear.size.Height ||
		encoded.size.Width != encodedAfter.size.Width || encoded.size.Height != encodedAfter.size.Height) {
		throw std::runtime_error("The original fixture changed size between WGC captures");
	}
	const auto encode = [&](float sample) {
		const float normalized = std::clamp(sample * 80.0f / referenceWhiteNits, 0.0f, 1.0f);
		const float result = normalized <= 0.0031308f ? 12.92f * normalized
			: 1.055f * std::pow(normalized, 1.0f / 2.4f) - 0.055f;
		return result * 255.0f;
	};
	unsigned nonzero = 0, exact = 0, withinOne = 0, opaque = 0, aboveReferenceWhite = 0;
	unsigned unstable = 0, translucent = 0, alphaReappliedWithinOne = 0, directTranslucentWithinOne = 0;
	int maximum = 0, opaqueMaximum = 0, translucentMaximum = 0, alphaReappliedMaximum = 0;
	float peak = 0;
	for (size_t pixel = 0; pixel < linear.rgba.size(); ++pixel) {
		const auto& nonlinearColor = encoded.rgba[pixel];
		const auto& linearColor = linear.rgba[pixel];
		if (nonlinearColor != encodedAfter.rgba[pixel]) {
			++unstable;
			continue;
		}
		const float alpha = linearColor[3];
		if (!std::isfinite(alpha) || alpha < 0.0f || alpha > 1.0f) {
			throw std::runtime_error("Invalid alpha sample in the WGC comparison texture");
		}
		opaque += alpha == 1.0f;
		translucent += alpha > 0.0f && alpha < 1.0f;
		nonzero += std::max({ nonlinearColor[0], nonlinearColor[1], nonlinearColor[2] }) > 8.0f;
		for (size_t channel = 0; channel < 3; ++channel) {
			const float input = linearColor[channel];
			if (!std::isfinite(input)) {
				throw std::runtime_error("Non-finite value in the WGC comparison texture");
			}
			peak = std::max(peak, input);
			aboveReferenceWhite += input * 80.0f > referenceWhiteNits;
			const int expected = int(nonlinearColor[channel]);
			const int deviation = std::abs(expected - int(std::lround(encode(input))));
			exact += deviation == 0;
			withinOne += deviation <= 1;
			maximum = std::max(maximum, deviation);
			if (alpha == 1.0f) {
				opaqueMaximum = std::max(opaqueMaximum, deviation);
			} else if (alpha > 0.0f) {
				const int reconstructed = int(std::lround(encode(input / alpha) * alpha));
				const int adjusted = std::abs(expected - reconstructed);
				translucentMaximum = std::max(translucentMaximum, deviation);
				directTranslucentWithinOne += deviation <= 1;
				alphaReappliedMaximum = std::max(alphaReappliedMaximum, adjusted);
				alphaReappliedWithinOne += adjusted <= 1;
			}
		}
	}
	if (nonzero < 20) {
		throw std::runtime_error("Color comparison needs a populated original frame");
	}
	std::printf("{\"status\":\"observed\",\"width\":%d,\"height\":%d,\"pixels\":%zu,\"reference_white_nits\":%g,"
		"\"unstable_bgra_pixels\":%u,\"exact_channels\":%u,\"within_one_channels\":%u,\"max_code_delta\":%d,"
		"\"opaque_linear_pixels\":%u,\"opaque_max_code_delta\":%d,\"translucent_linear_pixels\":%u,"
		"\"translucent_max_code_delta\":%d,\"translucent_within_one_channels\":%u,"
		"\"alpha_reapplied_max_delta\":%d,\"alpha_reapplied_within_one_channels\":%u,"
		"\"above_reference_white_channels\":%u,\"linear_peak\":%g}\n",
		linear.size.Width, linear.size.Height, linear.rgba.size(), double(referenceWhiteNits), unstable, exact, withinOne,
		maximum, opaque, opaqueMaximum, translucent, translucentMaximum, directTranslucentWithinOne,
		alphaReappliedMaximum, alphaReappliedWithinOne, aboveReferenceWhite, double(peak));
}
