#if !defined(MAGPIE_STREAMING_INPUT_STANDALONE)
#include "pch.h"
#endif
#include "StreamingInput.h"

#include <windowsx.h>
#include <algorithm>
#include <cstdint>
#include <limits>

namespace Magpie {
namespace {

using Wide = std::int64_t;

constexpr Wide Extent(LONG low, LONG high) noexcept {
	return Wide(high) - low;
}

constexpr bool IsValidRect(RECT rect) noexcept {
	constexpr Wide maxExtent = (std::numeric_limits<LONG>::max)();
	const Wide width = Extent(rect.left, rect.right);
	const Wide height = Extent(rect.top, rect.bottom);
	return width > 0 && height > 0 && width <= maxExtent && height <= maxExtent;
}

constexpr LONG ScaleAxis(LONG coordinate, LONG fromStart, LONG fromEnd, LONG toStart, LONG toEnd) noexcept {
	const Wide fromSpan = Extent(fromStart, fromEnd) - 1;
	const Wide toSpan = Extent(toStart, toEnd) - 1;
	if (fromSpan == 0) {
		return toStart + LONG(toSpan / 2);
	}

	const Wide offset = Wide(coordinate) - fromStart;
	return toStart + LONG((offset * toSpan + fromSpan / 2) / fromSpan);
}

struct MouseButton {
	UINT down;
	UINT up;
	UINT doubleClick;
	WPARAM flag;
	int virtualKey;
	WORD xButton = 0;
};

constexpr MouseButton buttons[] = {
	{ WM_LBUTTONDOWN, WM_LBUTTONUP, WM_LBUTTONDBLCLK, MK_LBUTTON, VK_LBUTTON },
	{ WM_RBUTTONDOWN, WM_RBUTTONUP, WM_RBUTTONDBLCLK, MK_RBUTTON, VK_RBUTTON },
	{ WM_MBUTTONDOWN, WM_MBUTTONUP, WM_MBUTTONDBLCLK, MK_MBUTTON, VK_MBUTTON },
	{ WM_XBUTTONDOWN, WM_XBUTTONUP, WM_XBUTTONDBLCLK, MK_XBUTTON1, VK_XBUTTON1, XBUTTON1 },
	{ WM_XBUTTONDOWN, WM_XBUTTONUP, WM_XBUTTONDBLCLK, MK_XBUTTON2, VK_XBUTTON2, XBUTTON2 }
};

bool IsHardwareButtonDown(int key) noexcept {
	if ((key == VK_LBUTTON || key == VK_RBUTTON) && GetSystemMetrics(SM_SWAPBUTTON)) {
		key = key == VK_LBUTTON ? VK_RBUTTON : VK_LBUTTON;
	}
	return GetAsyncKeyState(key) < 0;
}

bool TranslatePoint(HWND from, HWND to, POINT& point) noexcept {
	SetLastError(ERROR_SUCCESS);
	return MapWindowPoints(from, to, &point, 1) != 0 || GetLastError() == ERROR_SUCCESS;
}

bool IsUsableTarget(HWND hwnd) noexcept {
	return hwnd != nullptr && IsWindow(hwnd) && IsWindowVisible(hwnd) && IsWindowEnabled(hwnd);
}

bool BelongsToSource(HWND source, HWND target) noexcept {
	return source && target && (source == target || IsChild(source, target));
}

bool EnabledSourcePath(HWND source, HWND target) noexcept {
	for (HWND ancestor = target; ancestor; ancestor = GetAncestor(ancestor, GA_PARENT)) {
		if (!IsWindowEnabled(ancestor)) {
			return false;
		}
		if (ancestor == source) {
			return true;
		}
	}
	return false;
}

}

HWND StreamingInput::ClientTargetAt(HWND source, POINT screen) noexcept {
	HWND target = source;
	while (target) {
		POINT local = screen;
		RECT client{};
		if (!TranslatePoint(nullptr, target, local) || !GetClientRect(target, &client)
			|| !PtInRect(&client, local)) {
			return nullptr;
		}

		HWND child = ChildWindowFromPointEx(
			target, local, CWP_SKIPDISABLED | CWP_SKIPINVISIBLE | CWP_SKIPTRANSPARENT
		);
		if (!child || child == target) {
			return target;
		}

		// Child hit-testing also includes non-client parts such as scroll bars.
		// Keep those hits in the parent: the route below transports client messages.
		POINT childLocal = screen;
		if (!TranslatePoint(nullptr, child, childLocal) || !GetClientRect(child, &client)
			|| !PtInRect(&client, childLocal)) {
			return target;
		}
		target = child;
	}
	return nullptr;
}

namespace {
std::optional<LPARAM> EncodePoint(POINT point) noexcept {
	constexpr LONG low = (std::numeric_limits<SHORT>::min)();
	constexpr LONG high = (std::numeric_limits<SHORT>::max)();
	if (point.x < low || point.x > high || point.y < low || point.y > high) {
		return std::nullopt;
	}
	return MAKELPARAM(static_cast<SHORT>(point.x), static_cast<SHORT>(point.y));
}

std::optional<LPARAM> MousePosition(HWND target, POINT screen, bool wheel) noexcept {
	// WM_* mouse payloads use the sender's DPI context when posted. Windows
	// virtualizes them for the receiving HWND, including DPI-unaware children.
	if (!wheel && !TranslatePoint(nullptr, target, screen)) {
		return std::nullopt;
	}
	return EncodePoint(screen);
}

}

RECT StreamingGeometry::AspectFit(SIZE source, RECT bounds) noexcept {
	if (source.cx <= 0 || source.cy <= 0 || !IsValidRect(bounds)) {
		return {};
	}

	const Wide width = Extent(bounds.left, bounds.right);
	const Wide height = Extent(bounds.top, bounds.bottom);
	Wide fittedWidth = width;
	Wide fittedHeight = height;
	if (width * source.cy > height * source.cx) {
		fittedWidth = (std::max)(Wide{ 1 }, (height * source.cx + source.cy / 2) / source.cy);
	} else {
		fittedHeight = (std::max)(Wide{ 1 }, (width * source.cy + source.cx / 2) / source.cx);
	}

	const LONG left = bounds.left + LONG((width - fittedWidth) / 2);
	const LONG top = bounds.top + LONG((height - fittedHeight) / 2);
	return { left, top, left + LONG(fittedWidth), top + LONG(fittedHeight) };
}

std::optional<POINT> StreamingGeometry::MapPoint(POINT point, RECT from, RECT to, bool clamp) noexcept {
	if (!IsValidRect(from) || !IsValidRect(to)) {
		return std::nullopt;
	}
	if (clamp) {
		point.x = std::clamp(point.x, from.left, from.right - 1);
		point.y = std::clamp(point.y, from.top, from.bottom - 1);
	} else if (!PtInRect(&from, point)) {
		return std::nullopt;
	}

	return POINT{
		ScaleAxis(point.x, from.left, from.right, to.left, to.right),
		ScaleAxis(point.y, from.top, from.bottom, to.top, to.bottom)
	};
}

bool StreamingInput::HandleMessage(
	HWND preview, HWND source, RECT viewportScreen, RECT sourceScreen,
	UINT message, WPARAM wParam, LPARAM lParam
) noexcept {
	const bool wheel = message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL;
	if (message == WM_MOUSELEAVE) {
		_trackingLeave = false;
		if (GetCapture() != preview) {
			Cancel(preview);
		} else if (!_gestureTarget) {
			_LeaveTarget();
		}
		return true;
	}
	POINT point{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
	const auto translated = wheel || TranslatePoint(preview, nullptr, point) ? std::optional{point} : std::nullopt;
	return _RoutePoint(preview, source, viewportScreen, sourceScreen, message, wParam, translated);
}

bool StreamingInput::HandleSourcePoint(HWND source, RECT viewport, RECT sourceScreen,
	UINT message, WPARAM wParam, POINT point) noexcept {
	if (message == WM_MOUSELEAVE) {
		Cancel(nullptr);
		return true;
	}
	return _RoutePoint(nullptr, source, viewport, sourceScreen, message, wParam, point);
}

bool StreamingInput::_RoutePoint(HWND preview, HWND source, RECT viewport, RECT sourceScreen,
	UINT message, WPARAM wParam, std::optional<POINT> point) noexcept {
	const bool wheel = message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL;
	const MouseButton* button = nullptr;
	for (const MouseButton& candidate : buttons) {
		if ((message == candidate.down || message == candidate.up || message == candidate.doubleClick) &&
			(!candidate.xButton || GET_XBUTTON_WPARAM(wParam) == candidate.xButton)) {
			button = &candidate;
			break;
		}
	}
	if (!wheel && message != WM_MOUSEMOVE && !button) {
		return false;
	}

	if (preview == source || !IsUsableTarget(source) || IsIconic(source)) {
		Cancel(preview);
		return true;
	}

	if (_gestureTarget && (_gestureSource != source || !EnabledSourcePath(source, _gestureTarget) ||
		!IsUsableTarget(_gestureTarget))) {
		Cancel(preview);
	}

	// A non-activating preview can miss the release when a drag leaves its
	// window. Recover as soon as the next real move reports released buttons.
	if (message == WM_MOUSEMOVE && (_pressed & ~wParam)) {
		Cancel(preview);
	}
	if (preview && message == WM_MOUSEMOVE && !_trackingLeave) {
		TRACKMOUSEEVENT event = { sizeof(event), TME_LEAVE, preview, 0 };
		_trackingLeave = TrackMouseEvent(&event) != FALSE;
	}

	if (!point) {
		return true;
	}
	const auto mapped = StreamingGeometry::MapPoint(*point, viewport, sourceScreen, _gestureTarget && !wheel);
	if (!mapped) {
		if (_gestureTarget && !wheel) {
			Cancel(preview);
		} else {
			_LeaveTarget();
		}
		return true;
	}

	const bool buttonDown = button && message != button->up;
	if (button && !buttonDown && (_pressed & button->flag) == 0) {
		return true;
	}

	HWND target = _gestureTarget ? _gestureTarget : ClientTargetAt(source, *mapped);
	if (!IsUsableTarget(target)) {
		_LeaveTarget();
		return true;
	}

	const auto position = MousePosition(target, *mapped, wheel);
	if (!position) {
		if (button && !buttonDown) {
			Cancel(preview);
		}
		return true;
	}

	constexpr WPARAM modifiers = MK_SHIFT | MK_CONTROL;
	_lastModifiers = wParam & modifiers;
	WPARAM activeButtons = _pressed;
	if (button) {
		if (buttonDown) {
			if (activeButtons & button->flag) {
				return true;
			}
			activeButtons |= button->flag;
			if (message == button->doubleClick && !(GetClassLongPtrW(target, GCL_STYLE) & CS_DBLCLKS)) {
				message = button->down;
			}
		} else {
			activeButtons &= ~button->flag;
		}
	}

	const WPARAM mouseData = wheel ? wParam & 0xffff0000u : (button ? WPARAM(button->xButton) << 16 : 0);
	if (_hoverSource != source || _hoverTarget != target) {
		_LeaveTarget();
	}
	bool posted;
	if (message == WM_MOUSEMOVE) {
		posted = _PostMove(source, target, _lastModifiers | activeButtons, *position);
	} else {
		// Some engines use their last motion position for buttons and wheels.
		// Wheel packets themselves still carry screen coordinates.
		const auto clientPosition = wheel ? MousePosition(target, *mapped, false) : position;
		const bool needsMotion = clientPosition && (_hoverTarget != target || _hoverPosition != *clientPosition);
		posted = (!needsMotion || _PostMove(source, target, _lastModifiers | _pressed, *clientPosition)) &&
			_Post(source, target, message, mouseData | _lastModifiers | activeButtons, *position);
	}
	if (!posted) {
		if (button && !buttonDown) {
			Cancel(preview);
		}
		return true;
	}

	if (button) {
		const bool firstDown = !_gestureTarget && buttonDown;
		_pressed = activeButtons;
		if (firstDown) {
			_gestureSource = source;
			_gestureTarget = target;
			// A posted button message need not represent a current system
			// button press. In that case SetCapture can generate a native
			// move with no held keys, prematurely canceling the gesture.
			if (preview && IsHardwareButtonDown(button->virtualKey)) {
				SetCapture(preview);
			}
		} else if (!_pressed) {
			_gestureSource = nullptr;
			_gestureTarget = nullptr;
			if (preview && GetCapture() == preview) {
				ReleaseCapture();
			}
		}
	}
	if (_gestureTarget && !wheel) {
		_lastGesturePosition = *position;
	}
	return true;
}

void StreamingInput::Cancel(HWND preview) noexcept {
	const HWND source = _gestureSource;
	const HWND target = _gestureTarget;
	WPARAM pressed = _pressed;
	_gestureSource = nullptr;
	_gestureTarget = nullptr;
	_pressed = 0;
	if (BelongsToSource(source, target) && IsUsableTarget(target)) {
		_Post(source, target, WM_CANCELMODE, 0, 0);
		for (const MouseButton& button : buttons) {
			if (pressed & button.flag) {
				pressed &= ~button.flag;
				_Post(source, target, button.up, MAKEWPARAM(_lastModifiers | pressed, button.xButton), _lastGesturePosition);
			}
		}
	}

	_LeaveTarget();
	if (_trackingLeave && IsWindow(preview)) {
		TRACKMOUSEEVENT event = { sizeof(event), TME_LEAVE | TME_CANCEL, preview, 0 };
		TrackMouseEvent(&event);
	}
	_trackingLeave = false;
	if (preview && GetCapture() == preview) {
		ReleaseCapture();
	}
}

void StreamingInput::CancelIfDragging(HWND preview) noexcept {
	if (_pressed) {
		Cancel(preview);
	}
}

void StreamingInput::_LeaveTarget() noexcept {
	const HWND source = _hoverSource;
	const HWND target = _hoverTarget;
	_hoverSource = nullptr;
	_hoverTarget = nullptr;
	_hoverPosition = 0;
	if (IsUsableTarget(target)) {
		_Post(source, target, WM_MOUSELEAVE, 0, 0);
	}
}

bool StreamingInput::_PostMove(HWND source, HWND target, WPARAM wParam, LPARAM position) noexcept {
	if (!_Post(source, target, WM_MOUSEMOVE, wParam, position)) {
		return false;
	}
	_hoverSource = source;
	_hoverTarget = target;
	_hoverPosition = position;
	return true;
}

bool StreamingInput::_Post(HWND source, HWND target, UINT message, WPARAM wParam, LPARAM lParam) noexcept {
	// A modal popup or a disabled container also disables its descendants.
	const bool cleanup = message == WM_CANCELMODE || message == WM_MOUSELEAVE;
	if (cleanup ? !BelongsToSource(source, target) : !EnabledSourcePath(source, target)) {
		return false;
	}
	if (PostMessageW(target, message, wParam, lParam)) {
		return true;
	}

	_lastDispatchError = GetLastError();
	return false;
}

}
