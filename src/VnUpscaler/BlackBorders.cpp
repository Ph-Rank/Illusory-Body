// SPDX-License-Identifier: GPL-3.0-only
#include "BlackBorders.h"

#include <algorithm>
#include <cstddef>

namespace Vn {
namespace {

constexpr unsigned BlackCeiling = 14;
constexpr unsigned InteriorFloor = 32;

unsigned Brightness(uint32_t bgra) noexcept {
	return std::max({ bgra & 255u, (bgra >> 8) & 255u, (bgra >> 16) & 255u });
}

struct FrameView {
	std::span<const uint32_t> bgra;
	uint32_t width;
	uint32_t height;

	unsigned At(uint32_t x, uint32_t y) const noexcept {
		return Brightness(bgra[size_t(y) * width + x]);
	}
};

struct Pair {
	uint32_t leading = 0;
	uint32_t trailing = 0;
};

Pair EvaluateAxis(const FrameView& frame, bool columns) noexcept {
	const uint32_t extent = columns ? frame.width : frame.height;
	const uint32_t length = columns ? frame.height : frame.width;
	const uint32_t minBand = std::max(4u, extent / 96);
	const uint32_t limit = extent * 3 / 8;
	const auto sample = [&](uint32_t line, uint32_t position) {
		return columns ? frame.At(line, position) : frame.At(position, line);
	};
	const auto isBlack = [&](uint32_t line) {
		for (uint32_t position = 0; position < length; ++position) {
			if (sample(line, position) > BlackCeiling) {
				return false;
			}
		}
		return true;
	};
	const auto measure = [&](bool reversed) {
		uint32_t index = 0;
		while (index < limit && isBlack(reversed ? extent - 1 - index : index)) {
			++index;
		}
		return index;
	};

	const Pair bands{ measure(false), measure(true) };
	const uint32_t small = std::min(bands.leading, bands.trailing);
	const uint32_t large = std::max(bands.leading, bands.trailing);
	if (small < minBand || large == limit || large - small > std::max(2u, extent / 100)) {
		return {};
	}

	// Check both transitions. A few bright spots on a dark transition frame
	// are insufficient to distinguish real content from an edge gradient.
	const auto hasBoundary = [&](uint32_t offset, bool reversed) {
		uint32_t strongLines = 0;
		const uint32_t begin = length / 4;
		const uint32_t end = length - begin;
		for (uint32_t next = offset; next < offset + 4; ++next) {
			const uint32_t line = reversed ? extent - 1 - next : next;
			uint32_t visible = 0;
			for (uint32_t position = begin; position < end; ++position) {
				visible += sample(line, position) > InteriorFloor;
			}
			strongLines += visible * 4 >= end - begin;
		}
		return strongLines >= 2;
	};
	return hasBoundary(bands.leading, false) && hasBoundary(bands.trailing, true) ? bands : Pair{};
}

}

std::optional<std::array<float, 4>> SuggestBlackBorderCrop(
	std::span<const uint32_t> bgra, uint32_t width, uint32_t height) noexcept {
	if (width < 32 || height < 32 || width > 16384 || height > 16384 ||
		uint64_t(width) * height != bgra.size()) {
		return std::nullopt;
	}
	const FrameView frame{ bgra, width, height };
	unsigned visible = 0;
	for (uint32_t y = 1; y < 12; ++y) {
		for (uint32_t x = 1; x < 16; ++x) {
			visible += frame.At(x * width / 16, y * height / 12) > InteriorFloor;
		}
	}
	if (visible < 10) {
		return std::nullopt;
	}

	const auto horizontal = EvaluateAxis(frame, true);
	const auto vertical = EvaluateAxis(frame, false);
	if (!horizontal.leading && !vertical.leading) {
		return std::nullopt;
	}
	return std::array{
		float(horizontal.leading) / float(width), float(vertical.leading) / float(height),
		float(width - horizontal.trailing) / float(width), float(height - vertical.trailing) / float(height)
	};
}

FittedCanvas InspectFittedCanvas(std::span<const uint32_t> bgra, uint32_t width, uint32_t height,
	uint32_t oldWidth, uint32_t oldHeight) noexcept {
	if (oldWidth < 32 || oldHeight < 32 || width > 16384 || height > 16384 ||
		uint64_t(width) * height != bgra.size() || uint64_t(oldWidth) + 16 > width || uint64_t(oldHeight) + 16 > height)
		return FittedCanvas::Unclear;
	const FrameView frame{bgra, width, height};
	const auto hasFixedCanvas = [&](uint32_t left, uint32_t top) {
		const uint32_t right = left + oldWidth, bottom = top + oldHeight;
		unsigned rightEdge = 0, bottomEdge = 0;
		for (uint32_t i = 1; i <= 24; ++i) {
			const uint32_t x = left + i * oldWidth / 25, y = top + i * oldHeight / 25;
			rightEdge += frame.At(right - 3, y) > InteriorFloor && frame.At(right + 3, y) <= BlackCeiling;
			bottomEdge += frame.At(x, bottom - 3) > InteriorFloor && frame.At(x, bottom + 3) <= BlackCeiling;
		}
		if (rightEdge < 6 || bottomEdge < 6) return false;
		// A horizontal cinematic bar alone is insufficient. Nearly all the
		// extra space, including both side strips, must actually be dark.
		unsigned outside = 0, lit = 0;
		for (uint32_t row = 0; row < 24; ++row) {
			const uint32_t y = (2 * row + 1) * height / 48;
			for (uint32_t col = 0; col < 32; ++col) {
				const uint32_t x = (2 * col + 1) * width / 64;
				if (x >= left && x < right && y >= top && y < bottom) continue;
				++outside;
				lit += frame.At(x, y) > BlackCeiling;
			}
		}
		return outside > 24 && lit * 100 <= outside;
	};
	if (hasFixedCanvas(0, 0) || hasFixedCanvas((width - oldWidth) / 2, (height - oldHeight) / 2))
		return FittedCanvas::Fixed;
	unsigned visible = 0;
	for (uint32_t y = 1; y < 12; ++y) {
		for (uint32_t x = 1; x < 16; ++x) visible += frame.At(x * width / 16, y * height / 12) > InteriorFloor;
	}
	return visible >= 8 ? FittedCanvas::Expanded : FittedCanvas::Unclear;
}

}
