// SPDX-License-Identifier: GPL-3.0-only
// This lab owns its Win32 source and reads no other window.
#include <windows.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using namespace winrt::Windows::Graphics;
using namespace winrt::Windows::Graphics::Capture;
using namespace winrt::Windows::Graphics::DirectX;
using namespace winrt::Windows::Graphics::DirectX::Direct3D11;
using namespace winrt::Windows::Foundation::Metadata;

constexpr int Width = 384;
constexpr int Height = 256;
constexpr size_t Area = Width * Height;
constexpr size_t PoolSize = 4;
constexpr std::array<RECT, 12> Tiles{{
	{52, 44, 89, 73}, {256, 44, 299, 81}, {52, 172, 107, 211}, {252, 172, 309, 223},
	{25, 97, 78, 131}, {120, 18, 157, 53}, {119, 71, 173, 119}, {204, 93, 255, 133},
	{310, 100, 361, 132}, {329, 170, 370, 206}, {125, 159, 158, 198}, {177, 195, 222, 229},
}};
constexpr wchar_t SourceClass[] = L"VN UpScaler WGC Dirty Region Lab";

unsigned tiles = 0;

void Fill(HDC target, const RECT& rect, COLORREF color) noexcept {
	const HBRUSH brush = CreateSolidBrush(color);
	if (brush) {
		FillRect(target, &rect, brush);
		DeleteObject(brush);
	}
}

LRESULT CALLBACK SourceProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
	if (message == WM_ERASEBKGND) {
		return 1;
	}
	if (message == WM_PAINT) {
		PAINTSTRUCT paint{};
		const HDC hdc = BeginPaint(window, &paint);
		Fill(hdc, paint.rcPaint, RGB(28, 45, 73));
		for (size_t i = 0; i < Tiles.size(); ++i) {
			if (tiles & (1u << i)) {
				Fill(hdc, Tiles[i], RGB(183 - 21 * i, 233, 62 + 43 * i));
			}
		}
		EndPaint(window, &paint);
		return 0;
	}
	return DefWindowProcW(window, message, wParam, lParam);
}

void Toggle(HWND window, size_t index) {
	tiles ^= 1u << index;
	InvalidateRect(window, &Tiles[index], FALSE);
	UpdateWindow(window);
	winrt::check_hresult(DwmFlush());
}

struct Image {
	std::vector<uint32_t> pixels;
	std::vector<uint8_t> reported;
	unsigned reportedRectCount = 0;
};

class Capture final {
public:
	explicit Capture(HWND window) {
		winrt::check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
			D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, _device.put(), nullptr, _context.put()));
		winrt::com_ptr<::IInspectable> wrapper;
		winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(_device.as<IDXGIDevice>().get(), wrapper.put()));
		const auto factory = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
		GraphicsCaptureItem item{ nullptr };
		winrt::check_hresult(factory->CreateForWindow(window, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item)));
		const SizeInt32 expected{ Width, Height };
		if (const auto size = item.Size(); size.Width != Width || size.Height != Height) {
			throw std::runtime_error("The owned fixture must have a native-size capture item");
		}
		_pool = Direct3D11CaptureFramePool::CreateFreeThreaded(wrapper.as<IDirect3DDevice>(),
			DirectXPixelFormat::B8G8R8A8UIntNormalized, int(PoolSize), expected);
		_session = _pool.CreateCaptureSession(item);
		_session.IsCursorCaptureEnabled(false);
		_session.DirtyRegionMode(GraphicsCaptureDirtyRegionMode::ReportOnly);
		_session.StartCapture();
	}

	~Capture() {
		try {
			_session.Close();
			_pool.Close();
		} catch (const winrt::hresult_error&) {
		}
	}

	bool Next(Image& image, Clock::time_point deadline) {
		Direct3D11CaptureFrame frame{ nullptr };
		while (!(frame = _pool.TryGetNextFrame()) && Clock::now() < deadline) {
			std::this_thread::sleep_for(3ms);
		}
		if (!frame) {
			return false;
		}
		const auto size = frame.ContentSize();
		if (size.Width != Width || size.Height != Height || frame.DirtyRegionMode() != GraphicsCaptureDirtyRegionMode::ReportOnly) {
			throw std::runtime_error("Unexpected dirty metadata mode or captured extent");
		}
		winrt::com_ptr<ID3D11Texture2D> source;
		const auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
		winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(source.put())));
		if (!_readback) {
			D3D11_TEXTURE2D_DESC desc{};
			source->GetDesc(&desc);
			if (desc.Width != Width || desc.Height != Height || desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
				throw std::runtime_error("Unexpected hardware texture dimensions or format");
			}
			desc.Usage = D3D11_USAGE_STAGING;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			desc.BindFlags = 0;
			desc.MiscFlags = 0;
			winrt::check_hresult(_device->CreateTexture2D(&desc, nullptr, _readback.put()));
		}
		image.pixels.resize(Area);
		image.reported.assign(Area, 0);
		const auto regions = frame.DirtyRegions();
		image.reportedRectCount = regions.Size();
		for (const auto& r : regions) {
			const int left = std::clamp(r.X, 0, Width);
			const int top = std::clamp(r.Y, 0, Height);
			const int right = int(std::clamp(int64_t(r.X) + r.Width, int64_t(left), int64_t(Width)));
			const int bottom = int(std::clamp(int64_t(r.Y) + r.Height, int64_t(top), int64_t(Height)));
			for (int y = top; y < bottom; ++y) {
				std::fill_n(image.reported.data() + size_t(y) * Width + left, right - left, uint8_t(1));
			}
		}
		_context->CopyResource(_readback.get(), source.get());
		D3D11_MAPPED_SUBRESOURCE mapped{};
		winrt::check_hresult(_context->Map(_readback.get(), 0, D3D11_MAP_READ, 0, &mapped));
		for (int y = 0; y < Height; ++y) {
			std::memcpy(image.pixels.data() + size_t(y) * Width,
				static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch, Width * sizeof(uint32_t));
		}
		_context->Unmap(_readback.get(), 0);
		return true;
	}

private:
	winrt::com_ptr<ID3D11Device> _device;
	winrt::com_ptr<ID3D11DeviceContext> _context;
	winrt::com_ptr<ID3D11Texture2D> _readback;
	Direct3D11CaptureFramePool _pool{ nullptr };
	GraphicsCaptureSession _session{ nullptr };
};

struct Difference {
	unsigned changed = 0;
	unsigned outside = 0;
	unsigned estimated = 0;
};

Difference Compare(const Image& from, const Image& to, const std::vector<uint8_t>& damage) noexcept {
	Difference result;
	for (size_t i = 0; i < Area; ++i) {
		const bool changed = (from.pixels[i] & 0xFFFFFFu) != (to.pixels[i] & 0xFFFFFFu);
		result.changed += changed;
		result.outside += changed && !damage[i];
		result.estimated += damage[i] != 0;
	}
	return result;
}

unsigned TileArea(size_t i) noexcept {
	const auto& r = Tiles[i];
	return unsigned((r.right - r.left) * (r.bottom - r.top));
}

void RunQueuedChanges(HWND window, Capture& capture, Image& before, size_t count, const char* label) {
	unsigned expected = 0;
	for (size_t i = 0; i < count; ++i) {
		Toggle(window, i);
		expected += TileArea(i);
		std::this_thread::sleep_for(35ms); // Let DWM submit several changes before reading the queue.
	}
	std::vector<uint8_t> availableUnion(Area);
	const auto deadline = Clock::now() + 4s;
	Image last;
	Difference latest, combined;
	unsigned frames = 0;
	while (capture.Next(last, deadline)) {
		++frames;
		for (size_t pixel = 0; pixel < Area; ++pixel) {
			availableUnion[pixel] |= last.reported[pixel];
		}
		latest = Compare(before, last, last.reported);
		combined = Compare(before, last, availableUnion);
		if (latest.changed >= expected) {
			break;
		}
	}
	if (latest.changed != expected) {
		throw std::runtime_error("Could not observe all queued GDI tile changes in the newest real WGC frame");
	}
	std::printf(",\"%s\":{\"submitted_changes\":%zu,\"retained_frames\":%u,\"changed\":%u,\"latest_reported\":%u,"
		"\"outside_latest\":%u,\"outside_available_union\":%u}",
		label, count, frames, latest.changed, latest.estimated, latest.outside, combined.outside);
	before = std::move(last);
}

void Run(HWND window) {
	Capture capture(window);
	Image before;
	if (!capture.Next(before, Clock::now() + 5s)) {
		throw std::runtime_error("The owned fixture did not produce a first frame");
	}
	std::printf("{\"status\":\"observed\",\"width\":%d,\"height\":%d,\"pool_size\":%zu,\"serial\":[", Width, Height, PoolSize);
	for (size_t i = 0; i < PoolSize; ++i) {
		Toggle(window, i);
		const auto deadline = Clock::now() + 3s;
		Image after;
		Difference change;
		while (capture.Next(after, deadline)) {
			change = Compare(before, after, after.reported);
			if (change.changed >= TileArea(i)) {
				break;
			}
		}
		if (change.changed != TileArea(i)) {
			throw std::runtime_error("The serial capture diff did not match the known GDI tile area");
		}
		std::printf("%s{\"tile\":%zu,\"changed\":%u,\"outside_report\":%u,\"reported\":%u,\"rectangles\":%u}",
			i ? "," : "", i, change.changed, change.outside, change.estimated, after.reportedRectCount);
		before = std::move(after);
	}
	std::printf("]");
	RunQueuedChanges(window,capture,before,PoolSize,"burst");
	RunQueuedChanges(window,capture,before,Tiles.size(),"overflow");
	std::puts("}");
}

}

int wmain() {
	try {
		winrt::init_apartment();
		if (!ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"DirtyRegionMode") ||
			!ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.Direct3D11CaptureFrame", L"DirtyRegions")) {
			std::puts("{\"status\":\"unsupported\"}");
			return 4;
		}
		SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
		const HMODULE instance = GetModuleHandleW(nullptr);
		WNDCLASSW cls{};
		cls.hInstance = instance;
		cls.lpszClassName = SourceClass;
		cls.lpfnWndProc = SourceProcedure;
		if (!RegisterClassW(&cls)) {
			winrt::throw_last_error();
		}
		const HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_APPWINDOW, SourceClass, SourceClass, WS_POPUP,
			32, 32, Width, Height, nullptr, nullptr, instance, nullptr);
		if (!window) {
			winrt::throw_last_error();
		}
		ShowWindow(window, SW_SHOWNOACTIVATE);
		UpdateWindow(window);
		winrt::check_hresult(DwmFlush());
		Run(window);
		DestroyWindow(window);
		return 0;
	} catch (const winrt::hresult_error& error) {
		std::fwprintf(stderr, L"WGC dirty probe HRESULT 0x%08lx: %ls\n", static_cast<unsigned long>(error.code().value), error.message().c_str());
	} catch (const std::exception& error) {
		std::fprintf(stderr, "WGC dirty probe: %s\n", error.what());
	}
	return 1;
}
