#pragma once

#include <Windows.h>
#include <optional>

namespace Magpie {

namespace StreamingGeometry {

// All rectangles use coordinates in physical pixels and exclude right and bottom.
RECT AspectFit(SIZE source, RECT bounds) noexcept;
std::optional<POINT> MapPoint(POINT point, RECT from, RECT to, bool clamp = false) noexcept;

}

// Call from the preview window's UI thread in a per-monitor-aware DPI context.
class StreamingInput final {
public:
	// Hit-test the game client's children even while the player covers the desktop point.
	static HWND ClientTargetAt(HWND source, POINT screen) noexcept;

	// Returns true if a mouse message was consumed, including events in the black bars.
	bool HandleMessage(
		HWND preview, HWND source, RECT viewportScreen, RECT sourceScreen,
		UINT message, WPARAM wParam, LPARAM lParam
	) noexcept;

	// Remote points are relative to the supplied video rectangle. Call on one
	// per-monitor-aware thread. This path does not capture the system pointer.
	bool HandleSourcePoint(HWND source, RECT viewport, RECT sourceScreen,
		UINT message, WPARAM wParam, POINT point) noexcept;

	void Cancel(HWND preview) noexcept;
	void CancelIfDragging(HWND preview) noexcept;
	DWORD LastDispatchError() const noexcept { return _lastDispatchError; }

private:
	bool _RoutePoint(HWND preview, HWND source, RECT viewport, RECT sourceScreen,
		UINT message, WPARAM wParam, std::optional<POINT> point) noexcept;
	void _LeaveTarget() noexcept;
	bool _PostMove(HWND source, HWND target, WPARAM wParam, LPARAM position) noexcept;
	bool _Post(HWND source, HWND target, UINT message, WPARAM wParam, LPARAM lParam) noexcept;

	HWND _gestureSource = nullptr;
	HWND _gestureTarget = nullptr;
	HWND _hoverSource = nullptr;
	HWND _hoverTarget = nullptr;
	LPARAM _hoverPosition = 0;
	WPARAM _pressed = 0;
	WPARAM _lastModifiers = 0;
	LPARAM _lastGesturePosition = 0;
	DWORD _lastDispatchError = ERROR_SUCCESS;
	bool _trackingLeave = false;
};

}
