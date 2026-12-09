#include "StreamingInput.h"

#include <windowsx.h>

#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <vector>

namespace {

constexpr auto ClassName = L"VNUpscalerMappedMotionTest";
constexpr RECT SourceBounds{ -13000, 100, -12600, 400 };
constexpr RECT PreviewBounds{ -12000, 600, -11200, 1200 };
constexpr POINT ChildOrigin{ 80, 60 };

struct Event {
	HWND target;
	UINT message;
	WPARAM flags;
	POINT point;
};

std::vector<Event> received;
HWND previewWindow = nullptr;

void Check(bool condition, const char* description) {
	if (!condition) {
		std::fprintf(stderr, "FAIL: %s (Win32 error %lu)\n", description, GetLastError());
		std::exit(1);
	}
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
	switch (message) {
	case WM_MOUSEMOVE:
	case WM_LBUTTONDOWN:
	case WM_LBUTTONUP:
	case WM_RBUTTONDOWN:
	case WM_RBUTTONUP:
	case WM_MOUSEWHEEL:
	case WM_MOUSEHWHEEL:
	case WM_MOUSELEAVE:
		if (window == previewWindow && message == WM_MOUSELEAVE) {
			return 0;
		}
		received.push_back({ window, message, wParam, { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) } });
		return 0;
	default:
		return DefWindowProcW(window, message, wParam, lParam);
	}
}

void Expect(std::initializer_list<Event> expected, const char* description) {
	MSG message{};
	while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
		DispatchMessageW(&message);
	}
	bool matches = received.size() == expected.size();
	auto actual = received.begin();
	for (const Event& event : expected) {
		if (!matches) {
			break;
		}
		matches = actual->target == event.target && actual->message == event.message && actual->flags == event.flags &&
			actual->point.x == event.point.x && actual->point.y == event.point.y;
		++actual;
	}
	if (!matches) {
		for (const Event& event : received) {
			std::fprintf(stderr, "  actual %p message=%#x flags=%llu point=(%ld,%ld)\n", event.target,
				event.message, static_cast<unsigned long long>(event.flags), event.point.x, event.point.y);
		}
	}
	Check(matches, description);
	received.clear();
}

POINT SourcePoint(POINT childPoint) {
	return { SourceBounds.left + ChildOrigin.x + childPoint.x, SourceBounds.top + ChildOrigin.y + childPoint.y };
}

}

void TestMotionBeforeButtons() {
	const auto previousDpi = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	Check(previousDpi != nullptr, "synthetic motion test uses physical coordinates");
	POINT cursorBefore{};
	Check(GetPhysicalCursorPos(&cursorBefore) != FALSE && GetAsyncKeyState(VK_LBUTTON) >= 0 &&
		GetAsyncKeyState(VK_RBUTTON) >= 0, "physical cursor is available and left/right buttons are released");
	const auto instance = GetModuleHandleW(nullptr);
	WNDCLASSW windowClass{};
	windowClass.lpfnWndProc = WindowProc;
	windowClass.hInstance = instance;
	windowClass.lpszClassName = ClassName;
	Check(RegisterClassW(&windowClass) != 0, "register scoped motion fixture");

	const auto source = CreateWindowExW(WS_EX_NOACTIVATE, ClassName, L"", WS_POPUP | WS_VISIBLE,
		SourceBounds.left, SourceBounds.top, 400, 300, nullptr, nullptr, instance, nullptr);
	const auto child = CreateWindowExW(0, ClassName, L"", WS_CHILD | WS_VISIBLE,
		ChildOrigin.x, ChildOrigin.y, 150, 130, source, nullptr, instance, nullptr);
	const auto preview = CreateWindowExW(WS_EX_NOACTIVATE, ClassName, L"", WS_POPUP | WS_VISIBLE,
		PreviewBounds.left, PreviewBounds.top, 800, 600, nullptr, nullptr, instance, nullptr);
	Check(source && child && preview, "create offscreen no-activate source and preview");
	previewWindow = preview;
	Expect({}, "fixture startup has no routed mouse events");
	Magpie::StreamingInput input;
	const auto send = [&](UINT event, WPARAM flags, POINT target) {
		auto point = Magpie::StreamingGeometry::MapPoint(SourcePoint(target), SourceBounds, PreviewBounds);
		Check(point.has_value(), "fixture target maps to the preview");
		if (event != WM_MOUSEWHEEL && event != WM_MOUSEHWHEEL) {
			Check(ScreenToClient(preview, &*point) != FALSE, "use preview client position for non-wheel input");
		}
		Check(input.HandleMessage(preview, source, PreviewBounds, SourceBounds,
			event, flags, MAKELPARAM(point->x, point->y)), "route accepts test mouse input");
	};
	const POINT first{ 20, 22 };
	const POINT second{ 70, 68 };

	send(WM_LBUTTONDOWN, MK_LBUTTON | MK_SHIFT, first);
	send(WM_LBUTTONUP, MK_SHIFT, first);
	Expect({ { child, WM_MOUSEMOVE, MK_SHIFT, first }, { child, WM_LBUTTONDOWN, MK_SHIFT | MK_LBUTTON, first },
		{ child, WM_LBUTTONUP, MK_SHIFT, first } }, "first button prepositions target without claiming a held button");

	send(WM_MOUSEMOVE, 0, first);
	send(WM_MOUSEWHEEL, MAKEWPARAM(0, -120), first);
	send(WM_MOUSEHWHEEL, MAKEWPARAM(MK_CONTROL, 60), second);
	Expect({ { child, WM_MOUSEMOVE, 0, first }, { child, WM_MOUSEWHEEL, MAKEWPARAM(0, -120), SourcePoint(first) },
		{ child, WM_MOUSEMOVE, MK_CONTROL, second }, { child, WM_MOUSEHWHEEL, MAKEWPARAM(MK_CONTROL, 60), SourcePoint(second) } },
		"same-point wheel avoids duplicate motion and changed wheel keeps distinct client/screen coordinates");

	send(WM_LBUTTONDOWN, MK_LBUTTON, second);
	send(WM_RBUTTONDOWN, MK_LBUTTON | MK_RBUTTON, first);
	send(WM_RBUTTONUP, MK_LBUTTON, second);
	send(WM_LBUTTONUP, 0, second);
	Expect({ { child, WM_LBUTTONDOWN, MK_LBUTTON, second }, { child, WM_MOUSEMOVE, MK_LBUTTON, first },
		{ child, WM_RBUTTONDOWN, MK_LBUTTON | MK_RBUTTON, first }, { child, WM_MOUSEMOVE, MK_LBUTTON | MK_RBUTTON, second },
		{ child, WM_RBUTTONUP, MK_LBUTTON, second }, { child, WM_LBUTTONUP, 0, second } },
		"pre-button motion keeps the previously held buttons and tracks the captured child until the last release");
	input.Cancel(preview);
	Expect({ { child, WM_MOUSELEAVE, 0, {} } }, "route cancellation clears hover state");
	send(WM_LBUTTONDOWN, MK_LBUTTON, second);
	send(WM_LBUTTONUP, 0, second);
	Expect({ { child, WM_MOUSEMOVE, 0, second }, { child, WM_LBUTTONDOWN, MK_LBUTTON, second },
		{ child, WM_LBUTTONUP, 0, second } }, "the first action after cancellation repositions cached-cursor engines");

	POINT cursorAfter{};
	Check(input.LastDispatchError() == ERROR_SUCCESS && GetCapture() == nullptr &&
		GetPhysicalCursorPos(&cursorAfter) != FALSE && cursorBefore.x == cursorAfter.x && cursorBefore.y == cursorAfter.y,
		"routing did not leave capture active or move the system cursor");
	DestroyWindow(preview);
	previewWindow = nullptr;
	DestroyWindow(source);
	UnregisterClassW(ClassName, instance);
	SetThreadDpiAwarenessContext(previousDpi);
	std::puts("PASS: mapped pre-motion, exact event order, wheel coordinates, and captured button flags");
}
