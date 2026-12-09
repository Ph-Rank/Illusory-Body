// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace Vn {

// A conservative suggestion for centered dark letterbox bars in one SDR frame.
// Edges are normalized to the input, in left/top/right/bottom order.
std::optional<std::array<float, 4>> SuggestBlackBorderCrop(
	std::span<const uint32_t> bgra, uint32_t width, uint32_t height) noexcept;

enum class FittedCanvas { Unclear, Expanded, Fixed };

// Looks for the two real ends of a game image at its pre-resize dimensions.
FittedCanvas InspectFittedCanvas(std::span<const uint32_t> bgra, uint32_t width, uint32_t height,
	uint32_t oldWidth, uint32_t oldHeight) noexcept;

}
