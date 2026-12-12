// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <array>
#include <algorithm>
#include <cstdint>
#include <optional>
#include <windows.h>

namespace Magpie::InputCore {

// Windows can still be dispatching a press while the player is placing the
// next one. Keep only these exact client pixels open, never the area between
// them. Extending a lease does not change the shape submitted to the compositor.
class PressHits {
	static constexpr size_t Capacity = 8;
	struct Hit { POINT point; uint64_t until; };

public:
	class Shape {
		friend class PressHits;
		// A new target can arrive before any of the eight leases expires.
		std::array<POINT, Capacity + 1> _points{};
		size_t _count = 0;
	public:
		const POINT* begin() const noexcept { return _points.data(); }
		const POINT* end() const noexcept { return begin() + _count; }
		bool operator==(const Shape& other) const noexcept {
			// No duplicates. Hit order changes when a player revisits a pixel.
			if (_count != other._count) return false;
			for (POINT p : *this) {
				if (std::none_of(other.begin(), other.end(),
					[p](POINT q) { return p.x == q.x && p.y == q.y; })) return false;
			}
			return true;
		}
	};

	void Remember(POINT point, uint64_t until) noexcept {
		// Expiry times are non-decreasing. Refreshing a hit makes it newest.
		size_t i = 0;
		while (i < _count && (_hits[i].point.x != point.x || _hits[i].point.y != point.y)) ++i;
		if (i == _count && _count == Capacity) i = 0;
		if (i != _count) {
			for (; i + 1 < _count; ++i) _hits[i] = _hits[i + 1];
		} else {
			++_count;
		}
		_hits[_count - 1] = {point, until};
	}

	void Clear() noexcept { _count = 0; }

	Shape ExtraPixels(RECT picture, POINT open, LONG radius, uint64_t now) const noexcept {
		Shape result;
		for (size_t i = 0; i < _count; ++i) {
			const auto& [p, until] = _hits[i];
			if (until <= now || p.x < picture.left || p.x >= picture.right ||
				p.y < picture.top || p.y >= picture.bottom) continue;
			const int64_t dx = int64_t(p.x) - open.x, dy = int64_t(p.y) - open.y;
			if (radius >= 0 && dx >= -radius && dx <= radius && dy >= -radius && dy <= radius) continue;
			result._points[result._count++] = p;
		}
		return result;
	}

	// The visible region is a set. A target that is already a retained
	// press has the same shape before, during and after its placement.
	Shape OpenPixels(RECT picture, std::optional<POINT> target, uint64_t now) const noexcept {
		auto result = ExtraPixels(picture, target.value_or(POINT{}), target ? 0 : -1, now);
		if (target && target->x >= picture.left && target->x < picture.right &&
			target->y >= picture.top && target->y < picture.bottom)
			result._points[result._count++] = *target;
		return result;
	}

private:
	std::array<Hit, Capacity> _hits{};
	size_t _count = 0;
};
} // namespace Magpie::InputCore
