#include "StreamingInput.h"
#include "BlackBorders.h"
#include "OutputDisplays.h"
#include "VnPlayerGeometry.h"
#include "include/OutputAlignment.h"

#include <windowsx.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <vector>

void TestMotionBeforeButtons();
void TestInputCore();
int VerifyAxmolButtonOnly(const wchar_t* window, const wchar_t* processId, const wchar_t* path, std::wstring_view choice);
int VerifyRpgMakerMvButtonOnly(wchar_t** args);
bool TestReparentedInput();
int RunUipiProbe(bool visual);
int RunUipiSender(const wchar_t* window, const wchar_t* owner, bool visual);

namespace {

using Magpie::StreamingGeometry::AspectFit;
using Magpie::StreamingGeometry::MapPoint;

void Require(bool condition, const char* description) {
	if (!condition) {
		std::fprintf(stderr, "FAIL: %s, Win32 error %lu\n", description, GetLastError());
		std::exit(1);
	}
}

bool SamePoint(POINT first, POINT second) {
	return first.x == second.x && first.y == second.y;
}

bool MappingIs(POINT point, RECT from, RECT to, POINT expected, bool clamp = false) {
	const auto mapped = MapPoint(point, from, to, clamp);
	return mapped && SamePoint(*mapped, expected);
}

void TestPlayerWindows() {
	// A second display can be left of or above the primary. Real placement
	// and the published pointer geometry must use that display's origin.
	const RECT offset{ -1921, -1081, -920, -380 };
	for (int row = 0; row < 3; ++row) {
		for (int col = 0; col < 3; ++col) {
			const RECT placed = Magpie::AlignOutput(offset, {800, 600}, Magpie::OutputAlignment(row * 3 + col));
			const LONG x = offset.left + col * 201 / 2, y = offset.top + row * 101 / 2;
			const RECT expected{x, y, x + 800, y + 600};
			Require(EqualRect(&placed, &expected), "all nine alignments use the physical output origin with odd letterboxing");
		}
	}
	const RECT work{ -2880, -100, 0, 1604 };
	const RECT content{ -2690, 140, -2050, 620 };
	const RECT frame{ -2703, 82, -2037, 633 };
	const RECT mirroredContent{ -805, 140, -165, 620 };
	const RECT mirroredFrame{ -818, 82, -152, 633 };
	const auto reading = Magpie::FitPlayerWindow(content, frame, work, 144);
	Require(reading && reading->left == work.left && reading->right - reading->left == 1772 &&
		reading->bottom - reading->top == 1329, "reading window fits a negative-coordinate work area");
	const auto pixelLimited = Magpie::FitPlayerWindow(content, frame, work, 144, true);
	Require(pixelLimited && EqualRect(&*pixelLimited, &*reading), "a whole pixel multiple must fit inside the window size limit");
	const auto pixelReading = Magpie::FitPlayerWindow(content, frame, {-2880, -100, 0, 1620}, 144, true);
	Require(pixelReading && pixelReading->right - pixelReading->left == 1920 && pixelReading->bottom - pixelReading->top == 1440,
		"pixel art opens on a complete 3x grid");
	const auto pixelCompanion = Magpie::FitPlayerCompanion(content, frame, work, 144, nullptr, true);
	Require(pixelCompanion && pixelCompanion->left >= frame.right + 18 && pixelCompanion->right - pixelCompanion->left == 1920,
		"beside the game the pixel grid still fits at 3x");
	for (UINT dpi : {96u, 144u, 192u}) {
		const auto right = Magpie::FitPlayerCompanion(content, frame, work, dpi);
		const auto left = Magpie::FitPlayerCompanion(mirroredContent, mirroredFrame, work, dpi);
		Require(right && left && right->left >= frame.right + MulDiv(12, int(dpi), 96) &&
			left->right <= mirroredFrame.left - MulDiv(12, int(dpi), 96), "native input and companion keep a DPI-scaled gap");
		Require(right->right <= work.right && right->bottom <= work.bottom && left->left >= work.left &&
			(right->right - right->left) * 3 == (right->bottom - right->top) * 4,
			"side picture stays on the streamed monitor in its original aspect ratio");
	}
	const RECT portraitWork{ 0, -1920, 1080, 0 };
	const RECT high{ 210, -1820, 850, -1340 };
	const auto below = Magpie::FitPlayerCompanion(high, high, portraitWork, 144);
	Require(below && below->top >= high.bottom + 18, "portrait display uses the space below the game");
	const auto smallReading = Magpie::FitPlayerWindow(high, high, portraitWork, 144);
	const auto smallPixels = Magpie::FitPlayerWindow(high, high, portraitWork, 144, true);
	const auto smallCompanion = Magpie::FitPlayerCompanion(high, high, portraitWork, 144, nullptr, true);
	Require(smallReading && smallPixels && EqualRect(&*smallReading, &*smallPixels) &&
		below && smallCompanion && EqualRect(&*below, &*smallCompanion), "a narrow display retains its fractional enlargement");
	Require(!Magpie::FitPlayerCompanion(work, work, work, 96), "maximized input remains in place on a full display");
	Require(!Magpie::FitPlayerCompanion({-50, 20, 590, 500}, { -63, 0, 603, 513 }, { 0, 0, 1920, 1080 }, 96),
		"an off-screen input area does not get a companion");
	Require(!Magpie::FitPlayerWindow({}, frame, work, 144), "empty source rejected");
	const RECT lowGame{110, 225, 1070, 321}, tallFrame{107, 158, 1073, 324}, compactWork{0, 0, 1920, 800};
	const auto captionCovered = Magpie::FitPlayerWindow(lowGame, tallFrame, compactWork, 96);
	Require(captionCovered && captionCovered->top <= tallFrame.top && captionCovered->bottom >= tallFrame.bottom,
		"a shallow game with a tall system title opens with its entire frame covered");
	const RECT start{-2200, 100, -1240, 820};
	const auto near2x = Magpie::PlacePlayerWindow(start, content, work, 96, HTLEFT, {-315, 0}, true);
	const auto outside = Magpie::PlacePlayerWindow(start, content, work, 96, HTLEFT, {-312, 0}, true);
	const auto highDpi = Magpie::PlacePlayerWindow(start, content, work, 192, HTLEFT, {-312, 0}, true);
	Require(near2x && near2x->right == start.right && near2x->right - near2x->left == 1280 &&
		outside && outside->right - outside->left == 1272 && highDpi && highDpi->right - highDpi->left == 1280,
		"pixel sizing keeps a six-DIP snap distance and leaves arbitrary sizes available");
	const auto resize = Magpie::PlacePlayerWindow(start, content, work, 192, HTBOTTOMRIGHT, {-160, -120});
	Require(resize && resize->left == start.left && resize->top == start.top &&
		resize->right == -1400 && resize->bottom == 700, "diagonal resizing keeps the opposite corner anchored");
	const auto horizontal = Magpie::PlacePlayerWindow(start, content, work, 144, HTLEFT, {160, 500});
	Require(horizontal && horizontal->right == start.right && horizontal->left == -2040 &&
		horizontal->top + horizontal->bottom == start.top + start.bottom, "side resizing centres the other axis");
	const auto move = Magpie::PlacePlayerWindow(start, content, work, 96, HTCAPTION, {9000, -5000});
	Require(move && move->right == work.right && move->top == work.top && move->bottom - move->top == 720,
		"moving the picture clamps to a work area with a negative origin");
	const auto tiny = Magpie::PlacePlayerWindow(start, content, work, 192, HTTOPLEFT, {100000, 100000});
	Require(tiny && tiny->right - tiny->left == 384 && tiny->bottom - tiny->top == 288, "DPI-scaled minimum size");
	Require(Magpie::PlayerResizeHit({start.right - 9, start.bottom - 9}, start, 192) == HTBOTTOMRIGHT &&
		Magpie::PlayerResizeHit({start.left + 80, start.top + 50}, start, 192) == HTCLIENT,
		"resize grips leave interior game input alone");
	const RECT big{160, 160, 1864, 1438};
	const POINT grip{760, 196};
	const POINT across{-340, -940};
	const RECT crossing = Magpie::MovePlayerByGrip(big, grip, across);
	Require(crossing.left + 600 == across.x && crossing.top + 36 == across.y &&
		crossing.right - crossing.left == big.right - big.left && crossing.bottom - crossing.top == big.bottom - big.top,
		"crossing a display boundary keeps the grabbed pixel and picture size even when the picture spans both displays");
	const RECT above = Magpie::MovePlayerByGrip(big, grip, {grip.x, 0});
	Require(above.left == big.left && above.top == -36 && above.bottom == big.bottom - grip.y,
		"dragging the grip to the screen edge leaves a visible handle and lets the picture extend past the edge");
	const RECT back = Magpie::MovePlayerByGrip(big, grip, grip);
	Require(EqualRect(&back, &big), "moving away and returning to the original pointer gives the original window");
	std::puts("PASS: caption-free window and non-overlapping mouse view at multiple monitor origins and DPIs");
}

void TestOutputDisplayIdentity() {
	std::vector<Vn::OutputDisplay> displays{
		{L"\\\\.\\DISPLAY1", L"MONITOR-B", L"Display B"},
		{L"\\\\.\\DISPLAY2", L"MONITOR-A", L"Display A"}
	};
	const auto* moved = Vn::MatchOutputDisplay(displays, L"\\\\.\\DISPLAY1", L"monitor-a");
	Require(moved == &displays[1], "saved device identity follows a changed Windows display number");
	Require(Vn::MatchOutputDisplay(displays, L"\\\\.\\display1", {}) == &displays[0], "legacy GDI name remains usable");
	Require(!Vn::MatchOutputDisplay(displays, L"\\\\.\\DISPLAY1", L"MONITOR-REMOVED"),
		"missing stable identity must not select the new owner of an old Windows display number");
	displays[0].target = displays[1].target;
	Require(!Vn::MatchOutputDisplay(displays, {}, L"MONITOR-A"), "ambiguous identity must wait for an explicit choice");
	std::puts("PASS: persisted output display identity, legacy names and topology ambiguity");
	const auto active = Vn::EnumerateOutputDisplays();
	const auto identified = std::ranges::count_if(active, [](const auto& display) { return !display.target.empty(); });
	std::printf("Observed active Windows displays: %zu, uniquely described targets: %td\n", active.size(), identified);
}

void TestGeometry() {
	const RECT bounds{ -1920, 0, 0, 1080 };
	const RECT fitted = AspectFit({ 800, 600 }, bounds);
	const RECT expected{ -1680, 0, -240, 1080 };
	Require(EqualRect(&fitted, &expected), "4:3 aspect fit in 16:9, negative monitor origin");

	const RECT cropped{ 173, 81, 973, 681 };
	Require(MappingIs({ -1680, 0 }, fitted, cropped, { 173, 81 }), "first visible source pixel");
	Require(MappingIs({ -241, 1079 }, fitted, cropped, { 972, 680 }), "last visible source pixel");
	Require(!MapPoint({ -1681, 0 }, fitted, cropped), "reject left bar");
	Require(!MapPoint({ -240, 0 }, fitted, cropped), "reject right edge");
	Require(!MapPoint({ -241, 1080 }, fitted, cropped), "reject bottom edge");
	Require(MappingIs({ -1919, 1100 }, fitted, cropped, { 173, 680 }, true), "clamp held pointer");
	Require(!MapPoint({ 0, 0 }, {}, cropped), "reject zero-sized rectangles");
	Require(MappingIs({ 7, 3 }, { 7, 3, 8, 4 }, cropped, { 572, 380 }), "single pixel maps to center");

	const RECT odd = AspectFit({ 800, 600 }, { 3, -19, 504, 313 });
	const RECT oddExpected{ 32, -19, 475, 313 };
	Require(EqualRect(&odd, &oddExpected), "center and round odd-sized output");
	Require(MappingIs({ 474, 312 }, odd, cropped, { 972, 680 }), "last pixel in odd-sized output");

	for (int offset = 0; offset < 800; ++offset) {
		const POINT source{ cropped.left + offset, cropped.top + (offset * 17) % 600 };
		const auto output = MapPoint(source, cropped, fitted);
		Require(output && MappingIs(*output, fitted, cropped, source), "upscale round trip preserves source pixel");
	}
	std::puts("PASS: geometry, letterboxes, crop, negative origin, odd sizes, round trips");
}

void TestBlackBorderSuggestion() {
	constexpr uint32_t width = 320;
	constexpr uint32_t height = 320;
	constexpr uint32_t black = 0xFF040404;
	std::vector<uint32_t> image(size_t(width) * height, black);
	const auto fill = [&](uint32_t left, uint32_t top, uint32_t right, uint32_t bottom, uint32_t color) {
		for (uint32_t y = top; y < bottom; ++y) {
			for (uint32_t x = left; x < right; ++x) {
				image[size_t(y) * width + x] = color;
			}
		}
	};
	const auto suggest = [&]() { return Vn::SuggestBlackBorderCrop(image, width, height); };
	Require(!suggest(), "a black frame cannot suggest a crop");
	Require(!Vn::SuggestBlackBorderCrop(image, width, height + 1), "inconsistent input dimensions rejected");
	Require(!Vn::SuggestBlackBorderCrop({}, 0, 0), "empty input rejected");

	fill(0, 40, width, 280, 0xFF709CB2);
	Require(suggest() == std::array{ 0.0f, 0.125f, 1.0f, 0.875f }, "horizontal bars detected");
	std::ranges::fill(image, black);
	fill(40, 0, 280, height, 0xFFF0AC70);
	Require(suggest() == std::array{ 0.125f, 0.0f, 0.875f, 1.0f }, "vertical bars detected");
	image[size_t(160) * width + 19] = 0xFF8899EE;
	Require(!suggest(), "a colored control in a bar prevents dropping that area");

	std::ranges::fill(image, black);
	fill(40, 80, 280, 240, 0xFFE8CEAB);
	Require(suggest() == std::array{ 0.125f, 0.25f, 0.875f, 0.75f }, "four-axis framing detected");
	std::ranges::fill(image, black);
	fill(22, 0, 268, height, 0xFFE8CEAB);
	Require(!suggest(), "asymmetric dark margins require a manual crop");

	std::ranges::fill(image, black);
	for (uint32_t shade = 0; shade < 240; ++shade) {
		const uint32_t amplitude = std::min(255u, std::min(shade, 239 - shade) * 3);
		fill(shade + 40, 0, shade + 41, height, 0xFF000000 | (amplitude * 0x00010101));
	}
	Require(!suggest(), "a dark continuous vignette does not look like a hard letterbox edge");
	std::puts("PASS: crop suggestions and conservative rejection of black, asymmetric or obstructed frames");

	const auto canvas = [&] { return Vn::InspectFittedCanvas(image, width, height, 160, 120); };
	std::ranges::fill(image, black);
	Require(canvas() == Vn::FittedCanvas::Unclear, "a faded frame cannot establish a fixed canvas");
	fill(0, 0, 160, 120, 0xff54729a);
	Require(canvas() == Vn::FittedCanvas::Fixed, "original canvas left at upper left");
	fill(205, 155, 290, 235, 0xff54729a);
	Require(canvas() == Vn::FittedCanvas::Expanded, "a second rendered area disqualifies the old canvas");
	std::ranges::fill(image, black);
	fill(80, 100, 240, 220, 0xff54729a);
	Require(canvas() == Vn::FittedCanvas::Fixed, "game centered its old fixed-size canvas");
	std::ranges::fill(image, black);
	fill(0, 100, width, 220, 0xff54729a);
	Require(canvas() == Vn::FittedCanvas::Expanded, "a full-width cinematic letterbox remains fitted");
	std::puts("PASS: fixed-size game drawing areas after a real window resize");
}

struct Received {
	HWND hwnd;
	UINT message;
	WPARAM wParam;
	LPARAM lParam;
};

std::vector<Received> received;

LRESULT CALLBACK TestWindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
	switch (message) {
	case WM_MOUSEMOVE:
	case WM_LBUTTONDOWN:
	case WM_LBUTTONUP:
	case WM_LBUTTONDBLCLK:
	case WM_RBUTTONDOWN:
	case WM_RBUTTONUP:
	case WM_RBUTTONDBLCLK:
	case WM_MBUTTONDOWN:
	case WM_MBUTTONUP:
	case WM_MBUTTONDBLCLK:
	case WM_MOUSEWHEEL:
	case WM_MOUSEHWHEEL:
	case WM_MOUSELEAVE:
	case WM_CANCELMODE:
		received.push_back({ hwnd, message, wParam, lParam });
		return 0;
	case WM_XBUTTONDOWN:
	case WM_XBUTTONUP:
	case WM_XBUTTONDBLCLK:
		received.push_back({ hwnd, message, wParam, lParam });
		return TRUE;
	default:
		return DefWindowProcW(hwnd, message, wParam, lParam);
	}
}

void DrainMessages() {
	MSG msg;
	while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
		DispatchMessageW(&msg);
	}
}

void RequireEvent(HWND hwnd, UINT message, WPARAM wParam, POINT position, const char* description) {
	const LPARAM packed = MAKELPARAM(position.x, position.y);
	const bool found = std::any_of(received.begin(), received.end(), [&](const Received& event) {
		return event.hwnd == hwnd && event.message == message && event.wParam == wParam && event.lParam == packed;
	});
	if (!found) {
		std::fprintf(stderr, "Expected hwnd=%p message=%04x wParam=%llu x=%ld y=%ld\n",
			hwnd, message, static_cast<unsigned long long>(wParam), position.x, position.y);
		for (const Received& event : received) {
			std::fprintf(stderr, "  actual hwnd=%p message=%04x wParam=%llu x=%d y=%d\n",
				event.hwnd, event.message, static_cast<unsigned long long>(event.wParam),
				GET_X_LPARAM(event.lParam), GET_Y_LPARAM(event.lParam));
		}
	}
	Require(found, description);
}

HWND CreateTestWindow(HINSTANCE instance, DWORD style, HWND parent, POINT origin, SIZE size) {
	const DWORD exStyle = parent ? 0 : WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
	HWND window = CreateWindowExW(exStyle, L"VnScalerInputSelfTest", L"", style | WS_VISIBLE,
		origin.x, origin.y, size.cx, size.cy, parent, nullptr, instance, nullptr);
	Require(window && IsWindowVisible(window), "create synthetic Win32 window");
	return window;
}

void TestRouting() {
	Require(SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE,
		"use per-monitor-aware test context");
	const HINSTANCE instance = GetModuleHandleW(nullptr);
	WNDCLASSW cls{};
	cls.hInstance = instance;
	cls.style = CS_DBLCLKS;
	cls.lpszClassName = L"VnScalerInputSelfTest";
	cls.lpfnWndProc = TestWindowProc;
	Require(RegisterClassW(&cls) != 0, "register window class");

	// Window geometry is real; the mouse messages are synthetic and never move the cursor.
	const HWND source = CreateTestWindow(instance, WS_POPUP, nullptr, { -11000, 40 }, { 400, 300 });
	const HWND child = CreateTestWindow(instance, WS_CHILD, source, { 100, 100 }, { 100, 100 });
	const HWND preview = CreateTestWindow(instance, WS_POPUP, nullptr, { -10000, 20 }, { 800, 500 });
	const RECT sourceRect{ -11000, 40, -10600, 340 };
	const RECT previewBounds{ -10000, 20, -9200, 520 };
	const RECT viewport = AspectFit({ 400, 300 }, previewBounds);
	Magpie::StreamingInput input;

	const auto targetToPreview = [&](POINT sourceClient) {
		POINT screen = { sourceClient.x + sourceRect.left, sourceClient.y + sourceRect.top };
		const auto fitPoint = MapPoint(screen, sourceRect, viewport);
		Require(fitPoint.has_value(), "fixture point maps into viewport");
		return POINT{ fitPoint->x - previewBounds.left, fitPoint->y - previewBounds.top };
	};
	const auto handleMouse = [&](UINT message, WPARAM wParam, POINT point) {
		const bool handled = input.HandleMessage(preview, source, viewport, sourceRect,
			message, wParam, MAKELPARAM(point.x, point.y));
		Require(handled, "route recognized preview mouse message");
	};

	DrainMessages();
	received.clear();
	handleMouse(WM_LBUTTONDOWN, MK_LBUTTON, { 5, 10 });
	handleMouse(WM_LBUTTONUP, 0, { 5, 10 });
	DrainMessages();
	Require(received.empty(), "black bar never reaches source");

	const POINT testPoint = targetToPreview({ 135, 122 });
	handleMouse(WM_MOUSEMOVE, 0, testPoint);
	handleMouse(WM_LBUTTONDOWN, MK_LBUTTON | MK_SHIFT, testPoint);
	handleMouse(WM_RBUTTONDOWN, MK_LBUTTON | MK_RBUTTON, testPoint);
	const POINT dragPoint = targetToPreview({ 235, 122 });
	handleMouse(WM_MOUSEMOVE, MK_LBUTTON | MK_RBUTTON, dragPoint);
	handleMouse(WM_RBUTTONUP, MK_LBUTTON, dragPoint);
	handleMouse(WM_LBUTTONUP, 0, dragPoint);
	DrainMessages();
	RequireEvent(child, WM_MOUSEMOVE, 0, { 35, 22 }, "child client hover coordinates");
	RequireEvent(child, WM_LBUTTONDOWN, MK_LBUTTON | MK_SHIFT, { 35, 22 }, "child button down and modifier");
	RequireEvent(child, WM_RBUTTONDOWN, MK_LBUTTON | MK_RBUTTON, { 35, 22 }, "multi-button state");
	RequireEvent(child, WM_MOUSEMOVE, MK_LBUTTON | MK_RBUTTON, { 135, 22 }, "drag retains child target");
	RequireEvent(child, WM_RBUTTONUP, MK_LBUTTON, { 135, 22 }, "release right retains left");
	RequireEvent(child, WM_LBUTTONUP, 0, { 135, 22 }, "release left at mapped drag position");
	Require(!GetCapture(), "last up released preview capture");

	received.clear();
	handleMouse(WM_LBUTTONDBLCLK, MK_LBUTTON, testPoint);
	handleMouse(WM_LBUTTONUP, 0, testPoint);
	const POINT screenEvent = { testPoint.x + previewBounds.left, testPoint.y + previewBounds.top };
	handleMouse(WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, -120), screenEvent);
	handleMouse(WM_MOUSEHWHEEL, MAKEWPARAM(0, 60), screenEvent);
	DrainMessages();
	const POINT expectedWheel{ -10865, 162 };
	RequireEvent(child, WM_LBUTTONDBLCLK, MK_LBUTTON, { 35, 22 }, "double click honored for CS_DBLCLKS");
	RequireEvent(child, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, -120), expectedWheel, "vertical wheel and signed screen coords");
	RequireEvent(child, WM_MOUSEHWHEEL, MAKEWPARAM(0, 60), expectedWheel, "horizontal wheel and fractional detent");

	received.clear();
	handleMouse(WM_XBUTTONDOWN, MAKEWPARAM(MK_XBUTTON1, XBUTTON1), testPoint);
	handleMouse(WM_XBUTTONDBLCLK, MAKEWPARAM(MK_XBUTTON1 | MK_XBUTTON2, XBUTTON2), testPoint);
	handleMouse(WM_XBUTTONUP, MAKEWPARAM(MK_XBUTTON2, XBUTTON1), dragPoint);
	input.Cancel(preview);
	DrainMessages();
	RequireEvent(child, WM_XBUTTONDOWN, MAKEWPARAM(MK_XBUTTON1, XBUTTON1), { 35, 22 }, "first side button identity");
	RequireEvent(child, WM_XBUTTONDBLCLK, MAKEWPARAM(MK_XBUTTON1 | MK_XBUTTON2, XBUTTON2),
		{ 35, 22 }, "second side button double click and held-state mask");
	RequireEvent(child, WM_XBUTTONUP, MAKEWPARAM(MK_XBUTTON2, XBUTTON1), { 135, 22 }, "first side release retains second");
	RequireEvent(child, WM_XBUTTONUP, MAKEWPARAM(0, XBUTTON2), { 135, 22 }, "cancellation releases the specific held side button");

	received.clear();
	handleMouse(WM_LBUTTONDOWN, MK_LBUTTON, testPoint);
	handleMouse(WM_RBUTTONDOWN, MK_LBUTTON | MK_RBUTTON, testPoint);
	input.Cancel(preview);
	DrainMessages();
	RequireEvent(child, WM_CANCELMODE, 0, {}, "cancel informs gesture target");
	RequireEvent(child, WM_LBUTTONUP, MK_RBUTTON, { 35, 22 }, "cancel releases left");
	RequireEvent(child, WM_RBUTTONUP, 0, { 35, 22 }, "cancel releases right");
	Require(!GetCapture(), "cancel releases preview capture");

	received.clear();
	handleMouse(WM_MOUSEMOVE, 0, testPoint);
	handleMouse(WM_LBUTTONDOWN, MK_LBUTTON, testPoint);
	handleMouse(WM_LBUTTONUP, 0, testPoint);
	input.CancelIfDragging(preview);
	DrainMessages();
	Require(std::none_of(received.begin(), received.end(), [&](const Received& event) {
		return event.hwnd == child && (event.message == WM_MOUSELEAVE || event.message == WM_CANCELMODE);
	}), "ordinary capture release keeps source hover");

	received.clear();
	handleMouse(WM_LBUTTONDOWN, MK_LBUTTON, testPoint);
	handleMouse(WM_MOUSEMOVE, 0, testPoint);
	DrainMessages();
	RequireEvent(child, WM_CANCELMODE, 0, {}, "missing physical release cancels held state");
	RequireEvent(child, WM_LBUTTONUP, 0, { 35, 22 }, "missing physical release is reconciled");
	Require(!GetCapture(), "missing physical release ends preview capture");

	Require(input.LastDispatchError() == ERROR_SUCCESS, "no routing queue failure");
	DestroyWindow(preview);
	DestroyWindow(source);
	std::puts("PASS: synthetic window routing, child hit-test, wheels, buttons, and cancellation");
}

void TestSourcePointRouting() {
	const HINSTANCE instance = GetModuleHandleW(nullptr);
	const POINT sourceOrigin{
		GetSystemMetrics(SM_XVIRTUALSCREEN) - 1250, GetSystemMetrics(SM_YVIRTUALSCREEN) + 80
	};
	const HWND source = CreateTestWindow(instance, WS_POPUP, nullptr, sourceOrigin, { 400, 300 });
	const HWND child = CreateTestWindow(instance, WS_CHILD, source, { 100, 60 }, { 120, 140 });
	const HWND foreground = GetForegroundWindow();
	const HWND focus = GetFocus();
	const HWND capture = GetCapture();
	POINT cursor{};
	const bool haveCursor = GetPhysicalCursorPos(&cursor) != FALSE;
	RECT viewport{ 96, 54, 696, 454 };
	RECT crop{ sourceOrigin.x + 20, sourceOrigin.y + 20, sourceOrigin.x + 380, sourceOrigin.y + 260 };
	Magpie::StreamingInput input;
	const auto send = [&](UINT message, WPARAM flags, POINT point) {
		Require(input.HandleSourcePoint(source, viewport, crop, message, flags, point), "handle remote mouse source point");
		Require(GetCapture() == capture && GetForegroundWindow() == foreground && GetFocus() == focus,
			"remote mouse handling keeps capture, focus and foreground unchanged while buttons are held");
	};

	DrainMessages();
	received.clear();
	const POINT leftBar{ 20, 204 };
	send(WM_LBUTTONDOWN, MK_LBUTTON, leftBar);
	send(WM_LBUTTONUP, 0, leftBar);
	send(WM_MOUSEWHEEL, MAKEWPARAM(0, 120), leftBar);
	Require(!input.HandleSourcePoint(source, viewport, crop, WM_KEYDOWN, VK_RETURN, { 296, 204 }),
		"source-point routing rejects keyboard messages");
	DrainMessages();
	Require(received.empty(), "encoded left bar emits no source messages");

	const POINT initial{ 296, 204 };
	send(WM_LBUTTONDOWN, MK_SHIFT | MK_LBUTTON, initial);
	send(WM_RBUTTONDOWN, MK_LBUTTON | MK_RBUTTON, initial);
	DrainMessages();
	Require(received.size() == 3 && received[0].message == WM_MOUSEMOVE &&
		received[1].message == WM_LBUTTONDOWN && received[2].message == WM_RBUTTONDOWN,
		"source-point preparation motion precedes the two distinct button downs");
	RequireEvent(child, WM_MOUSEMOVE, MK_SHIFT, { 40, 50 }, "pre-motion uses the pre-button state");
	RequireEvent(child, WM_LBUTTONDOWN, MK_SHIFT | MK_LBUTTON, { 40, 50 }, "first down lands in the exact child");
	RequireEvent(child, WM_RBUTTONDOWN, MK_LBUTTON | MK_RBUTTON, { 40, 50 }, "second down retains left-button state");

	constexpr UINT ResizeFlags = SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER;
	Require(SetWindowPos(source, nullptr, 0, 0, 500, 360, ResizeFlags | SWP_NOMOVE) &&
		SetWindowPos(child, nullptr, 120, 80, 150, 160, ResizeFlags), "resize only the owned source and child");
	viewport = { 150, 90, 1050, 690 };
	crop = { sourceOrigin.x + 30, sourceOrigin.y + 20, sourceOrigin.x + 450, sourceOrigin.y + 300 };
	DrainMessages();
	received.clear();
	const POINT middle{ 600, 390 };
	const POINT rightBar{ 1100, 390 };
	send(WM_MOUSEMOVE, MK_LBUTTON | MK_RBUTTON, middle);
	send(WM_MOUSEMOVE, MK_LBUTTON | MK_RBUTTON, rightBar);
	send(WM_RBUTTONUP, MK_LBUTTON, rightBar);
	send(WM_LBUTTONUP, 0, rightBar);
	DrainMessages();
	Require(received.size() == 4 && received[0].message == WM_MOUSEMOVE && received[1].message == WM_MOUSEMOVE &&
		received[2].message == WM_RBUTTONUP && received[3].message == WM_LBUTTONUP,
		"resize preserves held gesture and both releases without duplicate motion");
	RequireEvent(child, WM_MOUSEMOVE, MK_LBUTTON | MK_RBUTTON, { 120, 80 }, "held move uses the updated child coordinates");
	RequireEvent(child, WM_MOUSEMOVE, MK_LBUTTON | MK_RBUTTON, { 329, 80 }, "drag in the right bar clamps to crop edge");
	RequireEvent(child, WM_RBUTTONUP, MK_LBUTTON, { 329, 80 }, "right up at the edge leaves the left button held");
	RequireEvent(child, WM_LBUTTONUP, 0, { 329, 80 }, "left up finishes the clamped gesture");

	received.clear();
	send(WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, -120), middle);
	DrainMessages();
	Require(received.size() == 2 && received[0].message == WM_MOUSEMOVE && received[1].message == WM_MOUSEWHEEL,
		"remote wheel enters through one move and one wheel event");
	RequireEvent(child, WM_MOUSEMOVE, MK_CONTROL, { 120, 80 }, "wheel preparation uses new child client coordinates");
	RequireEvent(child, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, -120), { sourceOrigin.x + 240, sourceOrigin.y + 160 },
		"remote wheel retains the signed screen coordinates and modifiers");
	POINT after{};
	Require((!haveCursor || (GetPhysicalCursorPos(&after) && SamePoint(after, cursor))) &&
		GetCapture() == capture && GetForegroundWindow() == foreground && GetFocus() == focus,
		"source-point routing keeps keyboard focus, native capture and physical cursor unchanged");
	input.Cancel(nullptr);
	DrainMessages();
	DestroyWindow(child);
	DestroyWindow(source);
	std::puts("PASS: remote source points, letterbox, two-button resize, wheel and native focus/capture invariance");
}

void TestDisabledInputAncestry() {
	const HINSTANCE instance = GetModuleHandleW(nullptr);
	const POINT origin{ GetSystemMetrics(SM_XVIRTUALSCREEN) - 1500, GetSystemMetrics(SM_YVIRTUALSCREEN) + 80 };
	const HWND source = CreateTestWindow(instance, WS_POPUP, nullptr, origin, { 400, 300 });
	const HWND container = CreateTestWindow(instance, WS_CHILD, source, { 70, 80 }, { 180, 130 });
	const HWND child = CreateTestWindow(instance, WS_CHILD, container, { 20, 20 }, { 120, 80 });
	const HWND preview = CreateTestWindow(instance, WS_POPUP, nullptr, { origin.x - 500, origin.y }, { 400, 300 });
	const HWND modal = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"VnScalerInputSelfTest",
		L"Original owned modal fixture", WS_POPUP, origin.x + 420, origin.y, 170, 130, source, nullptr, instance, nullptr);
	Require(modal && GetWindow(modal, GW_OWNER) == source, "the fixture modal is owned by the selected source");
	const RECT sourceRect{ origin.x, origin.y, origin.x + 400, origin.y + 300 };
	const RECT viewport{ origin.x - 500, origin.y, origin.x - 100, origin.y + 300 };
	const RECT video{ 0, 0, 400, 300 };
	const POINT point{ 125, 120 };
	const POINT expected{ 35, 20 };
	const HWND foreground = GetForegroundWindow();
	const HWND focus = GetFocus();
	const HWND capture = GetCapture();
	POINT cursor{};
	const bool haveCursor = GetPhysicalCursorPos(&cursor) != FALSE;
	for (const bool remote : { false, true }) {
		for (const HWND disabled : { source, container }) {
			Magpie::StreamingInput input;
			const auto send = [&](UINT message, WPARAM flags) {
				const bool consumed = remote
					? input.HandleSourcePoint(source, video, sourceRect, message, flags, point)
					: input.HandleMessage(preview, source, viewport, sourceRect, message, flags, MAKELPARAM(point.x, point.y));
				Require(consumed, "bounded modal fixture mouse message is consumed");
			};
			DrainMessages();
			received.clear();
			send(WM_LBUTTONDOWN, MK_LBUTTON);
			DrainMessages();
			RequireEvent(child, WM_LBUTTONDOWN, MK_LBUTTON, expected, "original press reached the deepest owned child");

			if (disabled == source) {
				ShowWindow(modal, SW_SHOWNOACTIVATE);
			}
			EnableWindow(disabled, FALSE);
			Require(!IsWindowEnabled(disabled), "disable the exact source ancestor");
			DrainMessages();
			received.clear();
			if (!remote && disabled == source) {
				input.Cancel(preview);
			} else {
				send(WM_LBUTTONUP, 0);
			}
			DrainMessages();
			Require(std::ranges::all_of(received, [](const auto& event) {
				return event.message == WM_CANCELMODE || event.message == WM_MOUSELEAVE;
			}), "a disabled source ancestry never receives an operational release");
			if (IsWindowEnabled(child)) {
				RequireEvent(child, WM_CANCELMODE, 0, {}, "send safe cancellation to the existing owned child");
			}

			EnableWindow(disabled, TRUE);
			ShowWindow(modal, SW_HIDE);
			DrainMessages();
			received.clear();
			send(WM_LBUTTONUP, 0);
			DrainMessages();
			Require(received.empty(), "a delayed release cannot finish the cancelled gesture after the modal closes");
			send(WM_LBUTTONDOWN, MK_LBUTTON);
			send(WM_LBUTTONUP, 0);
			DrainMessages();
			RequireEvent(child, WM_LBUTTONUP, 0, expected, "fresh clicks work after enabling the original ancestry");
		}
	}
	POINT after{};
	Require(GetForegroundWindow() == foreground && GetFocus() == focus && GetCapture() == capture &&
		(!haveCursor || (GetPhysicalCursorPos(&after) && SamePoint(after, cursor))),
		"modal probe leaves desktop input ownership unchanged");
	DestroyWindow(modal);
	DestroyWindow(preview);
	DestroyWindow(child);
	DestroyWindow(container);
	DestroyWindow(source);
	std::puts("PASS: modal-disabled root and intermediate child block operational releases in both pointer routes");
}

void TestLegacyDpiRouting() {
	const HINSTANCE instance = GetModuleHandleW(nullptr);
	const DPI_AWARENESS_CONTEXT previous = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_UNAWARE);
	Require(previous != nullptr, "switch fixture creation to DPI unaware");
	const HWND source = CreateTestWindow(instance, WS_POPUP, nullptr, { 25, 30 }, { 400, 300 });
	const HWND child = CreateTestWindow(instance, WS_CHILD, source, { 100, 100 }, { 100, 100 });

	const POINT childPoint{ 35, 22 };
	const POINT dragPoint{ 135, 22 };
	POINT childScreenIn{ childPoint.x, childPoint.y };
	POINT sourceScreenOut{ 100 + dragPoint.x, 100 + dragPoint.y };
	Require(ClientToScreen(child, &childScreenIn) && ClientToScreen(source, &sourceScreenOut),
		"derive logical screen coordinates in legacy fixture context");
	Require(SetThreadDpiAwarenessContext(previous) != nullptr, "restore per-monitor-aware context");
	Require(GetDpiForWindow(child) == 96, "target uses 96 DPI logical coordinates");

	POINT sourceStart{};
	RECT sourceClient{};
	Require(GetClientRect(source, &sourceClient), "read source geometry");
	POINT sourceEnd{ sourceClient.right, sourceClient.bottom };
	Require(ClientToScreen(source, &sourceStart) && ClientToScreen(source, &sourceEnd),
		"derive actual source bounds in renderer context");
	const RECT sourceRect{ sourceStart.x, sourceStart.y, sourceEnd.x, sourceEnd.y };

	const auto toPhysical = [](HWND hwnd, POINT point) {
		Require(LogicalToPhysicalPointForPerMonitorDPI(hwnd, &point) != FALSE,
			"fixture points convert to physical pixels using source convention");
		return point;
	};
	const POINT physicalIn = toPhysical(source, childScreenIn);
	const POINT physicalOut = toPhysical(source, sourceScreenOut);

	const RECT outputBounds{ -3800, 10, -2200, 1210 };
	const HWND preview = CreateTestWindow(instance, WS_POPUP, nullptr,
		{ outputBounds.left, outputBounds.top }, { 1600, 1200 });
	const RECT viewport = AspectFit({ sourceEnd.x - sourceStart.x, sourceEnd.y - sourceStart.y }, outputBounds);
	Magpie::StreamingInput input;
	const auto handle = [&](UINT message, WPARAM flags, POINT point) {
		auto output = MapPoint(point, sourceRect, viewport);
		Require(output.has_value(), "legacy fixture point lies on output");
		Require(ScreenToClient(preview, &*output) != FALSE, "convert to preview client coordinates");
		Require(input.HandleMessage(preview, source, viewport, sourceRect,
			message, flags, MAKELPARAM(output->x, output->y)), "legacy fixture message handled");
	};

	DrainMessages();
	received.clear();
	handle(WM_LBUTTONDOWN, MK_LBUTTON, physicalIn);
	handle(WM_MOUSEMOVE, MK_LBUTTON, physicalOut);
	handle(WM_LBUTTONUP, 0, physicalOut);
	const POINT wheelPoint = *MapPoint(physicalIn, sourceRect, viewport);
	Require(input.HandleMessage(preview, source, viewport, sourceRect, WM_MOUSEWHEEL,
		MAKEWPARAM(0, -120), MAKELPARAM(wheelPoint.x, wheelPoint.y)), "legacy wheel handled");
	DrainMessages();
	RequireEvent(child, WM_LBUTTONDOWN, MK_LBUTTON, childPoint, "legacy child coordinates in 96-DPI units");
	RequireEvent(child, WM_MOUSEMOVE, MK_LBUTTON, dragPoint, "legacy drag out of child remains mapped");
	RequireEvent(child, WM_LBUTTONUP, 0, dragPoint, "legacy drag releases target");
	RequireEvent(child, WM_MOUSEWHEEL, MAKEWPARAM(0, -120), childScreenIn, "legacy wheel virtualized once");
	input.Cancel(preview);
	DrainMessages();
	received.clear();

	const RECT video = AspectFit({ sourceEnd.x - sourceStart.x, sourceEnd.y - sourceStart.y }, { 24, 32, 1624, 1232 });
	Magpie::StreamingInput remote;
	const auto sendRemote = [&](UINT message, WPARAM flags, POINT destination) {
		const auto point = MapPoint(destination, sourceRect, video);
		Require(point && remote.HandleSourcePoint(source, video, sourceRect, message, flags, *point),
			"remote packet mapped to the DPI-unaware source");
	};
	sendRemote(WM_RBUTTONDOWN, MK_RBUTTON, physicalIn);
	sendRemote(WM_MOUSEMOVE, MK_RBUTTON, physicalOut);
	sendRemote(WM_RBUTTONUP, 0, physicalOut);
	sendRemote(WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, -120), physicalIn);
	DrainMessages();
	RequireEvent(child, WM_RBUTTONDOWN, MK_RBUTTON, childPoint, "remote down is virtualized to 96-DPI child coordinates");
	RequireEvent(child, WM_MOUSEMOVE, MK_RBUTTON, dragPoint, "remote drag stays with the legacy child");
	RequireEvent(child, WM_RBUTTONUP, 0, dragPoint, "remote release is virtualized exactly once");
	RequireEvent(child, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, -120), childScreenIn,
		"remote wheel uses the legacy signed screen coordinates");
	remote.Cancel(nullptr);
	DrainMessages();
	std::printf("PASS: local and source-point DPI virtualization (logical %ld×%ld, physical %ld×%ld)\n",
		400L, 300L, sourceEnd.x - sourceStart.x, sourceEnd.y - sourceStart.y);
	DestroyWindow(preview);
	DestroyWindow(source);
}
void TestReceiverVideoViewport() {
	// Stand-in for the receiving player's decoded 16:9 video fit into its
	// 4:3 window. Its own bars are independent of the scaler's outer bars.
	const HINSTANCE instance = GetModuleHandleW(nullptr);
	const RECT receiverDesktop{ -9000, 200, -8200, 800 };
	const RECT previewDesktop{ -8000, 0, -5440, 1440 };
	const RECT previewImage = AspectFit({ 800, 600 }, previewDesktop);
	const RECT receiverVideo{ 0, 75, 800, 525 };
	const HWND receiver = CreateTestWindow(
		instance, WS_POPUP, nullptr, { receiverDesktop.left, receiverDesktop.top }, { 800, 600 }
	);
	const HWND preview = CreateTestWindow(
		instance, WS_POPUP, nullptr, { previewDesktop.left, previewDesktop.top }, { 2560, 1440 }
	);
	Magpie::StreamingInput input;

	const auto click = [&](POINT desktop) {
		Require(ScreenToClient(preview, &desktop) != FALSE, "map sample to preview client pixels");
		const LPARAM position = MAKELPARAM(desktop.x, desktop.y);
		Require(input.HandleMessage(preview, receiver, previewImage, receiverDesktop,
			WM_LBUTTONDOWN, MK_LBUTTON, position), "receiver test consumed preview button down");
		Require(input.HandleMessage(preview, receiver, previewImage, receiverDesktop,
			WM_LBUTTONUP, 0, position), "receiver test consumed preview button up");
	};

	const auto toPreview = [&](POINT client) {
		const POINT desktop{ receiverDesktop.left + client.x, receiverDesktop.top + client.y };
		const auto result = MapPoint(desktop, receiverDesktop, previewImage);
		Require(result.has_value(), "receiver position in source bounds");
		return *result;
	};

	DrainMessages();
	received.clear();
	click(toPreview({ 160, 165 }));
	click(toPreview({ 400, 30 }));
	click({ previewImage.left - 1, 600 });
	click(toPreview({ 799, 524 }));
	DrainMessages();

	std::vector<POINT> absolutePackets;
	int receiverButtonDowns = 0;
	for (const Received& event : received) {
		if (event.hwnd != receiver || event.message != WM_LBUTTONDOWN) {
			continue;
		}
		++receiverButtonDowns;
		const POINT client{ GET_X_LPARAM(event.lParam), GET_Y_LPARAM(event.lParam) };
		if (PtInRect(&receiverVideo, client)) {
			absolutePackets.push_back({ client.x - receiverVideo.left, client.y - receiverVideo.top });
		}
	}
	Require(receiverButtonDowns == 3, "outer bars discarded before receiver");
	Require(absolutePackets.size() == 2, "receiver independently discards its own video bars");
	Require(SamePoint(absolutePackets[0], { 160, 90 }), "centered video-relative packet correct");
	Require(SamePoint(absolutePackets[1], { 799, 449 }), "last pixel in receiver stream reference rectangle");
	DestroyWindow(preview);
	DestroyWindow(receiver);
	std::puts("PASS: receiver-like nested letterboxes and video-relative absolute packets");
}
}

int wmain(int argc, wchar_t** argv) {
	const std::wstring_view argument = argc > 1 ? argv[1] : L"";
	if (argc == 2 && argument == L"--input-core") {
		TestInputCore();
		return 0;
	}
	if (argc == 2 && argument == L"--reparent-input-probe") {
		return TestReparentedInput() ? 0 : 1;
	}
	if (argc == 2 && (argument == L"--uipi-probe" || argument == L"--uipi-wgc-probe")) {
		return RunUipiProbe(argument == L"--uipi-wgc-probe");
	}
	if (argc == 4 && (argument == L"--uipi-sender" || argument == L"--uipi-wgc-sender")) {
		return RunUipiSender(argv[2], argv[3], argument == L"--uipi-wgc-sender");
	}
	if (argc == 13 && std::wstring_view(argv[1]) == L"--rpgmaker-mv-button") {
		return VerifyRpgMakerMvButtonOnly(argv + 2);
	}
	if (argc != 1) {
		return argc == 6 && std::wstring_view(argv[1]) == L"--axmol-button" ?
			VerifyAxmolButtonOnly(argv[2], argv[3], argv[4], argv[5]) : 2;
	}
	TestInputCore();
	TestGeometry();
	TestPlayerWindows();
	TestBlackBorderSuggestion();
	TestRouting();
	TestSourcePointRouting();
	TestDisabledInputAncestry();
	TestLegacyDpiRouting();
	TestMotionBeforeButtons();
	TestReceiverVideoViewport();
	TestOutputDisplayIdentity();
	return 0;
}
