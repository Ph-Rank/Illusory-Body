// SPDX-License-Identifier: GPL-3.0-only
//
// Capture only a verified fork window, original fixture, or disposable receiver.
// Export an original fixture frame only when explicitly requested by the test.

#include "WgcSourceColor.h"
#include "WgcPlayerMarkers.h"

#include <Windows.h>
#include <d3d11_4.h>
#include <dwmapi.h>
#include <dxgi1_6.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <appmodel.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <filesystem>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace winrt::Windows::Graphics;
using namespace winrt::Windows::Graphics::Capture;
using namespace winrt::Windows::Graphics::DirectX;
using namespace winrt::Windows::Graphics::DirectX::Direct3D11;
using namespace winrt::Windows::Foundation::Metadata;

void Require(bool condition, const char* message) {
	if (!condition) {
		throw std::runtime_error(message);
	}
}

bool ClassIs(HWND window, std::wstring_view expected) {
	wchar_t actual[128]{};
	const int length = GetClassNameW(window, actual, int(std::size(actual)));
	return length > 0 && expected == std::wstring_view(actual, size_t(length));
}

bool TitleIs(HWND window, std::wstring_view expected) {
	wchar_t actual[128]{};
	const int length = GetWindowTextW(window, actual, int(std::size(actual)));
	return length > 0 && expected == std::wstring_view(actual, size_t(length));
}

void VerifyImage(HWND window, const std::filesystem::path& expected) {
	DWORD pid = 0;
	Require(GetWindowThreadProcessId(window, &pid) != 0 && pid != 0, "window process unavailable");
	winrt::handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
	Require(bool(process), "process image cannot be queried");
	std::wstring path(32768, L'\0');
	DWORD length = DWORD(path.size());
	Require(QueryFullProcessImageNameW(process.get(), 0, path.data(), &length) != FALSE,
		"process image cannot be identified");
	path.resize(length);
	const auto exact = std::filesystem::absolute(expected).lexically_normal();
	wchar_t family[256]{};
	UINT32 familyLength = UINT32(std::size(family));
	const bool installedPlayer = exact.filename() == L"VnUpscaler.exe" &&
		GetPackageFamilyName(process.get(), &familyLength, family) == ERROR_SUCCESS &&
		std::wstring_view(family) == L"VNUpscaler.Player_mr0h90p6xb9sy";
	Require((exact.root_name() == L"E:" || installedPlayer) &&
		CompareStringOrdinal(exact.c_str(), -1, path.c_str(), -1, TRUE) == CSTR_EQUAL,
		"unexpected process image");
}

HWND ParseWindow(const wchar_t* value) {
	wchar_t* end = nullptr;
	errno = 0;
	const auto handle = std::wcstoull(value, &end, 10);
	Require(handle != 0 && UINT_PTR(handle) == handle && value[0] != L'-' && *end == L'\0' && errno != ERANGE,
		"invalid window handle");
	return reinterpret_cast<HWND>(UINT_PTR(handle));
}

DWORD ParseFixturePid(const wchar_t* value) {
	wchar_t* end = nullptr;
	errno = 0;
	const DWORD pid = std::wcstoul(value, &end, 10);
	Require(pid != 0 && value[0] != L'-' && *end == L'\0' && errno != ERANGE, "invalid engine fixture PID");
	return pid;
}

RECT ScreenClient(HWND window) {
	RECT client{};
	Require(GetClientRect(window, &client) != FALSE, "cannot query fixture client bounds");
	POINT begin{client.left, client.top};
	POINT end{client.right, client.bottom};
	Require(ClientToScreen(window, &begin) && ClientToScreen(window, &end), "cannot map fixture screen bounds");
	return {begin.x, begin.y, end.x, end.y};
}

struct DesktopFrames {
	winrt::com_ptr<ID3D11Device> device;
	winrt::com_ptr<ID3D11DeviceContext> context;
	winrt::com_ptr<IDXGIOutputDuplication> frames;
	DXGI_OUTPUT_DESC bounds{};
};

DesktopFrames OpenDesktopFrames(HWND window) {
	const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONULL);
	Require(monitor != nullptr, "desktop fixture is outside the attached display");
	winrt::com_ptr<IDXGIFactory1> factory;
	winrt::check_hresult(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())));
	winrt::com_ptr<IDXGIAdapter1> adapter;
	winrt::com_ptr<IDXGIOutput> output;
	DXGI_OUTPUT_DESC bounds{};
	for (UINT i = 0; factory->EnumAdapters1(i, adapter.put()) == S_OK; ++i, adapter = nullptr) {
		for (UINT j = 0; adapter->EnumOutputs(j, output.put()) == S_OK; ++j, output = nullptr) {
			winrt::check_hresult(output->GetDesc(&bounds));
			if (bounds.Monitor == monitor && bounds.AttachedToDesktop) {
				break;
			}
		}
		if (output) {
			break;
		}
	}
	Require(output && bounds.Rotation == DXGI_MODE_ROTATION_IDENTITY, "desktop marker needs an attached, unrotated display");
	winrt::com_ptr<ID3D11Device> device;
	winrt::com_ptr<ID3D11DeviceContext> context;
	winrt::check_hresult(D3D11CreateDevice(adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
		nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, context.put()));
	winrt::com_ptr<IDXGIOutputDuplication> frames;
	winrt::check_hresult(output.as<IDXGIOutput1>()->DuplicateOutput(device.get(), frames.put()));
	return {std::move(device), std::move(context), std::move(frames), bounds};
}

struct ReleaseDesktopFrame {
	IDXGIOutputDuplication& frames;
	~ReleaseDesktopFrame() { frames.ReleaseFrame(); }
};

void SampleDesktopLabMarker(HWND source, wchar_t marker) {
	using namespace std::chrono_literals;
	Require(marker == L'R' || marker == L'G' || marker == L'B', "invalid lab color marker");
	const RECT client = ScreenClient(source);
	const LONG width = client.right - client.left;
	const LONG height = client.bottom - client.top;
	Require(width == 320 && height == 240, "desktop capture is restricted to the original half-size fixture");
	const std::array points{ POINT{client.left + 80, client.top + 120}, POINT{client.left + 160, client.top + 120},
		POINT{client.left + 240, client.top + 120} };
	const auto verifyUnoccluded = [&] {
		return std::all_of(points.begin(), points.end(), [&](POINT point) { return WindowFromPoint(point) == source; });
	};
	Require(verifyUnoccluded(), "desktop sample points are not over the exact disposable source");
	const auto [device, context, frames, bounds] = OpenDesktopFrames(source);
	for (POINT point : points) {
		Require(PtInRect(&bounds.DesktopCoordinates, point) != FALSE, "lab points cross a physical monitor boundary");
	}
	const D3D11_TEXTURE2D_DESC sampleDesc{
		.Width = UINT(points.size()), .Height = 1, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_B8G8R8A8_UNORM,
		.SampleDesc = {.Count = 1}, .Usage = D3D11_USAGE_STAGING, .CPUAccessFlags = D3D11_CPU_ACCESS_READ,
	};
	winrt::com_ptr<ID3D11Texture2D> readback;
	winrt::check_hresult(device->CreateTexture2D(&sampleDesc, nullptr, readback.put()));
	const auto deadline = std::chrono::steady_clock::now() + 4s;
	const unsigned channel = marker == L'R' ? 2u : marker == L'G' ? 1u : 0u;
	unsigned matched = 0;
	unsigned sampled = 0;
	while (std::chrono::steady_clock::now() < deadline) {
		Require(verifyUnoccluded(), "an unrelated window covered the desktop sample points");
		DXGI_OUTDUPL_FRAME_INFO frameInfo{};
		winrt::com_ptr<IDXGIResource> resource;
		const HRESULT result = frames->AcquireNextFrame(160, &frameInfo, resource.put());
		if (result == DXGI_ERROR_WAIT_TIMEOUT) {
			continue;
		}
		winrt::check_hresult(result);
		const ReleaseDesktopFrame release{*frames};
		const auto texture = resource.as<ID3D11Texture2D>();
		Require(verifyUnoccluded(), "desktop sample lost its original click-through destination");
		for (UINT i = 0; i < points.size(); ++i) {
			const UINT x = UINT(points[i].x - bounds.DesktopCoordinates.left);
			const UINT y = UINT(points[i].y - bounds.DesktopCoordinates.top);
			const D3D11_BOX pixel{x, y, 0, x + 1, y + 1, 1};
			context->CopySubresourceRegion(readback.get(), 0, i, 0, 0, texture.get(), 0, &pixel);
		}
		D3D11_MAPPED_SUBRESOURCE mapped{};
		winrt::check_hresult(context->Map(readback.get(), 0, D3D11_MAP_READ, 0, &mapped));
		const auto* bgra = static_cast<const uint8_t*>(mapped.pData);
		matched = 0;
		for (size_t i = 0; i < points.size(); ++i) {
			const auto* pixel = bgra + i * 4;
			matched += std::abs(int(pixel[channel]) - 219) <= 30 &&
				std::abs(int(pixel[(channel + 1) % 3]) - 47) <= 25 && std::abs(int(pixel[(channel + 2) % 3]) - 47) <= 25;
		}
		context->Unmap(readback.get(), 0);
		++sampled;
		if (matched == points.size()) {
			std::printf("{\"marker\":\"%c\",\"matched_points\":%u,\"frames_checked\":%u}\n", char(marker), matched, sampled);
			return;
		}
	}
	std::fprintf(stderr, "Desktop marker did not resolve (matched points: %u, frames checked: %u)\n", matched, sampled);
	throw std::runtime_error("desktop duplication missed the expected scoped marker");
}

constexpr LONG CursorSampleSide = 96;

RECT CursorSampleArea(LONG x, LONG y) {
	constexpr LONG radius = CursorSampleSide / 2;
	return {x - radius, y - radius, x + radius, y + radius};
}

unsigned CursorInk(const D3D11_MAPPED_SUBRESOURCE& mapped, size_t tile, const std::array<int, 3>& background) {
	unsigned ink = 0;
	for (LONG y = 0; y < CursorSampleSide; ++y) {
		const auto* pixel = static_cast<const BYTE*>(mapped.pData) + (tile * CursorSampleSide + y) * mapped.RowPitch;
		for (LONG x = 0; x < CursorSampleSide; ++x, pixel += 4) {
			ink += std::max({std::abs(int(pixel[0]) - background[0]), std::abs(int(pixel[1]) - background[1]),
				std::abs(int(pixel[2]) - background[2])}) > 35;
		}
	}
	return ink;
}

bool IsFixturePromotionGuard(HWND source, HWND candidate, DWORD pid, const RECT& rect) {
	if (rect.right - rect.left != 3 || rect.bottom - rect.top != 3 ||
		GetPropW(candidate, L"VN.PromotionFixtureOwner") != source ||
		!ClassIs(candidate, L"VNCursorLab.OwnedPromotionFixture")) return false;
	const winrt::handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
	wchar_t family[PACKAGE_FAMILY_NAME_MAX_LENGTH + 1]{};
	UINT32 length = ARRAYSIZE(family);
	return process && GetPackageFamilyName(process.get(), &length, family) == ERROR_SUCCESS &&
		std::wstring_view(family) == L"VN.PlaybackFileAuthorityFixture_mr0h90p6xb9sy";
}

bool CursorAreasAreClear(HWND window, std::span<const RECT> areas, DWORD gamePid, DWORD playerPid, bool fixtureGuard = false) {
	for (HWND other = GetWindow(window, GW_HWNDPREV); other; other = GetWindow(other, GW_HWNDPREV)) {
		DWORD pid{}, cloaked{};
		RECT frame{};
		if (!IsWindowVisible(other) || !GetWindowThreadProcessId(other, &pid) || pid == gamePid || pid == playerPid) continue;
		if (SUCCEEDED(DwmGetWindowAttribute(other, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) continue;
		if (!GetWindowRect(other, &frame)) return false;
		if (fixtureGuard && IsFixturePromotionGuard(window, other, pid, frame)) continue;
		for (const RECT& area : areas) {
			RECT hit{};
			if (IntersectRect(&hit, &area, &frame)) return false;
		}
	}
	return true;
}

std::optional<bool> HardwareShapeHasInk(std::span<const BYTE> bitmap, const DXGI_OUTDUPL_POINTER_SHAPE_INFO& shape) {
	if (!shape.Width || !shape.Height || !shape.Pitch || uint64_t(shape.Height) * shape.Pitch > bitmap.size()) return {};
	if (shape.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
		if (shape.Height % 2 || (uint64_t(shape.Width) + 7) / 8 > shape.Pitch) return {};
		const UINT height = shape.Height / 2;
		for (UINT y = 0; y < height; ++y) {
			const BYTE* andMask = bitmap.data() + size_t(y) * shape.Pitch;
			const BYTE* xorMask = andMask + size_t(height) * shape.Pitch;
			for (UINT x = 0; x < shape.Width; ++x) {
				const BYTE bit = BYTE(0x80 >> (x % 8));
				if (!(andMask[x / 8] & bit) || (xorMask[x / 8] & bit)) return true;
			}
		}
		return false;
	}
	const bool masked = shape.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR;
	if ((!masked && shape.Type != DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) || uint64_t(shape.Width) * 4 > shape.Pitch) return {};
	for (UINT y = 0; y < shape.Height; ++y) {
		const BYTE* pixel = bitmap.data() + size_t(y) * shape.Pitch;
		for (UINT x = 0; x < shape.Width; ++x, pixel += 4) {
			// Alpha zero is opaque in the masked form. An all-zero XOR is the
			// only masked pixel that always leaves the background untouched.
			const bool draws = masked ? pixel[3] == 0 || pixel[0] || pixel[1] || pixel[2] : pixel[3] != 0;
			if (draws) return true;
		}
	}
	return false;
}

template <typename StillVisible>
void WatchCursorAreas(HWND window, RECT picture, std::span<const RECT> areas, StillVisible stillVisible,
	bool measureFixtureBackground = false) {
	using namespace std::chrono_literals;
	const auto [device, context, frames, bounds] = OpenDesktopFrames(window);
	constexpr LONG side = CursorSampleSide;
	Require(!areas.empty(), "no requested cursor samples");
	for (size_t i = 0; i < areas.size(); ++i) {
		RECT clip{};
		Require(IntersectRect(&clip, &areas[i], &picture) && EqualRect(&areas[i], &clip) &&
			IntersectRect(&clip, &areas[i], &bounds.DesktopCoordinates) && EqualRect(&areas[i], &clip),
			"cursor sample is outside the test picture");
		for (size_t j = 0; j < i; ++j) Require(!IntersectRect(&clip, &areas[i], &areas[j]), "cursor sample regions overlap");
	}
	Require(stillVisible(), "cursor sample is occluded");
	const D3D11_TEXTURE2D_DESC desc{
		.Width = side, .Height = UINT(side * areas.size()), .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_B8G8R8A8_UNORM,
		.SampleDesc = {.Count = 1}, .Usage = D3D11_USAGE_STAGING, .CPUAccessFlags = D3D11_CPU_ACCESS_READ,
	};
	winrt::com_ptr<ID3D11Texture2D> readback;
	winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, readback.put()));
	std::vector<unsigned> ink(areas.size());
	std::array<int, 3> background{114, 87, 54};
	std::vector<BYTE> shapePixels;
	std::optional<bool> hardwareInk;
	POINT hotspot{};
	DXGI_OUTDUPL_POINTER_POSITION pointer{};
	const auto emitFrame = [&](const DXGI_OUTDUPL_FRAME_INFO& info, bool sampledPixels) {
		LARGE_INTEGER acquired{};
		QueryPerformanceCounter(&acquired);
		std::printf("{\"acquired\":%lld,\"presented\":%lld,\"accumulated\":%u,\"mouse_updated\":%lld,\"pointer_changed\":%s,"
			"\"hardware_visible\":%s,\"hardware_has_ink\":%s,\"hardware_xy\":[%ld,%ld],\"hardware_hotspot\":[%ld,%ld],\"ink\":[",
			acquired.QuadPart, info.LastPresentTime.QuadPart, info.AccumulatedFrames, info.LastMouseUpdateTime.QuadPart,
			info.LastMouseUpdateTime.QuadPart ? "true" : "false", pointer.Visible ? "true" : "false",
			hardwareInk ? (*hardwareInk ? "true" : "false") : "null",
			bounds.DesktopCoordinates.left + pointer.Position.x, bounds.DesktopCoordinates.top + pointer.Position.y, hotspot.x, hotspot.y);
		if (sampledPixels) {
			for (size_t i = 0; i < ink.size(); ++i) std::printf("%s%u", i ? "," : "", ink[i]);
		}
		std::puts("]}");
		std::fflush(stdout);
	};
	bool ready = false;
	const auto deadline = std::chrono::steady_clock::now() + 16s;
	while (stillVisible() && std::chrono::steady_clock::now() < deadline) {
		DXGI_OUTDUPL_FRAME_INFO info{};
		winrt::com_ptr<IDXGIResource> resource;
		const HRESULT hr = frames->AcquireNextFrame(40, &info, resource.put());
		if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
		winrt::check_hresult(hr);
		const ReleaseDesktopFrame release{*frames};
		if (!stillVisible()) break;
		if (info.LastMouseUpdateTime.QuadPart) pointer = info.PointerPosition;
		if (info.PointerShapeBufferSize) {
			hardwareInk.reset();
			hotspot = {};
			if (info.PointerShapeBufferSize <= 4 * 1024 * 1024) {
				shapePixels.resize(info.PointerShapeBufferSize);
				UINT bytes{};
				DXGI_OUTDUPL_POINTER_SHAPE_INFO shape{};
				if (SUCCEEDED(frames->GetFramePointerShape(UINT(shapePixels.size()), shapePixels.data(), &bytes, &shape)) &&
					bytes <= shapePixels.size()) {
					hardwareInk = HardwareShapeHasInk({shapePixels.data(), bytes}, shape);
					hotspot = shape.HotSpot;
				}
			}
		}
		if (!info.LastPresentTime.QuadPart) {
			// A pointer-only acquisition can precede the first valid desktop texture.
			// Keep its cursor metadata without turning it into a pixel measurement.
			if (ready) emitFrame(info, false);
			continue;
		}
		const auto image = resource.as<ID3D11Texture2D>();
		for (UINT i = 0; i < areas.size(); ++i) {
			const UINT x = UINT(areas[i].left - bounds.DesktopCoordinates.left);
			const UINT y = UINT(areas[i].top - bounds.DesktopCoordinates.top);
			const D3D11_BOX box{x,y,0,x+side,y+side,1};
			context->CopySubresourceRegion(readback.get(), 0, 0, i*side, 0, image.get(), 0, &box);
		}
		D3D11_MAPPED_SUBRESOURCE mapped{};
		winrt::check_hresult(context->Map(readback.get(), 0, D3D11_MAP_READ, 0, &mapped));
		if (!ready && measureFixtureBackground) {
			const auto* farCorner = static_cast<const BYTE*>(mapped.pData);
			background = {farCorner[0], farCorner[1], farCorner[2]};
		}
		for (size_t i = 0; i < areas.size(); ++i) {
			ink[i] = CursorInk(mapped, i, background);
		}
		context->Unmap(readback.get(), 0);
		if (!stillVisible()) break;
		if (!ready && measureFixtureBackground && *std::max_element(ink.begin(), ink.end()) >= side*side/2) continue;
		Require(*std::max_element(ink.begin(), ink.end()) < side*side/2, "desktop pixels differ from the solid test background");
		if (!ready) {
			std::printf("{\"ready\":true,\"background_bgr\":[%d,%d,%d]}\n", background[0], background[1], background[2]);
			ready = true;
		}
		emitFrame(info, true);
	}
	Require(ready, "no composed cursor fixture frame was observed");
}

void WatchCursorPixels(HWND source, RECT client, HWND output, RECT picture) {
	Require(GetPropW(source, L"VN.SolidCursorFixture") != nullptr, "cursor sampling requires the solid test scene");
	const LONG width = client.right - client.left, height = client.bottom - client.top;
	Require(width > 1 && height > 1, "empty game client");
	std::array<RECT, 6> areas{};
	auto project = [](LONG pos, LONG span, LONG start, LONG end) {
		return start + std::lround(double(pos) * (end-start-1) / (span-1));
	};
	constexpr std::array numerators{1, 2, 4};
	for (size_t i = 0; i < numerators.size(); ++i) {
		const LONG x = width * numerators[i] / 5, y = height / 5;
		areas[2*i] = CursorSampleArea(client.left + x, client.top + y);
		areas[2*i+1] = CursorSampleArea(project(x, width, picture.left, picture.right), project(y, height, picture.top, picture.bottom));
	}
	DWORD gamePid{}, playerPid{};
	GetWindowThreadProcessId(source, &gamePid);
	GetWindowThreadProcessId(output, &playerPid);
	auto unoccluded = [&] {
		if (GetForegroundWindow()!=source || !IsWindowVisible(output) ||
			GetPropW(output,L"VN.PresentationReady")!=source || !GetPropW(source,L"VN.SolidCursorFixture")) return false;
		const RECT live = ScreenClient(source);
		if (!EqualRect(&live, &client)) return false;
		const auto edge = [&](const wchar_t* name) { return LONG(LONG_PTR(GetPropW(output, name))); };
		const RECT dest{edge(L"Magpie.DestLeft"), edge(L"Magpie.DestTop"), edge(L"Magpie.DestRight"), edge(L"Magpie.DestBottom")};
		return EqualRect(&dest, &picture) && CursorAreasAreClear(output, areas, gamePid, playerPid);
	};
	WatchCursorAreas(output, picture, areas, unoccluded);
}

void WatchFixtureCursor(HWND source, DWORD pid) {
	Require(GetPropW(source, L"VN.SolidCursorFixture") != nullptr, "cursor sampling requires the solid test scene");
	const RECT client = ScreenClient(source);
	const LONG width = client.right - client.left, height = client.bottom - client.top;
	const std::array areas{CursorSampleArea(client.left + width / 5, client.top + 4 * height / 5),
		CursorSampleArea(client.left + 4 * width / 5, client.top + height / 5)};
	WatchCursorAreas(source, client, areas, [&] {
		DWORD livePid{};
		if (GetForegroundWindow() != source || !GetPropW(source, L"VN.SolidCursorFixture") ||
			!GetWindowThreadProcessId(source, &livePid) || livePid != pid) return false;
		const RECT live = ScreenClient(source);
		return EqualRect(&live, &client) && CursorAreasAreClear(source, areas, pid, 0, true);
	}, true);
}

void WatchWindowCursor(HWND source, RECT client, HWND output, RECT picture, bool osCursor) {
	Require(GetPropW(source, L"VN.SolidCursorFixture") != nullptr, "cursor sampling requires the solid test scene");
	Require(GraphicsCaptureSession::IsSupported(), "Windows Graphics Capture unavailable");
	auto factory = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
	GraphicsCaptureItem item{nullptr};
	winrt::check_hresult(factory->CreateForWindow(output, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item)));
	const auto size = item.Size();
	RECT frame{};
	const auto matches = [&](const RECT& r) { return size.Width == r.right-r.left && size.Height == r.bottom-r.top; };
	if (FAILED(DwmGetWindowAttribute(output, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame))) || !matches(frame))
		Require(GetWindowRect(output, &frame) && matches(frame), "window capture has unexpected bounds");
	const LONG width = client.right-client.left, height = client.bottom-client.top;
	Require(width > 1 && height > 1, "empty game client");
	constexpr std::array numerators{1, 2, 4};
	std::array<RECT, 2*numerators.size()> samples{};
	const auto sampleInside = [&](RECT sample) {
		RECT clip{};
		Require(IntersectRect(&clip, &sample, &picture) && EqualRect(&clip, &sample) &&
			IntersectRect(&clip, &sample, &frame) && EqualRect(&clip, &sample), "window sample is outside the fixture picture");
		OffsetRect(&sample, -frame.left, -frame.top);
		return sample;
	};
	for (size_t i = 0; i < numerators.size(); ++i) {
		const LONG x = width * numerators[i] / 5, y = height / 5;
		const LONG displayX = picture.left + std::lround(double(x) * (picture.right-picture.left-1) / (width-1));
		const LONG displayY = picture.top + std::lround(double(y) * (picture.bottom-picture.top-1) / (height-1));
		samples[i] = sampleInside(CursorSampleArea(displayX,displayY));
		samples[i+numerators.size()] = sampleInside(CursorSampleArea(client.left+x,client.top+y));
	}

	winrt::com_ptr<ID3D11Device> device;
	winrt::com_ptr<ID3D11DeviceContext> context;
	winrt::check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
		D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, context.put()));
	winrt::com_ptr<::IInspectable> interop;
	winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(device.as<IDXGIDevice>().get(), interop.put()));
	auto pool = Direct3D11CaptureFramePool::CreateFreeThreaded(interop.as<IDirect3DDevice>(),
		DirectXPixelFormat::B8G8R8A8UIntNormalized, 3, size);
	auto session = pool.CreateCaptureSession(item);
	session.IsCursorCaptureEnabled(osCursor);
	if (ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IncludeSecondaryWindows"))
		session.IncludeSecondaryWindows(false);
	const D3D11_TEXTURE2D_DESC desc{
		.Width=CursorSampleSide, .Height=UINT(CursorSampleSide * samples.size()), .MipLevels=1, .ArraySize=1,
		.Format=DXGI_FORMAT_B8G8R8A8_UNORM, .SampleDesc={1,0}, .Usage=D3D11_USAGE_STAGING,
		.CPUAccessFlags=D3D11_CPU_ACCESS_READ,
	};
	winrt::com_ptr<ID3D11Texture2D> readback;
	winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, readback.put()));
	const auto active = [&] {
		if (GetForegroundWindow()!=source || GetPropW(output,L"VN.PresentationReady")!=source || !IsWindowVisible(output))
			return false;
		const auto edge = [&](const wchar_t* name) { return LONG(LONG_PTR(GetPropW(output,name))); };
		const RECT now{edge(L"Magpie.DestLeft"),edge(L"Magpie.DestTop"),edge(L"Magpie.DestRight"),edge(L"Magpie.DestBottom")};
		return EqualRect(&now,&picture) != FALSE;
	};
	const auto end = std::chrono::steady_clock::now()+std::chrono::seconds(16);
	bool ready = false;
	session.StartCapture();
	while (std::chrono::steady_clock::now()<end && active()) {
		auto captured = pool.TryGetNextFrame();
		if (!captured) { std::this_thread::sleep_for(std::chrono::milliseconds(3)); continue; }
		const auto liveSize = captured.ContentSize();
		if (liveSize.Width!=size.Width || liveSize.Height!=size.Height || !active()) break;
		auto access = captured.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
		winrt::com_ptr<ID3D11Texture2D> image;
		winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(image.put())));
		for (UINT i = 0; i < samples.size(); ++i) {
			const auto& sample = samples[i];
			const D3D11_BOX box{UINT(sample.left),UINT(sample.top),0,UINT(sample.right),UINT(sample.bottom),1};
			context->CopySubresourceRegion(readback.get(),0,0,i * CursorSampleSide,0,image.get(),0,&box);
		}
		D3D11_MAPPED_SUBRESOURCE mapped{};
		winrt::check_hresult(context->Map(readback.get(),0,D3D11_MAP_READ,0,&mapped));
		std::array<unsigned,2*numerators.size()> ink{};
		for (size_t i = 0; i < ink.size(); ++i) ink[i] = CursorInk(mapped,i,{114,87,54});
		context->Unmap(readback.get(),0);
		if (!active()) break;
		Require(*std::max_element(ink.begin(),ink.end()) < CursorSampleSide*CursorSampleSide/2, "window capture missed the solid scene");
		if (!ready) {
			std::printf("{\"ready\":true,\"capture\":\"window\",\"os_cursor\":%s,\"secondary_windows\":false}\n",
				osCursor ? "true" : "false");
			ready = true;
		}
		std::printf("{\"presented_100ns\":%lld,\"ink\":[%u,%u,%u],\"original_ink\":[%u,%u,%u]}\n",
			captured.SystemRelativeTime().count(),ink[0],ink[1],ink[2],ink[3],ink[4],ink[5]);
		std::fflush(stdout);
	}
	Require(ready, "no scoped window frame was observed");
}

void PrintRect(const char* label, const RECT& rect) {
	std::printf("\"%s\":[%ld,%ld,%ld,%ld]", label, rect.left, rect.top, rect.right, rect.bottom);
}

void PrintItem(const char* label, HWND window, IGraphicsCaptureItemInterop& factory) {
	GraphicsCaptureItem item{nullptr};
	const auto result = factory.CreateForWindow(window, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item));
	const auto size = SUCCEEDED(result) ? item.Size() : SizeInt32{};
	std::printf("\"%s\":{\"hresult\":\"0x%08lx\",\"width\":%d,\"height\":%d}",
		label, static_cast<unsigned long>(result), size.Width, size.Height);
}

void InspectChild(HWND root, HWND child, const wchar_t* expectedImage) {
	Require(IsWindowVisible(root) && ClassIs(root, L"VNUpscalerOriginalFixture"),
		"target is not the visible original fixture");
	Require(IsWindowVisible(child) && ClassIs(child, L"VNUpscalerOriginalFixtureCanvas") &&
		TitleIs(child, L"VN Engine Fixture Canvas") && GetParent(child) == root,
		"target is not the original fixture's child");
	VerifyImage(root, expectedImage);
	VerifyImage(child, expectedImage);
	const RECT source = ScreenClient(root);
	const RECT canvas = ScreenClient(child);
	RECT frame{};
	winrt::check_hresult(DwmGetWindowAttribute(root, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame)));
	Require(source.left <= canvas.left && source.top <= canvas.top &&
		source.right >= canvas.right && source.bottom >= canvas.bottom, "fixture canvas lies outside its owner");
	auto factory = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
	std::printf("{");
	PrintRect("root_client", source);
	std::printf(",");
	PrintRect("root_frame", frame);
	std::printf(",");
	PrintRect("child_client", canvas);
	std::printf(",");
	PrintRect("crop_ltrb", RECT{canvas.left - source.left, canvas.top - source.top,
		source.right - canvas.right, source.bottom - canvas.bottom});
	std::printf(",");
	PrintItem("root_wgc", root, *factory);
	std::printf(",");
	PrintItem("child_wgc", child, *factory);
	std::printf("}\n");
}

struct PixelSample {
	int nonBlack = 0;
	int colored = 0;
	uint64_t hash = 14695981039346656037ull;
	uint64_t frameRgbHash = 14695981039346656037ull;
	std::array<int, 3> center{};
	std::array<int, 4> cornerAlpha{};
	std::array<int, 4> cornerRun{};
	std::array<int, 4> edgeAlpha{};
};

PixelSample Sample(ID3D11DeviceContext& context, ID3D11Texture2D& backBuffer, SizeInt32 size) {
	D3D11_MAPPED_SUBRESOURCE pixels{};
	winrt::check_hresult(context.Map(&backBuffer, 0, D3D11_MAP_READ, 0, &pixels));
	PixelSample result;
	const auto* middle = static_cast<const unsigned char*>(pixels.pData) +
		size_t(size.Height / 2) * pixels.RowPitch + 4 * (size.Width / 2);
	result.center = {middle[2], middle[1], middle[0]};
	const auto alpha = [&](int x, int y) {
		const auto* row = static_cast<const BYTE*>(pixels.pData) + size_t(y) * pixels.RowPitch;
		return row[4 * x + 3];
	};
	const int right = size.Width - 1, bottom = size.Height - 1;
	result.edgeAlpha = {alpha(right / 2, 0), alpha(right, bottom / 2), alpha(right / 2, bottom), alpha(0, bottom / 2)};
	// DWM's straight border can itself be translucent. Compare to that same
	// row's midpoint to measure the additional coverage lost at the corner.
	for (size_t i = 0; i < 4; ++i) {
		const bool fromRight = i == 1 || i == 2;
		const int y = i < 2 ? 0 : bottom;
		result.cornerAlpha[i] = alpha(fromRight ? right : 0, y);
		const int threshold = alpha(right / 2, y) * 85 / 100;
		for (int x = 0; x < (std::min)(96, size.Width / 2) && alpha(fromRight ? right - x : x, y) < threshold; ++x) {
			++result.cornerRun[i];
		}
	}
	for (int y = 1; y < 17; ++y) {
		const int row = y * size.Height / 17;
		const auto* rgba = static_cast<const unsigned char*>(pixels.pData) + size_t(row) * pixels.RowPitch;
		for (int x = 1; x < 17; ++x) {
			const auto* bgra = rgba + 4 * (x * size.Width / 17);
			const int largest = (std::max)({ bgra[0], bgra[1], bgra[2] });
			const int smallest = (std::min)({ bgra[0], bgra[1], bgra[2] });
			result.nonBlack += largest > 9;
			result.colored += largest - smallest > 10;
			for (int channel = 0; channel < 3; ++channel) {
				result.hash = (result.hash ^ bgra[channel]) * 1099511628211ull;
			}
		}
	}
	if (result.nonBlack >= 20 && result.colored >= 20) {
		for (int y = 0; y < size.Height; ++y) {
			const auto* row = static_cast<const unsigned char*>(pixels.pData) + size_t(y) * pixels.RowPitch;
			for (int x = 0; x < size.Width; ++x) {
				const auto* pixel = row + 4 * x;
				const uint32_t rgb = uint32_t(pixel[0]) | (uint32_t(pixel[1]) << 8) | (uint32_t(pixel[2]) << 16);
				result.frameRgbHash = (result.frameRgbHash ^ rgb) * 1099511628211ull;
			}
		}
	}
	context.Unmap(&backBuffer, 0);
	return result;
}

RECT ReceiverClientInCapture(HWND window, SizeInt32 size) {
	const RECT client = ScreenClient(window);
	const int width = client.right - client.left, height = client.bottom - client.top;
	Require((width == 1280 && height == 720) || (width == 720 && height == 960),
		"unexpected disposable Moonlight client size");
	RECT frame{};
	winrt::check_hresult(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame)));
	if (frame.right - frame.left != size.Width || frame.bottom - frame.top != size.Height) {
		Require(GetWindowRect(window, &frame) != FALSE, "cannot query Moonlight window bounds");
	}
	if ((frame.right - frame.left != size.Width || frame.bottom - frame.top != size.Height) &&
		size.Width == width && size.Height == height) {
		frame = client;
	}
	Require(size.Width == frame.right - frame.left && size.Height == frame.bottom - frame.top &&
		client.left >= frame.left && client.top >= frame.top && client.right <= frame.right && client.bottom <= frame.bottom,
		"cannot map WGC frame to exact Moonlight client pixels");
	return {client.left - frame.left, client.top - frame.top, client.right - frame.left, client.bottom - frame.top};
}

bool SampleReceiverViewport(
	HWND window, ID3D11DeviceContext& context, ID3D11Texture2D& texture, SizeInt32 size
) {
	const RECT client = ReceiverClientInCapture(window, size);
	Require(client.right - client.left == 1280 && client.bottom - client.top == 720, "expected the initial landscape receiver");

	constexpr std::array xPositions{80, 160, 1119, 1120, 1200};
	std::array<std::array<int, 3>, xPositions.size()> rgb{};
	D3D11_MAPPED_SUBRESOURCE pixels{};
	winrt::check_hresult(context.Map(&texture, 0, D3D11_MAP_READ, 0, &pixels));
	const auto* row = static_cast<const unsigned char*>(pixels.pData) +
		size_t(client.top + 360) * pixels.RowPitch;
	for (size_t index = 0; index < xPositions.size(); ++index) {
		const auto* bgra = row + size_t(client.left + xPositions[index]) * 4;
		rgb[index] = {bgra[2], bgra[1], bgra[0]};
	}
	context.Unmap(&texture, 0);

	const auto black = [&rgb](size_t index) {
		return *std::max_element(rgb[index].begin(), rgb[index].end()) < 18;
	};
	const auto red = [&rgb](size_t index) {
		return rgb[index][0] >= 150 && rgb[index][0] > (std::max)(rgb[index][1], rgb[index][2]) + 65;
	};
	if (!(black(0) && red(1) && red(2) && black(3) && black(4))) {
		return false;
	}
	std::fputs(R"({"status":"pass","test":"Moonlight WGC pillarbox","client_width":1280,"client_height":720,"samples":[)", stdout);
	for (size_t index = 0; index < xPositions.size(); ++index) {
		std::printf("%s[%d,360,%d,%d,%d]", index ? "," : "", xPositions[index], rgb[index][0], rgb[index][1], rgb[index][2]);
	}
	std::puts("]}");
	std::fflush(stdout);
	return true;
}

bool SampleReceiverState(ID3D11DeviceContext& context, ID3D11Texture2D& texture, const RECT& client,
	wchar_t color, std::string& lastObservation) {
	const SizeInt32 size{client.right - client.left, client.bottom - client.top};
	const bool vertical = std::abs(4LL * size.Width - 3LL * size.Height) <= 4;
	Require(vertical || std::abs(9LL * size.Width - 16LL * size.Height) <= 16, "presented receiver lost its client aspect");
	const int along = vertical ? size.Height : size.Width;
	const int cross = vertical ? size.Width : size.Height;
	const int span = std::lround(cross * (vertical ? 3.0 / 4.0 : 4.0 / 3.0));
	const int expectedFirst = (along - span) / 2;
	const int primary = color == L'R' ? 0 : color == L'G' ? 1 : 2;
	// This scanline is between all three rows of remote mouse targets. The
	// guest's own cursor can cover an otherwise solid center pixel.
	D3D11_MAPPED_SUBRESOURCE map{};
	winrt::check_hresult(context.Map(&texture, 0, D3D11_MAP_READ, 0, &map));
	const auto* top = static_cast<const BYTE*>(map.pData) + size_t(client.top) * map.RowPitch + size_t(client.left) * 4;
	const auto rgb = [&](int p, int line) {
		const int x = vertical ? line : p, y = vertical ? p : line;
		const auto* pixel = top + size_t(y) * map.RowPitch + 4 * x;
		return std::array<int, 3>{pixel[2], pixel[1], pixel[0]};
	};
	int first = along, last = -1, error = 0;
	for (int p = 0; p < along; ++p) {
		const auto value = rgb(p, 3 * cross / 8);
		if (value[primary] > 130 && value[primary] > (std::max)(value[(primary + 1) % 3], value[(primary + 2) % 3]) + 60) {
			first = (std::min)(first, p);
			last = p;
		}
	}
	const std::array<int, 5> points{along / 16, along / 4, along / 2, 3 * along / 4, 15 * along / 16};
	std::array<std::array<int, 3>, 5> values{};
	std::array<std::array<int, 3>, 5> middle{};
	for (size_t i = 0; i < points.size(); ++i) {
		values[i] = rgb(points[i], 3 * cross / 8);
		middle[i] = rgb(points[i], cross / 2);
		for (int channel = 0; channel < 3; ++channel) {
			const int expected = (i == 0 || i == 4) ? 0 : channel == primary ? 219 : 47;
			error = (std::max)(error, std::abs(values[i][channel] - expected));
		}
	}
	// The guest fixture draws a turquoise game cursor using the position it
	// read back from Sunshine's input device. Locate it independently of the
	// requested click. Return geometry only, never a screenshot of the desktop.
	int minX = size.Width, minY = size.Height, maxX = -1, maxY = -1, markerPixels = 0;
	for (int y = 0; y < size.Height; ++y) {
		const BYTE* row = top + size_t(y) * map.RowPitch;
		for (int x = 0; x < size.Width; ++x) {
			const BYTE* pixel = row + size_t(x) * 4;
			if (pixel[2] > 85 || pixel[1] < 186 || pixel[0] < 178) continue;
			minX = (std::min)(minX,x); minY = (std::min)(minY,y);
			maxX = (std::max)(maxX,x); maxY = (std::max)(maxY,y);
			++markerPixels;
		}
	}
	context.Unmap(&texture, 0);
	if (error > 12 || std::abs(first - expectedFirst) > 3 || std::abs(last + 1 - (expectedFirst + span)) > 3) {
		char info[256];
		std::snprintf(info, sizeof(info), "%dx%d expected %c, span [%d,%d], max error %d, "
			"left/center/right RGB [%d,%d,%d] [%d,%d,%d] [%d,%d,%d]", size.Width, size.Height, char(color),
			first, last, error, values[0][0], values[0][1], values[0][2], values[2][0], values[2][1], values[2][2],
			values[4][0], values[4][1], values[4][2]);
		lastObservation = info;
		return false;
	}
	const char axis = vertical ? 'y' : 'x';
	std::printf(R"({"width":%d,"height":%d,"state":"%c","scan_axis":"%c","first_video_%c":%d,"last_video_%c":%d,"max_code_error":%d,"rgb":[)",
		size.Width, size.Height, char(color), axis, axis, first, axis, last, error);
	for (size_t i = 0; i < values.size(); ++i)
		std::printf("%s[%d,%d,%d]", i ? "," : "", values[i][0], values[i][1], values[i][2]);
	std::fputs(vertical ? "],\"middle_column_rgb\":[" : "],\"middle_row_rgb\":[", stdout);
	for (size_t i = 0; i < middle.size(); ++i)
		std::printf("%s[%d,%d,%d]", i ? "," : "", middle[i][0], middle[i][1], middle[i][2]);
	if (markerPixels >= 12)
		std::printf("],\"game_pointer_bounds\":[%d,%d,%d,%d],\"game_pointer_pixels\":%d}\n",
			minX,minY,maxX,maxY,markerPixels);
	else std::puts("],\"game_pointer_bounds\":null}");
	std::fflush(stdout);
	return true;
}

enum class CaptureRole { Output, Fixture, MoonlightViewport, RawReceiver, PresentedReceiver, SunshineSource, OpeningSource };

void SaveFixtureFrame(ID3D11DeviceContext& context, ID3D11Texture2D& texture, SizeInt32 size) {
	const auto root = std::filesystem::canonical(LR"(E:\VN-Upscaler\work\fixtures)");
	const auto folder = std::filesystem::canonical(std::filesystem::current_path());
	const auto relative = folder.lexically_relative(root);
	Require(!relative.empty() && relative != L"." && *relative.begin() != L".." && !relative.has_root_path(),
		"fixture images may only be created in an E-drive verification run");
	const DWORD stride = DWORD(size.Width) * 4;
	const size_t byteCount = size_t(stride) * size.Height;
	Require(byteCount <= 256u * 1024 * 1024, "unexpected fixture frame size");
	std::vector<BYTE> image(byteCount);
	D3D11_MAPPED_SUBRESOURCE mapping{};
	winrt::check_hresult(context.Map(&texture, 0, D3D11_MAP_READ, 0, &mapping));
	for (int y = 0; y < size.Height; ++y) {
		const auto* source = static_cast<const BYTE*>(mapping.pData) + size_t(y) * mapping.RowPitch;
		std::copy_n(source, stride, image.data() + size_t(y) * stride);
	}
	context.Unmap(&texture, 0);
	BITMAPV5HEADER header{};
	header.bV5Size = sizeof(header);
	header.bV5Width = size.Width;
	header.bV5Height = -size.Height;
	header.bV5Planes = 1;
	header.bV5BitCount = 32;
	header.bV5Compression = BI_BITFIELDS;
	header.bV5RedMask = 0x00ff0000;
	header.bV5GreenMask = 0x0000ff00;
	header.bV5BlueMask = 0x000000ff;
	header.bV5AlphaMask = 0xff000000;
	header.bV5CSType = LCS_sRGB;
	header.bV5SizeImage = DWORD(byteCount);
	BITMAPFILEHEADER file{};
	file.bfType = 0x4d42;
	file.bfOffBits = sizeof(file) + sizeof(header);
	file.bfSize = file.bfOffBits + header.bV5SizeImage;
	winrt::file_handle out(CreateFileW((folder / L"scene.bmp").c_str(), GENERIC_WRITE, 0, nullptr,
		CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
	Require(bool(out), "cannot create new fixture frame");
	const auto write = [&](const void* data, DWORD count) {
		DWORD written = 0;
		Require(WriteFile(out.get(), data, count, &written, nullptr) && written == count, "incomplete fixture frame");
	};
	write(&file, sizeof(file));
	write(&header, sizeof(header));
	write(image.data(), header.bV5SizeImage);
}

void InspectOpeningClient(HWND window, ID3D11DeviceContext& context, ID3D11Texture2D& texture, SizeInt32 size) {
	RECT frame{};
	winrt::check_hresult(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame)));
	const RECT client = ScreenClient(window);
	Require(frame.right - frame.left == size.Width && frame.bottom - frame.top == size.Height &&
		client.left >= frame.left && client.top >= frame.top && client.right <= frame.right && client.bottom <= frame.bottom,
		"WGC did not return the exact authored window bounds");
	D3D11_MAPPED_SUBRESOURCE map{};
	winrt::check_hresult(context.Map(&texture, 0, D3D11_MAP_READ, 0, &map));
	DWORD lit = 0, opaque = 0, interior = 0;
	std::fputs("{\"examples_xy_rgba\":[", stdout);
	for (LONG y = 0; y < client.bottom - client.top; ++y) {
		const BYTE* row = static_cast<const BYTE*>(map.pData) + size_t(client.top - frame.top + y) * map.RowPitch;
		for (LONG x = 0; x < client.right - client.left; ++x) {
			const BYTE* bgra = row + size_t(client.left - frame.left + x) * 4;
			if ((bgra[0] | bgra[1] | bgra[2]) == 0) continue;
			if (lit < 16) std::printf("%s[%ld,%ld,%u,%u,%u,%u]", lit ? "," : "", x, y, bgra[2], bgra[1], bgra[0], bgra[3]);
			++lit;
			opaque += bgra[3] == 255;
			interior += x >= 20 && x < client.right - client.left - 20 && y >= 20 && y < client.bottom - client.top - 20;
		}
	}
	context.Unmap(&texture, 0);
	std::printf("],\"size\":[%ld,%ld],\"client_offset\":[%ld,%ld],\"lit\":%lu,\"opaque_lit\":%lu,\"interior_lit\":%lu}\n",
		client.right-client.left, client.bottom-client.top, client.left-frame.left, client.top-frame.top, lit, opaque, interior);
	SaveFixtureFrame(context, texture, size);
}

bool SampleBlackInterior(ID3D11DeviceContext& context, ID3D11Texture2D& image, SizeInt32 size) {
	// Windows may draw a border around the output. Check every RGB channel
	// in the inner rectangle so an old frame or a dim scene fails the check.
	const int margin = 16;
	Require(size.Width > 2 * margin && size.Height > 2 * margin, "output is too small for the black-frame check");
	D3D11_MAPPED_SUBRESOURCE mapping{};
	winrt::check_hresult(context.Map(&image, 0, D3D11_MAP_READ, 0, &mapping));
	bool black = true;
	for (int y = margin; black && y < size.Height - margin; ++y) {
		const auto* row = static_cast<const BYTE*>(mapping.pData) + size_t(y) * mapping.RowPitch;
		for (int x = margin; x < size.Width - margin; ++x) {
			const auto* pixel = row + 4 * x;
			if (pixel[0] || pixel[1] || pixel[2]) {
				black = false;
				break;
			}
		}
	}
	context.Unmap(&image, 0);
	if (black) std::printf("{\"status\":\"pass\",\"black_pixels\":%llu,\"margin\":%d}\n",
		(uint64_t(size.Width) - 2 * margin) * (size.Height - 2 * margin), margin);
	return black;
}

void CaptureWindowSample(HWND window, CaptureRole role = CaptureRole::Output, bool saveFixture = false,
	bool expectBlack = false, wchar_t receiverColor = 0) {
	const bool originalSource = role == CaptureRole::Fixture || role == CaptureRole::SunshineSource;
	const bool receiverViewport = role == CaptureRole::MoonlightViewport;
	Require(GraphicsCaptureSession::IsSupported(), "Windows Graphics Capture unavailable");
	auto factory = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
	GraphicsCaptureItem item{ nullptr };
	winrt::check_hresult(factory->CreateForWindow(
		window, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item)
	));
	const SizeInt32 itemSize = item.Size();
	Require(itemSize.Width > 0 && itemSize.Height > 0, "capture item has invalid dimensions");

	winrt::com_ptr<ID3D11Device> device;
	winrt::com_ptr<ID3D11DeviceContext> context;
	winrt::check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
		D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, context.put()
	));
	winrt::com_ptr<::IInspectable> inspectable;
	winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(device.as<IDXGIDevice>().get(), inspectable.put()));
	const auto projectedDevice = inspectable.as<IDirect3DDevice>();
	auto pool = Direct3D11CaptureFramePool::CreateFreeThreaded(
		projectedDevice, DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, itemSize
	);
	auto session = pool.CreateCaptureSession(item);
	if (ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsCursorCaptureEnabled")) {
		session.IsCursorCaptureEnabled(false);
	}
	session.StartCapture();

	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
	unsigned received = 0;
	std::string lastReceiverObservation = "no captured output frame";
	int maxNonBlack = 0;
	int maxColored = 0;
	while (std::chrono::steady_clock::now() < deadline) {
		auto frame = pool.TryGetNextFrame();
		if (!frame) {
			std::this_thread::sleep_for(std::chrono::milliseconds(25));
			continue;
		}

		winrt::com_ptr<ID3D11Texture2D> texture;
		auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
		winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(texture.put())));
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		const SizeInt32 content = frame.ContentSize();
		Require(content.Width > 0 && content.Height > 0 &&
			UINT(content.Width) <= desc.Width && UINT(content.Height) <= desc.Height,
			"capture size changed during sample"
		);
		Require(desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM, "unexpected pixel format");
		desc.Usage = D3D11_USAGE_STAGING;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		desc.BindFlags = 0;
		desc.MiscFlags = 0;
		winrt::com_ptr<ID3D11Texture2D> mapped;
		winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, mapped.put()));
		context->CopyResource(mapped.get(), texture.get());
		if (role == CaptureRole::PresentedReceiver || role == CaptureRole::RawReceiver) {
			const RECT client = role == CaptureRole::RawReceiver ? ReceiverClientInCapture(window, content) :
				RECT{0, 0, content.Width, content.Height};
			if (SampleReceiverState(*context, *mapped, client, receiverColor, lastReceiverObservation)) {
				frame.Close();
				session.Close();
				pool.Close();
				return;
			}
			continue;
		}
		if (role == CaptureRole::OpeningSource) {
			InspectOpeningClient(window, *context, *mapped, content);
			return;
		}
		if (expectBlack) {
			if (SampleBlackInterior(*context, *mapped, content)) return;
			continue;
		}
		if (receiverViewport) {
			if (SampleReceiverViewport(window, *context, *mapped, content)) {
				return;
			}
			continue;
		}
		const PixelSample sample = Sample(*context, *mapped, content);
		++received;
		maxNonBlack = (std::max)(maxNonBlack, sample.nonBlack);
		maxColored = (std::max)(maxColored, sample.colored);

		if (sample.nonBlack >= 20 && sample.colored >= 20) {
			if (saveFixture) SaveFixtureFrame(*context, *mapped, content);
			std::printf(
				"{\"status\":\"pass\",\"test\":\"local WGC %s sample\","
				"\"width\":%d,\"height\":%d,\"sample_count\":256,\"nonblack\":%d,\"colored\":%d,"
				"\"sample_hash\":\"%016llx\",\"frame_rgb_hash\":\"%016llx\"",
				originalSource ? "source" : "output", content.Width, content.Height, sample.nonBlack, sample.colored,
				static_cast<unsigned long long>(sample.hash),
				static_cast<unsigned long long>(sample.frameRgbHash)
			);
			if (role == CaptureRole::SunshineSource) {
				std::printf(",\"center_rgb\":[%d,%d,%d]", sample.center[0], sample.center[1], sample.center[2]);
			}
			const auto printValues = [](const char* name, const std::array<int, 4>& values) {
				std::printf(",\"%s\":[%d,%d,%d,%d]", name, values[0], values[1], values[2], values[3]);
			};
			printValues("corner_alpha", sample.cornerAlpha);
			printValues("corner_translucent_run", sample.cornerRun);
			printValues("edge_alpha", sample.edgeAlpha);
			std::puts("}");
			std::fflush(stdout);
			frame.Close();
			session.Close();
			pool.Close();
			return;
		}
	}
	Require(!expectBlack, "the presented fixture never reached black");
	Require(!receiverViewport, "Moonlight WGC frames did not match the painted video and its trailing bars");
	if (role == CaptureRole::PresentedReceiver || role == CaptureRole::RawReceiver) {
		throw std::runtime_error(std::string(role == CaptureRole::RawReceiver ? "raw" : "presented") +
			" Moonlight frame did not match the expected state and both pillarboxes: " + lastReceiverObservation);
	}
	if (originalSource) {
		session.Close();
		pool.Close();
		std::printf("{\"status\":\"no_usable_frame\",\"test\":\"local WGC source sample\","
			"\"frames_received\":%u,\"max_nonblack\":%d,\"max_colored\":%d}\n", received, maxNonBlack, maxColored);
		return;
	}
	throw std::runtime_error("no non-black original fixture frame captured before timeout");
}

void VerifyLabReceiver(HWND window, DWORD expectedPid, const std::filesystem::path& executable) {
	const auto exact = std::filesystem::absolute(executable).lexically_normal();
	DWORD pid = 0;
	Require(exact.filename() == L"Moonlight-VN-Loopback.exe" &&
		exact.parent_path().parent_path() == LR"(E:\VN-Upscaler\work)" &&
		exact.parent_path().filename().native().starts_with(L"moonlight-win-loopback-profile-") &&
		GetWindowThreadProcessId(window, &pid) && pid == expectedPid &&
		IsWindowVisible(window) && !IsIconic(window) && ClassIs(window, L"SDL_app") &&
		TitleIs(window, L"VN Windows Loopback Guest - Moonlight"), "unexpected disposable Moonlight receiver");
	VerifyImage(window, exact);
}

}

int wmain(int argc, wchar_t* argv[]) {
	const bool playerReceiver = argc == 7 && std::wstring_view(argv[1]) == L"--sample-player-receiver";
	if (argc != 4 && argc != 5 && argc != 6 && !playerReceiver) {
		std::fputs("Usage: OutputCapture.exe <scaling HWND> <fork exe> <fixture exe on E:> [engine fixture PID] [--save-fixture]\n", stderr);
		std::fputs("       OutputCapture.exe --inspect-child <fixture HWND> <canvas HWND> <fixture exe on E:>\n", stderr);
		std::fputs("       OutputCapture.exe --sample-native-source <fixture HWND> <fixture PID> <fixture exe on E:>\n", stderr);
		std::fputs("       OutputCapture.exe --compare-native-linear <fixture HWND> <fixture PID> <fixture exe on E:> <reference white nits>\n", stderr);
		std::fputs("       OutputCapture.exe --sample-lab-moonlight <receiver HWND> <receiver PID> <lab exe on E:>\n", stderr);
		std::fputs("       OutputCapture.exe --sample-player-receiver <output HWND> <registered engine> <receiver PID> <lab exe> R|G|B\n", stderr);
		std::fputs("       OutputCapture.exe --sample-lab-sunshine <source HWND> <source PID> <lab exe on E:>\n", stderr);
		std::fputs("       OutputCapture.exe --sample-desktop-lab-marker <source HWND> <source PID> <lab exe on E:> R|G|B\n", stderr);
		std::fputs("       OutputCapture.exe --watch-player-cursor <output HWND> <registered engine> <fixture PID> <solid fixture exe>\n", stderr);
		std::fputs("       OutputCapture.exe --watch-window-cursor|--watch-window-os-cursor <output HWND> <registered engine> <fixture PID> <solid fixture exe>\n", stderr);
		std::fputs("       OutputCapture.exe --watch-fixture-cursor <fixture HWND> <fixture PID> <solid fixture exe>\n", stderr);
		return 2;
	}

	try {
		winrt::init_apartment(winrt::apartment_type::multi_threaded);
		const std::wstring_view mode(argv[1]);
		if (argc == 5 && mode == L"--watch-fixture-cursor") {
			Require(SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE,
				"cannot measure physical fixture pixels");
			const HWND source = ParseWindow(argv[2]);
			const DWORD expected = ParseFixturePid(argv[3]);
			DWORD pid{};
			Require(GetWindowThreadProcessId(source, &pid) && expected == pid && GetForegroundWindow() == source &&
				ClassIs(source, L"VNUpscalerOriginalFixture"), "cursor sampling requires the active original fixture");
			VerifyImage(source, argv[4]);
			WatchFixtureCursor(source, pid);
			return 0;
		}
		const bool watchWindowCursor = mode == L"--watch-window-cursor" || mode == L"--watch-window-os-cursor";
		if (argc == 6 && (mode == L"--watch-player-markers" || mode == L"--watch-player-cursor" || watchWindowCursor)) {
			Require(SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE,
				"cannot measure physical picture pixels");
			const HWND output = ParseWindow(argv[2]);
			const HWND source = HWND(GetPropW(output, L"VN.PresentationReady"));
			DWORD pid = 0;
			Require(source && GetWindowThreadProcessId(source, &pid) != 0 && pid == ParseFixturePid(argv[4]) &&
				source == HWND(GetPropW(output, L"Magpie.SrcHWND")) && GetForegroundWindow() == source &&
				IsWindowVisible(output) && ClassIs(output, L"VN_Upscaler_Scaling") && ClassIs(source, L"VNUpscalerOriginalFixture"),
				"marker capture requires the registered picture and the foreground authored game");
			VerifyImage(output, argv[3]);
			VerifyImage(source, argv[5]);
			const auto edge = [&](const wchar_t* name) { return LONG(LONG_PTR(GetPropW(output, name))); };
			const RECT picture{edge(L"Magpie.DestLeft"), edge(L"Magpie.DestTop"), edge(L"Magpie.DestRight"), edge(L"Magpie.DestBottom")};
			if (mode == L"--watch-player-cursor") WatchCursorPixels(source, ScreenClient(source), output, picture);
			else if (watchWindowCursor) WatchWindowCursor(source, ScreenClient(source), output, picture, mode == L"--watch-window-os-cursor");
			else WatchPlayerMarkers(source, ScreenClient(source), output, picture);
			return 0;
		}
		if (playerReceiver) {
			Require(SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE,
				"cannot use physical presentation pixels");
			const HWND output = ParseWindow(argv[2]);
			const HWND source = HWND(GetPropW(output, L"VN.PresentationReady"));
			Require(source && source == HWND(GetPropW(output, L"Magpie.SrcHWND")) && GetForegroundWindow() == source &&
				IsWindowVisible(output) && ClassIs(output, L"VN_Upscaler_Scaling") && TitleIs(output, L"VN Upscaler"),
				"the presented picture is not the foreground lab receiver");
			VerifyImage(output, argv[3]);
			VerifyLabReceiver(source, ParseFixturePid(argv[4]), argv[5]);
			const std::wstring_view color = argv[6];
			Require(color.size() == 1 && std::wstring_view(L"RGB").find(color[0]) != std::wstring_view::npos, "invalid receiver state");
			CaptureWindowSample(source, CaptureRole::RawReceiver, false, false, color[0]);
			Require(source == HWND(GetPropW(output, L"VN.PresentationReady")) && GetForegroundWindow() == source,
				"the foreground receiver changed between WGC samples");
			CaptureWindowSample(output, CaptureRole::PresentedReceiver, false, false, color[0]);
			return 0;
		}
		const bool desktopMarker = argc == 6 && std::wstring_view(argv[1]) == L"--sample-desktop-lab-marker";
		if (desktopMarker || (argc == 5 && std::wstring_view(argv[1]) == L"--sample-lab-sunshine")) {
			const HWND window = ParseWindow(argv[2]);
			const DWORD expectedPid = ParseFixturePid(argv[3]);
			DWORD pid = 0;
			const auto executable = std::filesystem::absolute(argv[4]).lexically_normal();
			Require(executable == LR"(E:\VN-Upscaler\artifacts\sunshine-source\VnSunshineSource.exe)" &&
				GetWindowThreadProcessId(window, &pid) != 0 && pid == expectedPid &&
				IsWindowVisible(window) && !IsIconic(window) && ClassIs(window, L"VnSunshineLabSource") &&
				TitleIs(window, L"VN Sunshine Lab Source"),
				"target is not the expected disposable Sunshine source window");
			VerifyImage(window, executable);
			if (desktopMarker) {
				Require(SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE,
					"cannot use physical desktop coordinates");
				Require(std::wstring_view(argv[5]).size() == 1, "invalid desktop marker argument");
				SampleDesktopLabMarker(window, argv[5][0]);
				return 0;
			}
			CaptureWindowSample(window, CaptureRole::SunshineSource);
			return 0;
		}
		if (argc == 5 && std::wstring_view(argv[1]) == L"--sample-lab-moonlight") {
			Require(SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE,
				"cannot use physical Moonlight client pixels");
			const HWND window = ParseWindow(argv[2]);
			const DWORD expectedPid = ParseFixturePid(argv[3]);
			const auto executable = std::filesystem::absolute(argv[4]).lexically_normal();
			VerifyLabReceiver(window, expectedPid, executable);
			CaptureWindowSample(window, CaptureRole::MoonlightViewport);
			return 0;
		}
		if (argc == 5 && std::wstring_view(argv[1]) == L"--inspect-child") {
			Require(SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE,
				"cannot use physical desktop coordinates");
			InspectChild(ParseWindow(argv[2]), ParseWindow(argv[3]), argv[4]);
			std::fflush(stdout);
			return 0;
		}
		if (argc == 5 && std::wstring_view(argv[1]) == L"--inspect-opening") {
			Require(SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE, "cannot read physical client dimensions");
			const HWND source = ParseWindow(argv[2]);
			DWORD pid = 0;
			const auto image = std::filesystem::absolute(argv[4]).lexically_normal();
			wchar_t title[128]{};
			Require(GetWindowThreadProcessId(source, &pid) && pid == ParseFixturePid(argv[3]) &&
				ClassIs(source, L"VNUpscalerOriginalFixture") && GetWindowTextW(source, title, 128) &&
				std::wstring_view(title).starts_with(L"VN Opening ") && IsWindowVisible(source) &&
				image == LR"(E:\VN-Upscaler\work\fixtures\bin\VnEngineFixture.exe)", "unexpected dark-opening source");
			VerifyImage(source, image);
			CaptureWindowSample(source, CaptureRole::OpeningSource);
			return 0;
		}
		const bool compareLinear = argc == 6 && std::wstring_view(argv[1]) == L"--compare-native-linear";
		if (compareLinear || (argc == 5 && std::wstring_view(argv[1]) == L"--sample-native-source")) {
			const HWND source = ParseWindow(argv[2]);
			const DWORD expectedPid = ParseFixturePid(argv[3]);
			DWORD sourcePid = 0;
			Require(GetWindowThreadProcessId(source, &sourcePid) != 0 && sourcePid == expectedPid &&
				IsWindowVisible(source) && !IsIconic(source) && ClassIs(source, L"VNUpscalerOriginalFixture") &&
				(TitleIs(source, L"VN Engine Fixture [GDI]") || TitleIs(source, L"VN Engine Fixture [GDI uniform alpha]") ||
					TitleIs(source, L"VN Engine Fixture [GDI per-pixel alpha]") || TitleIs(source, L"VN Engine Fixture [DirectDraw 7]")),
				"target is not the expected visible original native fixture");
			VerifyImage(source, argv[4]);
			if (compareLinear) {
				wchar_t* after = nullptr;
				const float white = std::wcstof(argv[5], &after);
				Require(after != argv[5] && !*after && std::isfinite(white) && white >= 40.0f && white <= 1000.0f,
					"reference white nits must be between 40 and 1000");
				ProbeSourceColor(source, white);
			} else {
				CaptureWindowSample(source, CaptureRole::Fixture);
			}
			return 0;
		}
		const bool saveFixture = argc >= 5 && std::wstring_view(argv[argc - 1]) == L"--save-fixture";
		const bool expectBlack = argc == 5 && std::wstring_view(argv[4]) == L"--expect-black";
		Require(argc != 6 || saveFixture, "unknown six-argument capture mode");
		const HWND window = ParseWindow(argv[1]);
		Require(IsWindowVisible(window) && ClassIs(window, L"VN_Upscaler_Scaling") && TitleIs(window, L"VN Upscaler"),
			"target is not the visible streaming output");
		VerifyImage(window, argv[2]);
		const HWND fixture = static_cast<HWND>(GetPropW(window, L"Magpie.SrcHWND"));
		if (argc - int(saveFixture) - int(expectBlack) == 5) {
			const DWORD expectedPid = ParseFixturePid(argv[4]);
			DWORD sourcePid = 0;
			Require(GetWindowThreadProcessId(fixture, &sourcePid) != 0 && sourcePid == expectedPid,
				"source does not belong to the expected engine fixture process");
			const bool renpy = ClassIs(fixture, L"SDL_app") && TitleIs(fixture, L"VN Engine Fixture [RenPy]");
			const bool kirikiri = ClassIs(fixture, L"TVPMainWindow") && TitleIs(fixture, L"VN Engine Fixture [KirikiriZ]");
			const bool godot = ClassIs(fixture, L"Engine") && TitleIs(fixture, L"VN Engine Fixture [Godot] (DEBUG)");
			const bool tyrano = ClassIs(fixture, L"Chrome_WidgetWin_1") && TitleIs(fixture, L"VN Engine Fixture [TyranoScript]");
			const bool onscripter = ClassIs(fixture, L"SDL_app") && TitleIs(fixture, L"VN Engine Fixture [ONScripter]");
			const auto fixturePath = std::filesystem::absolute(argv[3]).lexically_normal();
			const bool nscripter = ClassIs(fixture, L"NScripter") && TitleIs(fixture, L"VN Engine Fixture [NScripter]") &&
				fixturePath.filename() == L"nscr.exe" && fixturePath.parent_path().parent_path() == LR"(E:\VN-Upscaler\work\nscripter-fixture)";
			const bool suika3 = ClassIs(fixture, L"AppMain") && TitleIs(fixture, L"VN Engine Fixture [Suika3]");
			const bool axmol = ClassIs(fixture, L"GLFW30") && TitleIs(fixture, L"VN Engine Fixture [Axmol]");
			const bool system4 = ClassIs(fixture, L"SDL_app") && TitleIs(fixture, L"VN Engine Fixture [xsystem4] - XSystem4");
			const bool easyRpg = ClassIs(fixture, L"SDL_app") && TitleIs(fixture, L"VN Engine Fixture [EasyRPG] - EasyRPG Player");
			const bool rpgMv = ClassIs(fixture, L"Chrome_WidgetWin_1") && TitleIs(fixture, L"VN Engine Fixture [RPG Maker MV]");
			Require(renpy || kirikiri || godot || tyrano || onscripter || nscripter || suika3 || axmol || system4 || easyRpg || rpgMv,
				"captured content is not an original engine fixture");
		} else {
			Require(ClassIs(fixture, L"VNUpscalerOriginalFixture"), "captured content is not the original native fixture");
		}
		VerifyImage(fixture, argv[3]);
		CaptureWindowSample(window, CaptureRole::Output, saveFixture, expectBlack);
		return 0;
	} catch (const winrt::hresult_error& error) {
		std::fprintf(stderr, "FAIL: WGC HRESULT 0x%08lx\n", static_cast<unsigned long>(error.code().value));
	} catch (const std::exception& error) {
		std::fprintf(stderr, "FAIL: %s\n", error.what());
	}
	return 1;
}
