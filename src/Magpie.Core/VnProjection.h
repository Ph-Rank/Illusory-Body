// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "StreamingInput.h"

namespace Magpie {

// A single value for one physical layout. The texture resolution, effect
// chain, display DPI and monitor origin are never extra input multipliers.
struct VnProjection {
	RECT picture{}, source{};
	HWND viewport{};

	bool Matches(const VnProjection& other) const noexcept {
		return viewport == other.viewport && EqualRect(&picture, &other.picture) &&
			EqualRect(&source, &other.source);
	}

	bool Aligned() const noexcept {
		return !IsRectEmpty(&picture) && EqualRect(&picture, &source);
	}

	bool Contains(POINT point) const noexcept { return PtInRect(&picture, point) != FALSE; }
	bool InSource(POINT point) const noexcept { return PtInRect(&source, point) != FALSE; }

	std::optional<POINT> ToGame(POINT point, bool dragging = false) const noexcept {
		return StreamingGeometry::MapPoint(point, picture, source, dragging);
	}
};

} // namespace Magpie
