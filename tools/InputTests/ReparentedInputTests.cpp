#include "StreamingInput.h"

#include <windowsx.h>
#include <array>
#include <cstdio>
#include <optional>

namespace {

constexpr auto WindowClass = L"VnUpscalerOriginalReparentInputFixture";
constexpr LONG Width = 256;
constexpr LONG Height = 192;
constexpr LPARAM Click = MAKELPARAM(42, 48);
constexpr LPARAM Drag = MAKELPARAM(46, 52);
constexpr LPARAM FreshClick = MAKELPARAM(240, 160);

struct Events {
	std::array<UINT, 24> messages{};
	std::array<WPARAM, 24> flags{};
	size_t count = 0;

	void Append(UINT message, WPARAM wParam) noexcept {
		if (count < messages.size()) {
			messages[count] = message;
			flags[count++] = wParam;
		}
	}
};

LRESULT CALLBACK Record(HWND window, UINT message, WPARAM wParam, LPARAM lParam) noexcept {
	if (message == WM_MOUSEMOVE || message == WM_LBUTTONDOWN || message == WM_LBUTTONUP ||
		message == WM_RBUTTONDOWN || message == WM_RBUTTONUP ||
		message == WM_MOUSELEAVE || message == WM_CANCELMODE) {
		if (const auto events = reinterpret_cast<Events*>(GetWindowLongPtrW(window, GWLP_USERDATA))) {
			events->Append(message, wParam);
		}
		return 0;
	}
	return DefWindowProcW(window, message, wParam, lParam);
}

void Drain(HWND window) noexcept {
	MSG message{};
	while (PeekMessageW(&message, window, 0, 0, PM_REMOVE)) {
		DispatchMessageW(&message);
	}
}

class ScopedWindow {
public:
	ScopedWindow(RECT rect, HWND parent = nullptr) noexcept
		: handle(CreateWindowExW(parent ? 0 : WS_EX_NOACTIVATE, WindowClass, L"", WS_VISIBLE | (parent ? WS_CHILD : WS_POPUP),
			rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
			parent, nullptr, GetModuleHandleW(nullptr), nullptr)) {}
	~ScopedWindow() {
		if (handle) {
			DestroyWindow(handle);
		}
	}
	ScopedWindow(const ScopedWindow&) = delete;
	ScopedWindow& operator=(const ScopedWindow&) = delete;

	const HWND handle;
};

bool Reparent(HWND child, HWND from, HWND to, Events& events) noexcept {
	Drain(child);
	if (SetParent(child, to) != from || GetParent(child) != to ||
		GetAncestor(child, GA_ROOT) != GetAncestor(to, GA_ROOT) || !IsWindowVisible(child)) {
		return false;
	}
	Drain(child);
	events.count = 0;
	return true;
}

bool InitialPress(Magpie::StreamingInput& route, HWND preview, HWND root, HWND child, RECT viewport, RECT source, Events& events) noexcept {
	events.count = 0;
	const bool consumed = route.HandleMessage(preview, root, viewport, source, WM_LBUTTONDOWN, MK_LBUTTON, Click);
	Drain(child);
	return consumed && events.count == 2 && events.messages[0] == WM_MOUSEMOVE && events.messages[1] == WM_LBUTTONDOWN;
}

void PrintEvents(const char* stage, const Events& events) {
	std::printf("%s (%zu events)", stage, events.count);
	for (size_t i = 0; i < events.count; ++i) {
		std::printf(" 0x%04x/0x%llx", events.messages[i], static_cast<unsigned long long>(events.flags[i]));
	}
	std::puts("");
}

struct KeyboardFocus {
	HWND active;
	HWND focused;
	bool operator==(const KeyboardFocus&) const = default;
};

std::optional<KeyboardFocus> ReadKeyboardFocus(HWND foreground) noexcept {
	const DWORD thread = GetWindowThreadProcessId(foreground, nullptr);
	GUITHREADINFO info = { sizeof(info) };
	if (!thread || GetForegroundWindow() != foreground || !GetGUIThreadInfo(thread, &info) ||
		!info.hwndActive || !info.hwndFocus || GetForegroundWindow() != foreground) {
		return std::nullopt;
	}
	return KeyboardFocus{ info.hwndActive, info.hwndFocus };
}

}

bool TestReparentedInput() {
	const auto oldDpi = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	const HWND foreground = GetForegroundWindow();
	POINT before{};
	if (!oldDpi || !foreground || !GetPhysicalCursorPos(&before) ||
		GetAsyncKeyState(VK_LBUTTON) < 0 || GetAsyncKeyState(VK_RBUTTON) < 0) {
		std::fputs("Could not reserve the original nonactivating window test conditions.\n", stderr);
		return false;
	}
	const auto initialFocus = ReadKeyboardFocus(foreground);
	size_t matchingFocusSamples = 0;
	size_t changedFocusSamples = 0;
	size_t missingFocusSamples = 0;
	const auto sampleFocus = [&] {
		const auto focus = ReadKeyboardFocus(foreground);
		if (!initialFocus || !focus) {
			++missingFocusSamples;
		} else if (focus == initialFocus) {
			++matchingFocusSamples;
		} else {
			++changedFocusSamples;
		}
	};
	WNDCLASSW cls{};
	cls.hInstance = GetModuleHandleW(nullptr);
	cls.lpfnWndProc = Record;
	cls.lpszClassName = WindowClass;
	if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
		return false;
	}
	const LONG left = GetSystemMetrics(SM_XVIRTUALSCREEN) - 1300;
	const LONG top = GetSystemMetrics(SM_YVIRTUALSCREEN) + 30;
	const RECT source{ left, top, left + Width, top + Height };
	const RECT viewport{ left - 400, top, left - 400 + Width, top + Height };
	Events events;
	Events rootEvents;
	const ScopedWindow root(source);
	const ScopedWindow differentRoot(source);
	const ScopedWindow preview(viewport);
	const ScopedWindow child({ 12, 12, 168, 122 }, root.handle);
	if (!root.handle || !differentRoot.handle || !preview.handle || !child.handle) {
		return false;
	}
	SetWindowLongPtrW(child.handle, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&events));
	SetWindowLongPtrW(root.handle, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&rootEvents));
	const auto moveChild = [&](HWND from, HWND to) { return Reparent(child.handle, from, to, events); };
	const auto press = [&](Magpie::StreamingInput& route) {
		return InitialPress(route, preview.handle, root.handle, child.handle, viewport, source, events);
	};
	Magpie::StreamingInput drag;
	if (!press(drag) || !moveChild(root.handle, differentRoot.handle)) {
		return false;
	}
	rootEvents.count = 0;
	const bool consumed = drag.HandleMessage(preview.handle, root.handle, viewport, source, WM_MOUSEMOVE, MK_LBUTTON, Drag) &&
		drag.HandleMessage(preview.handle, root.handle, viewport, source, WM_LBUTTONUP, 0, Click);
	Drain(child.handle);
	Drain(root.handle);
	PrintEvents("Held mouse after moving the original child under a different root", events);
	const bool cleanDrag = consumed && !events.count && rootEvents.count == 1 && rootEvents.messages[0] == WM_MOUSEMOVE;
	sampleFocus();
	drag.Cancel(preview.handle);

	Magpie::StreamingInput cancel;
	if (!moveChild(differentRoot.handle, root.handle) || !press(cancel) ||
		!moveChild(root.handle, differentRoot.handle)) {
		return false;
	}
	cancel.Cancel(preview.handle);
	Drain(child.handle);
	PrintEvents("Cancellation after changing the original child's root", events);
	const bool cleanCancel = !events.count;
	sampleFocus();

	Magpie::StreamingInput hover;
	if (!moveChild(differentRoot.handle, root.handle) ||
		!hover.HandleMessage(preview.handle, root.handle, viewport, source, WM_MOUSEMOVE, 0, Click)) {
		return false;
	}
	Drain(child.handle);
	if (events.count != 1 || events.messages[0] != WM_MOUSEMOVE ||
		!moveChild(root.handle, differentRoot.handle)) {
		return false;
	}
	hover.Cancel(preview.handle);
	Drain(child.handle);
	PrintEvents("Hover cleanup after changing the original child's root", events);
	const bool cleanHover = !events.count;
	sampleFocus();

	Magpie::StreamingInput stillWithinSource;
	if (!moveChild(differentRoot.handle, root.handle) || !press(stillWithinSource)) {
		return false;
	}
	bool normalDrag = false;
	{
		const ScopedWindow nestedParent({ 0, 0, 230, 180 }, root.handle);
		if (!nestedParent.handle || !moveChild(root.handle, nestedParent.handle)) {
			return false;
		}
		const bool nestedConsumed =
			stillWithinSource.HandleMessage(preview.handle, root.handle, viewport, source, WM_MOUSEMOVE, MK_LBUTTON, Drag) &&
			stillWithinSource.HandleMessage(preview.handle, root.handle, viewport, source, WM_LBUTTONUP, 0, Drag);
		Drain(child.handle);
		PrintEvents("Held mouse after moving the original child within the selected root", events);
		normalDrag = nestedConsumed && events.count == 2 && events.messages[0] == WM_MOUSEMOVE &&
			events.messages[1] == WM_LBUTTONUP;
		sampleFocus();
		stillWithinSource.Cancel(preview.handle);
		if (!moveChild(nestedParent.handle, root.handle)) {
			return false;
		}
	}

	Magpie::StreamingInput pair;
	if (!press(pair)) {
		return false;
	}
	events.count = 0;
	if (!pair.HandleMessage(preview.handle, root.handle, viewport, source, WM_RBUTTONDOWN, MK_LBUTTON | MK_RBUTTON, Click)) {
		return false;
	}
	Drain(child.handle);
	if (events.count != 1 || events.messages[0] != WM_RBUTTONDOWN || events.flags[0] != (MK_LBUTTON | MK_RBUTTON) ||
		!moveChild(root.handle, differentRoot.handle)) {
		return false;
	}
	Drain(root.handle);
	rootEvents.count = 0;
	const bool lateReleases =
		pair.HandleMessage(preview.handle, root.handle, viewport, source, WM_RBUTTONUP, MK_LBUTTON, Click) &&
		pair.HandleMessage(preview.handle, root.handle, viewport, source, WM_LBUTTONUP, 0, Click);
	Drain(child.handle);
	Drain(root.handle);
	PrintEvents("Late left and right release after the original child leaves the selected root", events);
	const bool noLateInput = lateReleases && !events.count && !rootEvents.count;
	sampleFocus();
	const bool fresh =
		pair.HandleMessage(preview.handle, root.handle, viewport, source, WM_RBUTTONDOWN, MK_RBUTTON, FreshClick) &&
		pair.HandleMessage(preview.handle, root.handle, viewport, source, WM_RBUTTONUP, 0, FreshClick);
	Drain(root.handle);
	PrintEvents("Fresh right click on the selected root after the stale pair was cancelled", rootEvents);
	const bool freshPair = fresh && rootEvents.count == 3 && rootEvents.messages[0] == WM_MOUSEMOVE &&
		rootEvents.messages[1] == WM_RBUTTONDOWN && rootEvents.messages[2] == WM_RBUTTONUP &&
		rootEvents.flags[0] == 0 && rootEvents.flags[1] == MK_RBUTTON && rootEvents.flags[2] == 0;
	pair.Cancel(preview.handle);
	sampleFocus();
	std::printf("Foreground keyboard-focus snapshots: unchanged=%zu changed=%zu unavailable=%zu\n",
		matchingFocusSamples, changedFocusSamples, missingFocusSamples);

	POINT after{};
	return cleanDrag && cleanCancel && cleanHover && normalDrag && noLateInput && freshPair && !changedFocusSamples &&
		foreground == GetForegroundWindow() &&
		GetPhysicalCursorPos(&after) && before.x == after.x && before.y == after.y && GetCapture() == nullptr;
}
