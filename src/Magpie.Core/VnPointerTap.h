// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <windows.h>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <optional>
#include <vector>

namespace Magpie {

inline bool MovedBeyondTap(POINT start, POINT point, UINT dpi, bool touch) noexcept {
	const LONG jitter = touch ? MulDiv(8, dpi, USER_DEFAULT_SCREEN_DPI) : 1;
	const LONG dx = (std::max)(jitter, LONG(GetSystemMetricsForDpi(SM_CXDRAG, dpi)));
	const LONG dy = (std::max)(jitter, LONG(GetSystemMetricsForDpi(SM_CYDRAG, dpi)));
	return std::abs(point.x - start.x) > dx || std::abs(point.y - start.y) > dy;
}

// Windows implicitly captures a touch/pen contact until release. Track the
// original control as well as its screen coordinates across coalesced motion.
struct VnTapTarget {
	HWND viewport{}, control{};
	RECT source{};
};

class VnPointerTap final {
public:
	enum class Result { Unhandled, Consumed, Tapped };

	void Clear() noexcept { _active.clear(); _tap.reset(); }
	bool Tracks(UINT32 id) const noexcept {
		return std::find(_active.begin(), _active.end(), id) != _active.end();
	}
	HWND PressedWindow() const noexcept { return _tap ? _tap->window : nullptr; }
	bool IsPromotedMouse(UINT message) const noexcept {
		if (message < WM_MOUSEFIRST || message > WM_MOUSELAST || GetTickCount64() - _lastContact > 400) return false;
		INPUT_MESSAGE_SOURCE source{};
		return (GetCurrentInputMessageSource(&source) && (source.deviceType == IMDT_TOUCH || source.deviceType == IMDT_PEN)) ||
			(ULONG_PTR(GetMessageExtraInfo()) & 0xFFFFFF00u) == 0xFF515700u;
	}

	Result Update(HWND window, UINT message, WPARAM wParam, UINT dpi, const RECT& hitBounds, POINT& release,
		const VnTapTarget& target = {}) noexcept {
		const UINT32 id = GET_POINTERID_WPARAM(wParam);
		if (message == WM_POINTERCAPTURECHANGED) {
			Forget(id);
			return Result::Consumed;
		}
		POINTER_INPUT_TYPE type{};
		if (!GetPointerType(id, &type)) {
			if (message == WM_POINTERUP) Forget(id);
			else if (_tap && _tap->id == id) _tap.reset();
			return Result::Consumed;
		}
		if (type != PT_TOUCH && type != PT_PEN) return Result::Unhandled;
		if (message != WM_POINTERDOWN && message != WM_POINTERUPDATE && message != WM_POINTERUP) return Result::Consumed;
		_lastContact = GetTickCount64();
		if (message == WM_POINTERUP) std::erase(_active, id);
		if (message != WM_POINTERDOWN && (!_tap || _tap->id != id)) return Result::Consumed;
		POINTER_INFO info{};
		const bool valid = GetPointerInfo(id, &info) && !(info.pointerFlags & POINTER_FLAG_CANCELED) &&
			PtInRect(&hitBounds, info.ptPixelLocation);
		if (message == WM_POINTERDOWN) {
			_tap.reset();
			if (valid && _active.empty() && (info.pointerFlags & POINTER_FLAG_PRIMARY) &&
				(info.pointerFlags & POINTER_FLAG_FIRSTBUTTON)) _tap = Contact{window, id, info.ptPixelLocation, hitBounds, target};
			if (!Tracks(id)) _active.push_back(id);
			return Result::Consumed;
		}
		if (!valid || _tap->window != window || _tap->target.viewport != target.viewport ||
			_tap->target.control != target.control || !EqualRect(&_tap->target.source, &target.source) ||
			!EqualRect(&_tap->bounds, &hitBounds) || MovedBeyondTap(_tap->origin, info.ptPixelLocation, dpi, true)) {
			_tap.reset();
			return Result::Consumed;
		}
		if (info.historyCount > 1) {
			std::array<POINTER_INFO, 32> history;
			UINT32 count = UINT32(history.size());
			if (info.historyCount > count || !GetPointerInfoHistory(id, &count, history.data()) || count > history.size() ||
				std::any_of(history.begin(), history.begin() + count, [&](const POINTER_INFO& previous) {
					return (previous.pointerFlags & POINTER_FLAG_CANCELED) ||
						MovedBeyondTap(_tap->origin, previous.ptPixelLocation, dpi, true);
				})) {
				_tap.reset();
				return Result::Consumed;
			}
		}
		if (message == WM_POINTERUP) {
			release = info.ptPixelLocation;
			_tap.reset();
			if (_active.empty()) return Result::Tapped;
		}
		return Result::Consumed;
	}

private:
	void Forget(UINT32 id) noexcept {
		std::erase(_active, id);
		if (_tap && _tap->id == id) _tap.reset();
	}
	struct Contact { HWND window; UINT32 id; POINT origin; RECT bounds; VnTapTarget target; };
	std::vector<UINT32> _active;
	std::optional<Contact> _tap;
	ULONGLONG _lastContact = 0;
};
}
