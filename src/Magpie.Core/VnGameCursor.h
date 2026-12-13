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
	void Forget() noexcept { _original.reset(); EndObservation(); }

	// A contact may leave a suppressed cursor, followed first by a null
	// reading and only then by the normal mouse shape. Keep an existing
	// game image briefly. No additional timer or simulated motion.
	void ResumeMouse(ULONGLONG now) noexcept {
		_pendingArrow = nullptr;
		_resumeUntil = Known() && Image() ? now + 3 * CursorWatch::Interval : 0;
	}
	void EndObservation() noexcept { _resumeUntil = 0; _pendingArrow = nullptr; }
	bool Observing() const noexcept { return _resumeUntil || _pendingArrow; }

	bool Accept(HCURSOR shape, HCURSOR arrow, HWND hit, bool masked, ULONGLONG now) noexcept {
		if (masked && !shape && now < _resumeUntil) return false;
		_resumeUntil = 0;
		const auto previous = _pendingArrow;
		_pendingArrow = nullptr;
		if (Matches(shape)) return false;
		// A stock arrow can briefly appear between default window
		// handling and the game's WM_SETCURSOR. Only replace a known
		// choice after a second observation at the same game window.
		if (masked && Known() && shape && shape == arrow && hit && previous != hit) {
			_pendingArrow = hit;
			return false;
		}
		return true;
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
	HWND _pendingArrow = nullptr;
	ULONGLONG _resumeUntil = 0;
	std::optional<HCURSOR> _original;
	std::unique_ptr<std::remove_pointer_t<HCURSOR>, Destroy> _owned;
};

}
