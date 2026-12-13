// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <windows.h>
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
		const bool suppressed = (cursor.flags & CURSOR_SUPPRESSED) != 0;
		const bool showing = (cursor.flags & CURSOR_SHOWING) != 0;
		if ((suppressed && !touchInRange) || (nativeMasked && !showing && cursor.hCursor))
			return std::nullopt;
		const bool touchShape = touchInRange && (!stationarySample || suppressed);
		const HCURSOR shape = (showing || touchShape) ? cursor.hCursor : nullptr;
		if ((!shape && touchShape) || (transparent && shape == transparent))
			return std::nullopt;
		return shape;
	}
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
	void Forget() noexcept { _original.reset(); }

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
	std::optional<HCURSOR> _original;
	std::unique_ptr<std::remove_pointer_t<HCURSOR>, Destroy> _owned;
};

}
