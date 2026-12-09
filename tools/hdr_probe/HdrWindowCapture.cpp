// SPDX-License-Identifier: GPL-3.0-only
// Known linear test values in an owned FP16 flip-model window.
#include <windows.h>
#include <d3d11.h>
#include <DirectXPackedVector.h>
#include <dwmapi.h>
#include <dxgi1_4.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace winrt::Windows::Graphics;
using namespace winrt::Windows::Graphics::Capture;
using namespace winrt::Windows::Graphics::DirectX;
using namespace winrt::Windows::Graphics::DirectX::Direct3D11;
using namespace winrt::Windows::Foundation::Metadata;
using ::DirectX::PackedVector::XMConvertFloatToHalf;
using ::DirectX::PackedVector::XMConvertHalfToFloat;

using Channels = std::array<float, 3>;
constexpr int Width = 384;
constexpr int Height = 216;
constexpr int Columns = 6;
constexpr int Rows = 3;
constexpr std::array<Channels, Columns * Rows> Patterns{{
	{0, 0, 0}, {.18f, .18f, .18f}, {.75f, .75f, .75f}, {1, 1, 1}, {2.5375f, 2.5375f, 2.5375f}, {5, 5, 5},
	{.75f, .30f, .10f}, {1.5f, .60f, .20f}, {3.0f, 1.20f, .40f}, {.06f, .80f, .10f}, {.12f, 1.60f, .20f}, {.24f, 3.20f, .40f},
	{.7f, .07f, .14f}, {.07f, .14f, .7f}, {1.2f, .50f, .14f}, {.20f, .75f, 1.8f}, {-.10f, .50f, .30f}, {.3f, -.10f, .50f}
}};

struct HdrWindow {
	winrt::com_ptr<ID3D11Device> device;
	winrt::com_ptr<ID3D11DeviceContext> context;
	winrt::com_ptr<IDXGISwapChain3> swapChain;
	IDirect3DDevice wrapped{ nullptr };

	explicit HdrWindow(HWND target) {
		winrt::check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
			D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, context.put()));
		const auto dxgi = device.as<IDXGIDevice>();
		winrt::com_ptr<IDXGIAdapter> adapter;
		winrt::check_hresult(dxgi->GetAdapter(adapter.put()));
		winrt::com_ptr<IDXGIFactory2> factory;
		winrt::check_hresult(adapter->GetParent(IID_PPV_ARGS(factory.put())));
		const DXGI_SWAP_CHAIN_DESC1 description{
			.Width = Width, .Height = Height, .Format = DXGI_FORMAT_R16G16B16A16_FLOAT, .SampleDesc = {1, 0},
			.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = 2, .Scaling = DXGI_SCALING_STRETCH,
			.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, .AlphaMode = DXGI_ALPHA_MODE_IGNORE
		};
		winrt::com_ptr<IDXGISwapChain1> first;
		winrt::check_hresult(factory->CreateSwapChainForHwnd(device.get(), target, &description, nullptr, nullptr, first.put()));
		swapChain = first.as<IDXGISwapChain3>();
		UINT support = 0;
		winrt::check_hresult(swapChain->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, &support));
		if (!(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)) {
			throw std::runtime_error("The current output does not support presenting an FP16 scRGB swapchain");
		}
		winrt::check_hresult(swapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709));
		winrt::com_ptr<::IInspectable> inspectable;
		winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.get(), inspectable.put()));
		wrapped = inspectable.as<IDirect3DDevice>();
	}

	void Present() {
		using HalfPixel = std::array<uint16_t, 4>;
		std::vector<HalfPixel> pixels(size_t(Width) * Height);
		for (int y = 0; y < Height; ++y) {
			for (int x = 0; x < Width; ++x) {
				const auto& value = Patterns[size_t(y * Rows / Height) * Columns + (x * Columns / Width)];
				pixels[size_t(y) * Width + x] = {XMConvertFloatToHalf(value[0]), XMConvertFloatToHalf(value[1]),
					XMConvertFloatToHalf(value[2]), XMConvertFloatToHalf(1)};
			}
		}
		winrt::com_ptr<ID3D11Texture2D> back;
		winrt::check_hresult(swapChain->GetBuffer(0, IID_PPV_ARGS(back.put())));
		context->UpdateSubresource(back.get(), 0, nullptr, pixels.data(), UINT(Width * sizeof(HalfPixel)), 0);
		winrt::check_hresult(swapChain->Present(1, 0));
		winrt::check_hresult(DwmFlush());
	}
};

using SampleList = std::array<Channels, Patterns.size()>;

SampleList Sample(HdrWindow& producer, const GraphicsCaptureItem& item, bool linear) {
	const auto format = linear ? DirectXPixelFormat::R16G16B16A16Float : DirectXPixelFormat::B8G8R8A8UIntNormalized;
	auto pool = Direct3D11CaptureFramePool::CreateFreeThreaded(producer.wrapped, format, 3, item.Size());
	auto session = pool.CreateCaptureSession(item);
	if (ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsCursorCaptureEnabled")) {
		session.IsCursorCaptureEnabled(false);
	}
	session.StartCapture();
	producer.Present();
	producer.Present();

	const auto deadline = std::chrono::steady_clock::now() + 3s;
	Direct3D11CaptureFrame frame{ nullptr };
	while (!(frame = pool.TryGetNextFrame()) && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(5ms);
	}
	if (!frame) throw std::runtime_error("No WGC frame from the owned FP16 swapchain");
	while (auto newer = pool.TryGetNextFrame()) frame = std::move(newer);
	if (const auto size = frame.ContentSize(); size.Width != Width || size.Height != Height) {
		throw std::runtime_error("Unexpected FP16 fixture content size");
	}
	winrt::com_ptr<ID3D11Texture2D> source;
	const auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
	winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(source.put())));
	D3D11_TEXTURE2D_DESC desc{};
	source->GetDesc(&desc);
	if (desc.Width != Width || desc.Height != Height ||
		desc.Format != (linear ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM)) {
		throw std::runtime_error("Unexpected WGC surface extent or format");
	}
	desc.Usage = D3D11_USAGE_STAGING;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	desc.BindFlags = 0;
	desc.MiscFlags = 0;
	winrt::com_ptr<ID3D11Texture2D> readback;
	winrt::check_hresult(producer.device->CreateTexture2D(&desc, nullptr, readback.put()));
	producer.context->CopyResource(readback.get(), source.get());
	D3D11_MAPPED_SUBRESOURCE data{};
	winrt::check_hresult(producer.context->Map(readback.get(), 0, D3D11_MAP_READ, 0, &data));
	SampleList samples{};
	for (size_t i = 0; i < samples.size(); ++i) {
		const auto y = (2 * (i / Columns) + 1) * Height / (2 * Rows);
		const auto x = (2 * (i % Columns) + 1) * Width / (2 * Columns);
		const auto* row = static_cast<const uint8_t*>(data.pData) + y * data.RowPitch;
		if (linear) {
			const auto* pixel = reinterpret_cast<const uint16_t*>(row) + 4 * x;
			samples[i] = {XMConvertHalfToFloat(pixel[0]), XMConvertHalfToFloat(pixel[1]), XMConvertHalfToFloat(pixel[2])};
		} else {
			const auto* pixel = row + 4 * x;
			samples[i] = {float(pixel[2]), float(pixel[1]), float(pixel[0])};
		}
	}
	producer.context->Unmap(readback.get(), 0);
	frame.Close();
	session.Close();
	pool.Close();
	return samples;
}

void Run(HWND window, HdrWindow& producer) {
	producer.Present();
	const auto factory = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
	GraphicsCaptureItem item{ nullptr };
	winrt::check_hresult(factory->CreateForWindow(window, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item)));
	const auto linear = Sample(producer, item, true);
	const auto nonlinear = Sample(producer, item, false);
	if (linear[3][0] < 0.1f || nonlinear[3][0] < 20) throw std::runtime_error("Capture did not observe the white fixture patch");
	std::puts("{\"status\":\"observed\",\"source_swapchain\":\"scRGB FP16\",\"patches\":[");
	for (size_t i = 0; i < Patterns.size(); ++i) {
		const auto& p = Patterns[i];
		const auto& h = linear[i];
		const auto& s = nonlinear[i];
		if (!std::isfinite(h[0]) || !std::isfinite(h[1]) || !std::isfinite(h[2])) {
			throw std::runtime_error("The FP16 capture contained a non-finite sample");
		}
		std::printf("%s{\"expected_linear\":[%g,%g,%g],\"captured_fp16\":[%g,%g,%g],\"captured_sdr\":[%.0f,%.0f,%.0f]}\n",
			i ? "," : "", double(p[0]), double(p[1]), double(p[2]), double(h[0]), double(h[1]), double(h[2]),
			double(s[0]), double(s[1]), double(s[2]));
	}
	std::puts("]}");
}

void Serve(HWND window, HdrWindow& producer, int milliseconds) {
	producer.Present();
	std::printf("{\"event\":\"ready\",\"pid\":%lu,\"hwnd\":%llu,\"width\":%d,\"height\":%d}\n",
		GetCurrentProcessId(), static_cast<unsigned long long>(reinterpret_cast<UINT_PTR>(window)), Width, Height);
	std::fflush(stdout);
	const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
	MSG msg{};
	while (IsWindow(window) && std::chrono::steady_clock::now() < end) {
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
			DispatchMessageW(&msg);
		}
		if (IsWindow(window)) {
			producer.Present();
			std::this_thread::sleep_for(75ms);
		}
	}
}

}

int wmain(int argc, wchar_t** argv) {
	try {
		int duration = 0;
		if (argc == 3 && std::wstring_view(argv[1]) == L"--serve") {
			wchar_t* end = nullptr;
			const long extent = std::wcstol(argv[2], &end, 10);
			if (end == argv[2] || *end || extent < 3000 || extent > 120000) {
				throw std::runtime_error("Serve duration must be 3000 through 120000 milliseconds");
			}
			duration = int(extent);
		} else if (argc != 1) {
			throw std::runtime_error("Expected no options or --serve with duration in milliseconds");
		}
		winrt::init_apartment();
		SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
		const HWND originalForeground = GetForegroundWindow();
		const auto module = GetModuleHandleW(nullptr);
		constexpr wchar_t windowClass[] = L"VN Upscaler scRGB Patch Lab";
		WNDCLASSW cls{};
		cls.hInstance = module;
		cls.lpszClassName = windowClass;
		cls.lpfnWndProc = DefWindowProcW;
		if (!RegisterClassW(&cls)) winrt::throw_last_error();
		const HWND window = CreateWindowExW(WS_EX_NOACTIVATE, windowClass, windowClass, WS_POPUP,
			32, 32, Width, Height, nullptr, nullptr, module, nullptr);
		if (!window) winrt::throw_last_error();
		ShowWindow(window, SW_SHOWNOACTIVATE);
		{
			HdrWindow producer(window);
			if (duration) {
				Serve(window, producer, duration);
			} else {
				Run(window, producer);
			}
		}
		if (IsWindow(window)) DestroyWindow(window);
		if (GetForegroundWindow() != originalForeground) throw std::runtime_error("Independent foreground state changed during observation");
		return 0;
	} catch (const winrt::hresult_error& error) {
		std::fwprintf(stderr, L"scRGB lab HRESULT 0x%08lx: %ls\n", static_cast<unsigned long>(error.code().value), error.message().c_str());
	} catch (const std::exception& error) {
		std::fprintf(stderr, "scRGB lab: %s\n", error.what());
	}
	return 1;
}
