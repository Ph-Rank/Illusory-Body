// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <windows.h>
#include "VnPointerHandoff.h"
#include <memory>
#include <optional>
#include <type_traits>

namespace Magpie::InputCore {

// The OS can withhold a shape during a handoff. Absence of evidence
// (nullopt) preserves the last owned copy. A verified null cursor is an
// explicit request by the game to hide the image.
struct GameCursorReading {
	bool touchInRange;
	bool stationarySample;
	bool nativeMasked;
	HCURSOR transparent;

	std::optional<HCURSOR> Resolve(const CURSORINFO& cursor) const noexcept {
		if (transparent && cursor.hCursor == transparent) return std::nullopt;
		const bool suppressed = (cursor.flags & CURSOR_SUPPRESSED) != 0;
		const bool showing = (cursor.flags & CURSOR_SHOWING) != 0;
		if ((suppressed && !touchInRange) || (nativeMasked && !showing && cursor.hCursor))
			return std::nullopt;
		const bool touchShape = touchInRange && (!stationarySample || suppressed);
		const HCURSOR shape = (showing || touchShape) ? cursor.hCursor : nullptr;
		if (!shape && touchShape) return std::nullopt;
		return shape;
	}
};

// The renderer already wakes for geometry changes on a static page.
// Recheck only the shape of this particular stationary game pixel. No
// timer, pointer packet or button permission is created by this watch.
class CursorWatch {
public:
	static constexpr ULONGLONG Interval = 15;

	void Observe(CursorAnchor anchor, HWND hit, ULONGLONG now) noexcept {
		_anchor = anchor;
		_hit = hit;
		_due = now + Interval;
	}
	// Motion cancels a stationary observation, but keeps its rate limit.
	// The caller can sample a previously delivered pixel before moving
	// the real pointer again. This never marks the new pixel as ready.
	bool Moving(ULONGLONG now) noexcept {
		_hit = nullptr;
		return Due(now);
	}
	void Reset() noexcept { _hit = nullptr; _due = 0; }
	explicit operator bool() const noexcept { return _hit != nullptr; }

	HWND Poll(const CursorStamp& stamp, POINT at, ULONGLONG now) noexcept {
		if (!_hit) return nullptr;
		if (_anchor.stamp != stamp || _anchor.point.x != at.x || _anchor.point.y != at.y) {
			Reset();
			return nullptr;
		}
		return Due(now) ? _hit : nullptr;
	}

private:
	bool Due(ULONGLONG now) noexcept {
		if (now < _due) return false;
		_due = now + Interval;
		return true;
	}
	CursorAnchor _anchor{};
	HWND _hit{};
	ULONGLONG _due = 0;
};

// Player-thread copy. Never destroy a handle that came from another
// application, and never replace a working image if copying fails.
class GameCursor {
public:
	bool Known() const noexcept { return _original.has_value(); }
	bool Hidden() const noexcept { return Known() && !_owned; }
	bool Matches(HCURSOR source) const noexcept { return _original == source; }
	HCURSOR Image() const noexcept { return _owned.get(); }
	HCURSOR Or(HCURSOR fallback) const noexcept { return Known() ? Image() : fallback; }
	HCURSOR OrArrow() const noexcept { return Known() ? Image() : LoadCursorW(nullptr, IDC_ARROW); }
	void Forget() noexcept { _original.reset(); EndResume(); }

	// Right after retiring a contact, CURSOR_SUPPRESSED can clear before
	// the game image becomes readable. Keep only an already known image
	// through the first few passive reads. Never synthesize an arrow,
	// extend the deadline on motion, or defer the first visible image.
	void ResumeMouse(ULONGLONG now) noexcept {
		_resumeUntil = Known() && Image() ? now + 3 * CursorWatch::Interval : 0;
	}
	void EndResume() noexcept { _resumeUntil = 0; }
	bool Resuming() const noexcept { return _resumeUntil != 0; }
	bool DeferEmpty(HCURSOR shape, ULONGLONG now) noexcept {
		if (!shape && now < _resumeUntil) return true;
		EndResume();
		return false;
	}

	bool Update(HCURSOR source) noexcept {
		if (Matches(source)) return false;
		const auto copy = source ? static_cast<HCURSOR>(CopyImage(source, IMAGE_CURSOR, 0, 0, 0)) : nullptr;
		if (source && !copy) return false;
		_owned.reset(copy);
		_original = source;
		return true;
	}

private:
	struct Destroy {
		void operator()(HCURSOR copy) const noexcept { DestroyCursor(copy); }
	};
	ULONGLONG _resumeUntil = 0;
	std::optional<HCURSOR> _original;
	std::unique_ptr<std::remove_pointer_t<HCURSOR>, Destroy> _owned;
};

}
