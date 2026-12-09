// SPDX-License-Identifier: GPL-3.0-only
#include <Windows.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <cwchar>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace winrt::Windows::Graphics;
using namespace winrt::Windows::Graphics::Capture;
using namespace winrt::Windows::Graphics::DirectX;
using namespace winrt::Windows::Graphics::DirectX::Direct3D11;
using winrt::Windows::Foundation::Metadata::ApiInformation;

constexpr wchar_t FixtureClass[] = L"VNUpscalerOriginalWgcSecondaryFixture";
constexpr int Width = 640;
constexpr int Height = 400;
constexpr RECT PaintPatch{ 30, 62, 66, 88 };
constexpr COLORREF PrimaryColor = RGB(44, 82, 126);
constexpr COLORREF PaintedColor = RGB(241, 173, 35);
constexpr COLORREF OwnedColor = RGB(214, 54, 81);
constexpr COLORREF UnownedNormalColor = RGB(58, 184, 101);
constexpr COLORREF UnownedPopupColor = RGB(173, 98, 224);
constexpr COLORREF ExternalPopupColor = RGB(245, 104, 23);
constexpr wchar_t ExternalPopupTitle[] = L"VN WGC fixture separate-process popup";
constexpr std::array<POINT, 5> Samples{ { {28, 25}, {48, 75}, {161, 151}, {390, 191}, {615, 371} } };
constexpr size_t PaintIndex = 1;

void Require(bool condition, const char* description) {
	if (!condition) {
		throw std::runtime_error(description);
	}
}

const char* PaletteName(COLORREF color) noexcept {
	switch (color) {
	case PrimaryColor: return "primary";
	case PaintedColor: return "primary-patch";
	case OwnedColor: return "owned-popup";
	case UnownedNormalColor: return "unowned-overlapped";
	case UnownedPopupColor: return "unowned-popup";
	case ExternalPopupColor: return "separate-process-popup";
	default: return "other";
	}
}

void Fill(HDC canvas, const RECT& bounds, COLORREF color) {
	const auto brush = CreateSolidBrush(color);
	FillRect(canvas, &bounds, brush);
	DeleteObject(brush);
}

struct PaintState {
	COLORREF fill;
	std::optional<COLORREF> patch;
};

LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
	if (message == WM_NCCREATE) {
		const auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
	} else if (message == WM_PAINT) {
		const auto* colors = reinterpret_cast<PaintState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
		PAINTSTRUCT paint{};
		const HDC canvas = BeginPaint(hwnd, &paint);
		if (canvas && colors) {
			Fill(canvas, paint.rcPaint, colors->fill);
			RECT patch{};
			if (colors->patch && IntersectRect(&patch, &paint.rcPaint, &PaintPatch)) {
				Fill(canvas, patch, *colors->patch);
			}
		}
		EndPaint(hwnd, &paint);
		return 0;
	}
	return DefWindowProcW(hwnd, message, wParam, lParam);
}

class FixtureWindow {
public:
	FixtureWindow(const wchar_t* title, DWORD style, RECT placement, HWND owner, COLORREF color)
		: _paint{ color, std::nullopt }, _hwnd(CreateWindowExW(WS_EX_NOACTIVATE, FixtureClass,
			title, style, placement.left, placement.top, placement.right - placement.left, placement.bottom - placement.top,
			owner, nullptr, GetModuleHandleW(nullptr), &_paint)) {
		Require(_hwnd != nullptr && GetWindow(_hwnd, GW_OWNER) == owner, "fixture window ownership differs from its design");
	}
	~FixtureWindow() { DestroyWindow(_hwnd); }
	FixtureWindow(const FixtureWindow&) = delete;
	FixtureWindow& operator=(const FixtureWindow&) = delete;

	HWND Handle() const noexcept { return _hwnd; }
	void Show() const {
		Require(SetWindowPos(_hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW) != FALSE,
			"show exact fixture without activation");
		UpdateWindow(_hwnd);
	}
	void Hide() const { ShowWindow(_hwnd, SW_HIDE); }
	void Place(RECT placement) const {
		Require(SetWindowPos(_hwnd, HWND_TOP, placement.left, placement.top,
			placement.right - placement.left, placement.bottom - placement.top, SWP_NOACTIVATE) != FALSE,
			"move exact fixture without activation");
	}
	void SetPatch(std::optional<COLORREF> color) {
		_paint.patch = color;
		InvalidateRect(_hwnd, &PaintPatch, FALSE);
		UpdateWindow(_hwnd);
	}

private:
	PaintState _paint;
	HWND _hwnd;
};

POINT LayoutOrigin() {
	MONITORINFO display{ sizeof(display) };
	Require(GetMonitorInfoW(MonitorFromPoint({}, MONITOR_DEFAULTTOPRIMARY), &display) != FALSE &&
		display.rcWork.right - display.rcWork.left >= 870 && display.rcWork.bottom - display.rcWork.top >= 610,
		"primary work area is too small for the complete fixture layout");
	return { display.rcWork.left + 110, display.rcWork.top + 100 };
}

RECT At(POINT origin, LONG x, LONG y, LONG width, LONG height) {
	return { origin.x + x, origin.y + y, origin.x + x + width, origin.y + y + height };
}

void RegisterFixtureClass() {
	WNDCLASSW registered{};
	registered.lpfnWndProc = WindowProc;
	registered.hInstance = GetModuleHandleW(nullptr);
	registered.lpszClassName = FixtureClass;
	Require(RegisterClassW(&registered) != 0, "register original fixture windows");
}

std::wstring PopupSignal(DWORD parentPid, ULONGLONG token) {
	return L"Local\\VNWgcSecondaryOriginal-" + std::to_wstring(parentPid) + L"-" + std::to_wstring(token);
}

void RunExternalPopup(DWORD parentPid, ULONGLONG token) {
	const std::wstring signal = PopupSignal(parentPid, token);
	const winrt::handle ready(OpenEventW(EVENT_MODIFY_STATE, FALSE, (signal + L"-ready").c_str()));
	const winrt::handle done(OpenEventW(SYNCHRONIZE, FALSE, (signal + L"-stop").c_str()));
	const winrt::handle parent(OpenProcess(SYNCHRONIZE, FALSE, parentPid));
	Require(ready && done && parent, "open the original popup fixture's launch handles");
	RegisterFixtureClass();
	FixtureWindow popup(ExternalPopupTitle, WS_POPUP, At(LayoutOrigin(), 322, 91, 152, 145), nullptr, ExternalPopupColor);
	popup.Show();
	Require(SetEvent(ready.get()) != FALSE, "notify the scoped parent of its original popup");
	const std::array handles{ done.get(), parent.get() };
	constexpr DWORD count = DWORD(handles.size());
	while (MsgWaitForMultipleObjects(count, handles.data(), FALSE, INFINITE, QS_ALLINPUT) == WAIT_OBJECT_0 + count) {
		MSG message{};
		while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
			DispatchMessageW(&message);
		}
	}
}

class ExternalPopup {
public:
	ExternalPopup() {
		const DWORD parent = GetCurrentProcessId();
		const ULONGLONG token = GetTickCount64();
		const std::wstring signal = PopupSignal(parent, token);
		const winrt::handle ready(CreateEventW(nullptr, TRUE, FALSE, (signal + L"-ready").c_str()));
		_stop.attach(CreateEventW(nullptr, TRUE, FALSE, (signal + L"-stop").c_str()));
		Require(ready && _stop, "create private process-lifetime events for the original popup");
		wchar_t executable[32768]{};
		const DWORD pathLength = GetModuleFileNameW(nullptr, executable, DWORD(std::size(executable)));
		Require(pathLength && pathLength < std::size(executable), "resolve the exact fixture executable");
		std::wstring command = L"\"" + std::wstring(executable) + L"\" --original-popup " + std::to_wstring(parent) + L" " +
			std::to_wstring(token);
		STARTUPINFOW startup{ sizeof(startup) };
		PROCESS_INFORMATION info{};
		Require(CreateProcessW(executable, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
			&startup, &info) != FALSE, "create the separate-process original popup");
		CloseHandle(info.hThread);
		_process.attach(info.hProcess);
		const std::array handles{ ready.get(), _process.get() };
		const bool prepared = WaitForMultipleObjects(DWORD(handles.size()), handles.data(), FALSE, 4000) == WAIT_OBJECT_0;
		const HWND window = prepared ? FindWindowW(FixtureClass, ExternalPopupTitle) : nullptr;
		DWORD pid = 0;
		if (!window || GetWindowThreadProcessId(window, &pid) == 0 || pid != info.dwProcessId || GetWindow(window, GW_OWNER)) {
			Finish();
			throw std::runtime_error("separate-process popup identity did not match the program we started");
		}
	}
	~ExternalPopup() { Finish(); }
	ExternalPopup(const ExternalPopup&) = delete;
	ExternalPopup& operator=(const ExternalPopup&) = delete;

private:
	void Finish() noexcept {
		if (_process) {
			SetEvent(_stop.get());
			if (WaitForSingleObject(_process.get(), 2000) == WAIT_TIMEOUT) {
				TerminateProcess(_process.get(), 1);
				WaitForSingleObject(_process.get(), 2000);
			}
		}
	}

	winrt::handle _process;
	winrt::handle _stop;
};

struct Observation {
	SizeInt32 content{};
	UINT textureWidth = 0;
	UINT textureHeight = 0;
	std::array<COLORREF, Samples.size()> colors{};
	std::vector<RectInt32> dirty;
	bool full = false;
};

bool CoversContent(const Observation& frame) {
	const HRGN dirty = CreateRectRgn(0, 0, 0, 0);
	const HRGN content = CreateRectRgn(0, 0, frame.content.Width, frame.content.Height);
	for (const auto& rect : frame.dirty) {
		const HRGN region = CreateRectRgn(rect.X, rect.Y, rect.X + rect.Width, rect.Y + rect.Height);
		CombineRgn(dirty, dirty, region, RGN_OR);
		DeleteObject(region);
	}
	CombineRgn(dirty, dirty, content, RGN_AND);
	const bool full = EqualRgn(dirty, content) != FALSE;
	DeleteObject(content);
	DeleteObject(dirty);
	return full;
}

class CaptureDevice {
public:
	CaptureDevice() {
		winrt::check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
			D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, _device.put(), nullptr, _context.put()));
		winrt::com_ptr<::IInspectable> inspectable;
		winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(_device.as<IDXGIDevice>().get(), inspectable.put()));
		_runtimeDevice = inspectable.as<IDirect3DDevice>();
		const D3D11_TEXTURE2D_DESC readback{
			UINT(Samples.size()), 1, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 }, D3D11_USAGE_STAGING, 0,
			D3D11_CPU_ACCESS_READ, 0
		};
		winrt::check_hresult(_device->CreateTexture2D(&readback, nullptr, _readback.put()));
	}

	const IDirect3DDevice& RuntimeDevice() const noexcept { return _runtimeDevice; }
	Observation Observe(const Direct3D11CaptureFrame& frame) {
		Observation result;
		result.content = frame.ContentSize();
		for (const auto& rect : frame.DirtyRegions()) {
			result.dirty.push_back(rect);
		}
		result.full = CoversContent(result);

		winrt::com_ptr<ID3D11Texture2D> texture;
		const auto interop = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
		winrt::check_hresult(interop->GetInterface(IID_PPV_ARGS(texture.put())));
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		result.textureWidth = desc.Width;
		result.textureHeight = desc.Height;
		Require(result.content.Width > Samples.back().x && result.content.Height > Samples.back().y &&
			desc.Width > UINT(Samples.back().x) && desc.Height > UINT(Samples.back().y) &&
			desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM, "fixture sample markers are outside the capture surface");

		// Read back only the five original fixture color markers.
		for (UINT i = 0; i < result.colors.size(); ++i) {
			const UINT x = UINT(Samples[i].x);
			const UINT y = UINT(Samples[i].y);
			const D3D11_BOX box{ x, y, 0, x + 1, y + 1, 1 };
			_context->CopySubresourceRegion(_readback.get(), 0, i, 0, 0, texture.get(), 0, &box);
		}
		D3D11_MAPPED_SUBRESOURCE mapped{};
		winrt::check_hresult(_context->Map(_readback.get(), 0, D3D11_MAP_READ, 0, &mapped));
		const auto* bytes = static_cast<const BYTE*>(mapped.pData);
		for (size_t i = 0; i < result.colors.size(); ++i) {
			result.colors[i] = RGB(bytes[4 * i + 2], bytes[4 * i + 1], bytes[4 * i]);
		}
		_context->Unmap(_readback.get(), 0);
		return result;
	}

private:
	winrt::com_ptr<ID3D11Device> _device;
	winrt::com_ptr<ID3D11DeviceContext> _context;
	winrt::com_ptr<ID3D11Texture2D> _readback;
	IDirect3DDevice _runtimeDevice{ nullptr };
};

Observation WaitForMarker(CaptureDevice& device, const Direct3D11CaptureFramePool& pool, COLORREF marker) {
	const auto deadline = std::chrono::steady_clock::now() + 3s;
	while (std::chrono::steady_clock::now() < deadline) {
		MSG message{};
		while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
			DispatchMessageW(&message);
		}
		if (auto frame = pool.TryGetNextFrame()) {
			const auto data = device.Observe(frame);
			frame.Close();
			if (data.colors[0] == PrimaryColor && data.colors[PaintIndex] == marker) {
				return data;
			}
		}
		std::this_thread::sleep_for(12ms);
	}
	throw std::runtime_error("no WGC frame matched the original fixture's paint marker");
}

void Emit(const char* scene, bool include, const char* update, const Observation& result) {
	std::printf("{\"scene\":\"%s\",\"include_secondary\":%s,\"stage\":\"%s\",\"content\":[%d,%d],"
		"\"texture\":[%u,%u],\"samples\":{\"anchor\":\"%s\",\"patch\":\"%s\",\"inside\":\"%s\","
		"\"unowned\":\"%s\",\"edge\":\"%s\"},\"dirty_full\":%s,\"dirty\":[",
		scene, include ? "true" : "false", update, result.content.Width, result.content.Height,
		result.textureWidth, result.textureHeight, PaletteName(result.colors[0]), PaletteName(result.colors[1]),
		PaletteName(result.colors[2]), PaletteName(result.colors[3]), PaletteName(result.colors[4]), result.full ? "true" : "false");
	for (size_t i = 0; i < result.dirty.size(); ++i) {
		const auto& rect = result.dirty[i];
		std::printf("%s[%d,%d,%d,%d]", i ? "," : "", rect.X, rect.Y, rect.Width, rect.Height);
	}
	std::puts("]}");
	std::fflush(stdout);
}

void RunCapture(CaptureDevice& device, FixtureWindow& primary, const char* scene, bool include) {
	primary.SetPatch(std::nullopt);
	winrt::check_hresult(DwmFlush());
	std::this_thread::sleep_for(60ms);
	GraphicsCaptureItem item{ nullptr };
	auto factory = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
	winrt::check_hresult(factory->CreateForWindow(primary.Handle(), winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item)));
	auto pool = Direct3D11CaptureFramePool::CreateFreeThreaded(device.RuntimeDevice(),
		DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, item.Size());
	auto session = pool.CreateCaptureSession(item);
	session.IsCursorCaptureEnabled(false);
	session.IncludeSecondaryWindows(include);
	session.DirtyRegionMode(GraphicsCaptureDirtyRegionMode::ReportOnly);
	session.StartCapture();
	Emit(scene, include, "initial", WaitForMarker(device, pool, PrimaryColor));
	primary.SetPatch(PaintedColor);
	Emit(scene, include, "primary-small-paint", WaitForMarker(device, pool, PaintedColor));
	session.Close();
	pool.Close();
}

void TestSecondaryWindows() {
	const HWND foreground = GetForegroundWindow();
	POINT cursor{};
	Require(foreground && GetPhysicalCursorPos(&cursor), "observe an existing foreground and system pointer");
	constexpr wchar_t SessionType[] = L"Windows.Graphics.Capture.GraphicsCaptureSession";
	Require(GraphicsCaptureSession::IsSupported() && ApiInformation::IsPropertyPresent(SessionType, L"IncludeSecondaryWindows")
		&& ApiInformation::IsPropertyPresent(SessionType, L"DirtyRegionMode"), "this OS has no WGC secondary-window or dirty-region API");

	RegisterFixtureClass();
	const POINT origin = LayoutOrigin();
	const auto at = [&](LONG x, LONG y, LONG width, LONG height) -> RECT {
		return At(origin, x, y, width, height);
	};
	FixtureWindow primary(L"VN WGC fixture primary", WS_POPUP, at(0, 0, Width, Height), nullptr, PrimaryColor);
	FixtureWindow owned(L"VN WGC fixture owned popup", WS_POPUP, at(110, 110, 132, 110), primary.Handle(), OwnedColor);
	FixtureWindow ordinary(L"VN WGC fixture unowned overlapped", WS_OVERLAPPEDWINDOW, at(322, 91, 152, 145), nullptr,
		UnownedNormalColor);
	FixtureWindow unowned(L"VN WGC fixture unowned popup", WS_POPUP, at(322, 91, 152, 145), nullptr, UnownedPopupColor);
	primary.Show();

	CaptureDevice capture;
	const auto compare = [&](const char* scene) {
		for (const bool include : { false, true }) {
			Require(GetForegroundWindow() == foreground, "test fixture unexpectedly took foreground");
			RunCapture(capture, primary, scene, include);
		}
	};
	compare("primary-only");
	owned.Show();
	compare("owned-contained");
	ordinary.Show();
	compare("owned-with-unowned-overlapped");
	ordinary.Hide();
	unowned.Show();
	compare("owned-with-unowned-popup");
	unowned.Hide();
	{
		const ExternalPopup independent;
		compare("owned-with-separate-process-popup");
	}
	owned.Place(at(590, 340, 122, 112));
	compare("owned-crosses-source-bounds");

	POINT after{};
	Require(GetForegroundWindow() == foreground && GetPhysicalCursorPos(&after) != FALSE && cursor.x == after.x && cursor.y == after.y,
		"foreground or host cursor changed during original window capture");
	std::puts("{\"foreground_preserved\":true,\"cursor_preserved\":true,\"status\":\"pass\"}");
}

void ServeSecondaryWindows(bool sameProcess) {
	RegisterFixtureClass();
	const POINT origin = LayoutOrigin();
	FixtureWindow primary(L"VN WGC fixture primary", WS_POPUP, At(origin, 0, 0, Width, Height), nullptr, PrimaryColor);
	FixtureWindow owned(L"VN WGC fixture owned popup", WS_POPUP, At(origin, 110, 110, 132, 110),
		primary.Handle(), OwnedColor);
	FixtureWindow unowned(L"VN WGC fixture unowned popup", WS_POPUP, At(origin, 322, 91, 152, 145), nullptr,
		UnownedPopupColor);
	std::optional<ExternalPopup> independent;
	primary.Show();
	owned.Show();
	if (sameProcess) {
		unowned.Show();
	} else {
		independent.emplace();
	}
	winrt::check_hresult(DwmFlush());
	std::printf("{\"event\":\"ready\",\"pid\":%lu,\"hwnd\":%llu,\"width\":%d,\"height\":%d}\n",
		GetCurrentProcessId(), static_cast<unsigned long long>(reinterpret_cast<UINT_PTR>(primary.Handle())), Width, Height);
	std::fflush(stdout);
	const auto deadline = std::chrono::steady_clock::now() + 45s;
	while (IsWindow(primary.Handle()) && std::chrono::steady_clock::now() < deadline) {
		MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);
		MSG message{};
		while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
			DispatchMessageW(&message);
		}
	}
}

}

int wmain(int argc, wchar_t** argv) {
	try {
		Require(SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE,
			"set fixture to physical desktop geometry");
		if (argc == 4 && std::wstring_view(argv[1]) == L"--original-popup") {
			RunExternalPopup(std::wcstoul(argv[2], nullptr, 10), std::wcstoull(argv[3], nullptr, 10));
			return 0;
		}
		if (argc == 3 && std::wstring_view(argv[1]) == L"--serve") {
			const std::wstring_view mode = argv[2];
			Require(mode == L"same-process" || mode == L"different-process", "unexpected original popup mode");
			ServeSecondaryWindows(mode == L"same-process");
			return 0;
		}
		Require(argc == 1, "unexpected fixture arguments");
		winrt::init_apartment(winrt::apartment_type::multi_threaded);
		TestSecondaryWindows();
		return 0;
	} catch (const winrt::hresult_error& error) {
		std::fprintf(stderr, "WGC error 0x%08x: %s\n", unsigned(error.code().value), winrt::to_string(error.message()).c_str());
	} catch (const std::exception& error) {
		std::fprintf(stderr, "%s\n", error.what());
	}
	return 1;
}
