// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace VnDialogue {

enum class Polarity { Light, Dark };

// Each output byte holds two flags. Bit 0 marks probable ink and bit 1 marks stronger ink.
// The source is top-down BGRA8 in its original SDR code values. Alpha is ignored.
std::vector<std::uint8_t> BuildInkMask(std::span<const std::uint8_t> bgra, int width, int height,
    std::size_t rowPitch, Polarity polarity);

}
