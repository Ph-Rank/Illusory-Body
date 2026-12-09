// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <windows.h>

namespace Magpie {

// A whole source pixel can fill a square on the display. Keep the useful
// fractional enlargement on a small screen where even 2x would not fit.
inline double PlayerWindowScale(double desired, double fit, bool preferInteger) noexcept {
	if (preferInteger && fit >= 2) return std::clamp(std::round(desired), 2.0, std::floor(fit));
	return (std::min)(desired, fit);
}

// All rectangles are physical desktop pixels. Frame includes the source caption,
// while content can be a cropped client or the game's rendering child.
inline std::optional<RECT> FitPlayerWindow(RECT content, RECT frame, RECT work, UINT dpi,
	bool preferInteger = false) noexcept {
	const LONG srcW = content.right - content.left, srcH = content.bottom - content.top;
	const LONG workW = work.right - work.left, workH = work.bottom - work.top;
	if (srcW <= 0 || srcH <= 0 || workW <= 0 || workH <= 0) return std::nullopt;
	const double fit = (std::min)(double(workW) / srcW, double(workH) / srcH);
	RECT visibleFrame{};
	IntersectRect(&visibleFrame, &frame, &work);
	const double cover = (std::max)(double(visibleFrame.right - visibleFrame.left) / srcW,
		double(visibleFrame.bottom - visibleFrame.top) / srcH);

	// Slightly exceed Magpie's 75% work-area target. Keep its 4/3 and
	// frame-with-shadow minimums when the work area can accommodate them.
	constexpr double targetWorkFraction = 0.78;
	constexpr double minimumInitialScale = 4.0 / 3.0;
	constexpr int shadowSpace = 100;
	const LONG frameShortAxis = srcW > srcH ? frame.bottom - frame.top : frame.right - frame.left;
	const LONG sourceShortAxis = (std::min)(srcW, srcH);
	const double frameMinimum = double(frameShortAxis + MulDiv(shadowSpace, int(dpi), USER_DEFAULT_SCREEN_DPI)) /
		sourceShortAxis;
	double scale = (std::min)((std::max)({fit * targetWorkFraction, minimumInitialScale, cover, frameMinimum}), fit);

	if (preferInteger) {
		constexpr double integerWorkFraction = 0.84;
		const double firstWhole = (std::max)(2.0, std::ceil(scale));
		if (firstWhole <= fit * integerWorkFraction) scale = firstWhole;
	}
	const LONG width = std::clamp(std::lround(srcW * scale), 1L, workW);
	const LONG height = std::clamp(std::lround(srcH * scale), 1L, workH);
	const RECT& anchor = IsRectEmpty(&visibleFrame) ? frame : visibleFrame;
	const LONG x = std::clamp(anchor.left + (anchor.right - anchor.left - width) / 2, work.left, work.right - width);
	const LONG y = std::clamp(anchor.top + (anchor.bottom - anchor.top - height) / 2, work.top, work.bottom - height);
	return RECT{ x, y, x + width, y + height };
}

inline int PlayerResizeHit(POINT p, RECT frame, UINT dpi) noexcept {
	if (!PtInRect(&frame, p)) return HTNOWHERE;
	const LONG edge = (std::max)(2L, LONG(MulDiv(5, int(dpi), USER_DEFAULT_SCREEN_DPI)));
	const LONG corner = 2 * edge;
	const LONG x = p.x - frame.left, y = p.y - frame.top;
	const LONG rx = frame.right - 1 - p.x, by = frame.bottom - 1 - p.y;
	if (x < corner && y < corner) return HTTOPLEFT;
	if (rx < corner && y < corner) return HTTOPRIGHT;
	if (x < corner && by < corner) return HTBOTTOMLEFT;
	if (rx < corner && by < corner) return HTBOTTOMRIGHT;
	if (x < edge) return HTLEFT;
	if (rx < edge) return HTRIGHT;
	if (y < edge) return HTTOP;
	if (by < edge) return HTBOTTOM;
	return HTCLIENT;
}

// Move or resize the independent picture in physical pixels. Corners keep the
// opposite corner anchored. A single edge keeps the other axis centred if it fits.
inline std::optional<RECT> PlacePlayerWindow(RECT start, RECT content, RECT work, UINT dpi, int handle, POINT delta,
	bool preferInteger = false) noexcept {
	if (IsRectEmpty(&start) || IsRectEmpty(&content) || IsRectEmpty(&work)) return std::nullopt;
	const LONG sw = content.right - content.left, sh = content.bottom - content.top;
	const LONG w = start.right - start.left, h = start.bottom - start.top;
	const bool left = handle == HTLEFT || handle == HTTOPLEFT || handle == HTBOTTOMLEFT;
	const bool right = handle == HTRIGHT || handle == HTTOPRIGHT || handle == HTBOTTOMRIGHT;
	const bool top = handle == HTTOP || handle == HTTOPLEFT || handle == HTTOPRIGHT;
	const bool bottom = handle == HTBOTTOM || handle == HTBOTTOMLEFT || handle == HTBOTTOMRIGHT;
	const bool horizontal = left || right, vertical = top || bottom;
	if (handle != HTCAPTION && !horizontal && !vertical) return std::nullopt;

	const LONG maxW = left ? start.right - work.left : right ? work.right - start.left : work.right - work.left;
	const LONG maxH = top ? start.bottom - work.top : bottom ? work.bottom - start.top : work.bottom - work.top;
	if (maxW <= 0 || maxH <= 0) return std::nullopt;
	const double maxScale = (std::min)(double(maxW) / sw, double(maxH) / sh);
	const double minScale = (std::min)(maxScale, (std::max)(
		double(MulDiv(192, int(dpi), USER_DEFAULT_SCREEN_DPI)) / sw,
		double(MulDiv(96, int(dpi), USER_DEFAULT_SCREEN_DPI)) / sh));
	const double wantW = double(w) + (left ? -delta.x : right ? delta.x : 0);
	const double wantH = double(h) + (top ? -delta.y : bottom ? delta.y : 0);
	double scale = wantW / sw;
	if (vertical && horizontal) {
		// Project the dragged point onto the fixed-aspect diagonal.
		scale = (wantW * sw + wantH * sh) / (double(sw) * sw + double(sh) * sh);
	} else if (vertical) {
		scale = wantH / sh;
	}
	scale = std::clamp(scale, minScale, maxScale);
	if (preferInteger && handle != HTCAPTION) {
		const double whole = std::round(scale);
		const LONG axis = horizontal && vertical ? (std::max)(sw, sh) : horizontal ? sw : sh;
		const double tolerance = MulDiv(6, int(dpi), USER_DEFAULT_SCREEN_DPI);
		if (whole >= 1 && whole >= minScale && whole <= maxScale && std::abs(scale - whole) * axis <= tolerance) {
			scale = whole;
		}
	}
	LONG width = std::clamp(std::lround(sw * scale), 1L, work.right - work.left);
	LONG height = std::clamp(std::lround(sh * scale), 1L, work.bottom - work.top);
	if (handle == HTCAPTION && width == w && std::abs(height - h) <= 1 && h <= maxH) height = h;
	const LONG x = handle == HTCAPTION ? start.left + delta.x :
		left ? start.right - width : right ? start.left : start.left + (w - width) / 2;
	const LONG y = handle == HTCAPTION ? start.top + delta.y :
		top ? start.bottom - height : bottom ? start.top : start.top + (h - height) / 2;
	const LONG clampedX = std::clamp(x, work.left, work.right - width);
	const LONG clampedY = std::clamp(y, work.top, work.bottom - height);
	return RECT{clampedX, clampedY, clampedX + width, clampedY + height};
}

// Keep the point that was grabbed at its physical pixel offset inside the
// picture. A move may leave part of the picture beyond a screen edge.
inline RECT MovePlayerByGrip(RECT start, POINT grip, POINT pointer) noexcept {
	OffsetRect(&start, pointer.x - grip.x, pointer.y - grip.y);
	return start;
}

// Constrain the opaque picture to cover the source without changing its size.
inline std::optional<RECT> CoverPlayerSource(RECT picture, RECT source, UINT dpi) noexcept {
	if (IsRectEmpty(&source)) return picture;
	// Use the inner rectangle of the rounded window as a conservative cover.
	const LONG inset = MulDiv(8, int(dpi ? dpi : USER_DEFAULT_SCREEN_DPI), USER_DEFAULT_SCREEN_DPI);
	const LONG minLeft = source.right - (picture.right - picture.left) + inset;
	const LONG minTop = source.bottom - (picture.bottom - picture.top) + inset;
	const LONG maxLeft = source.left - inset, maxTop = source.top - inset;
	if (minLeft > maxLeft || minTop > maxTop) return std::nullopt;
	const LONG left = std::clamp(picture.left, minLeft, maxLeft);
	const LONG top = std::clamp(picture.top, minTop, maxTop);
	OffsetRect(&picture, left - picture.left, top - picture.top);
	return picture;
}

// Keep the complete game visible for absolute pointing. A second picture is
// worthwhile only when this very display can show it at least 4/3 native size.
inline std::optional<RECT> FitPlayerCompanion(RECT content, RECT frame, RECT work, UINT dpi,
	const RECT* existing = nullptr, bool preferInteger = false) noexcept {
	if (content.left < work.left || content.top < work.top || content.right > work.right ||
		content.bottom > work.bottom || IsRectEmpty(&frame)) return std::nullopt;
	const auto reading = FitPlayerWindow(content, frame, work, dpi, preferInteger);
	if (!reading) return std::nullopt;
	const LONG sw = content.right - content.left, sh = content.bottom - content.top;
	const double preferred = (std::max)(4.0 / 3.0, (std::min)(
		double(reading->right - reading->left) / sw, double(reading->bottom - reading->top) / sh));
	const LONG gap = MulDiv(12, int(dpi ? dpi : USER_DEFAULT_SCREEN_DPI), USER_DEFAULT_SCREEN_DPI);
	const std::array spaces{
		RECT{ (std::max)(frame.right, content.right) + gap, work.top, work.right, work.bottom },
		RECT{ work.left, work.top, (std::min)(frame.left, content.left) - gap, work.bottom },
		RECT{ work.left, (std::max)(frame.bottom, content.bottom) + gap, work.right, work.bottom },
		RECT{ work.left, work.top, work.right, (std::min)(frame.top, content.top) - gap }
	};
	std::optional<RECT> best;
	LONGLONG bestArea = 0;
	for (const RECT& space : spaces) {
		if (IsRectEmpty(&space)) continue;
		// Keep an existing companion still while the game moves in free space.
		if (existing && existing->left >= space.left && existing->right <= space.right &&
			existing->top >= space.top && existing->bottom <= space.bottom) return *existing;
		const double fit = (std::min)(double(space.right - space.left) / sw, double(space.bottom - space.top) / sh);
		const double scale = PlayerWindowScale(preferred, fit, preferInteger);
		const LONG w = std::lround(sw * scale), h = std::lround(sh * scale);
		const LONGLONG area = LONGLONG(w) * h;
		// Allow one physical pixel of rounding at the exact 4/3 threshold.
		if (3LL * w + 2 < 4LL * sw || 3LL * h + 2 < 4LL * sh || area <= bestArea) continue;
		const LONG x = std::clamp(content.left + (sw - w) / 2, space.left, space.right - w);
		const LONG y = std::clamp(content.top + (sh - h) / 2, space.top, space.bottom - h);
		best = RECT{ x, y, x + w, y + h };
		bestArea = area;
	}
	return best;
}

}
