// SPDX-License-Identifier: GPL-3.0-only
#include "DialoguePreprocess.h"

#include <algorithm>
#include <stdexcept>

namespace VnDialogue {
namespace {

constexpr int LumaScale = 10000;
constexpr int Radius = 4;
constexpr int Neighborhood = (2 * Radius + 1) * (2 * Radius + 1);

struct ChannelSummary {
    int luma = 0;
    int chroma = 0;

    void Add(ChannelSummary value) noexcept {
        luma += value.luma;
        chroma += value.chroma;
    }

    void Slide(ChannelSummary leading, ChannelSummary trailing) noexcept {
        luma += leading.luma - trailing.luma;
        chroma += leading.chroma - trailing.chroma;
    }
};

ChannelSummary Features(const std::uint8_t* pixel, bool dark) noexcept {
    const int b = pixel[0];
    const int g = pixel[1];
    const int r = pixel[2];
    const int luma = 2126 * r + 7152 * g + 722 * b;
    return {dark ? 255 * LumaScale - luma : luma, std::max({r, g, b}) - std::min({r, g, b})};
}

std::uint8_t Ink(ChannelSummary pixel, ChannelSummary local, bool dark) noexcept {
    const int prominence = pixel.luma * Neighborhood - local.luma;
    if (pixel.luma < 71 * LumaScale || prominence < 17 * LumaScale * Neighborhood) return 0;

    const bool neutral = pixel.chroma <= 59 || pixel.chroma * (100 * LumaScale) <= pixel.luma * 37;
    const bool brightSurround = local.luma <= 150 * LumaScale * Neighborhood;
    const bool prominent = prominence >= 24 * LumaScale * Neighborhood;
    const bool addsChroma = pixel.chroma * Neighborhood - local.chroma >= 24 * Neighborhood;
    if (!(neutral || (dark && brightSurround && prominent && addsChroma))) return 0;

    return prominence >= 32 * LumaScale * Neighborhood ? 3 : 1;
}

}

std::vector<std::uint8_t> BuildInkMask(std::span<const std::uint8_t> bgra, int width, int height,
    std::size_t rowPitch, Polarity polarity) {
    if (width < 1 || height < 1 || width > 1920 || height > 1920 ||
        rowPitch < std::size_t(width) * 4 || bgra.size() / rowPitch < std::size_t(height)) {
        throw std::invalid_argument("Invalid BGRA8 dimensions or row pitch");
    }
    const bool dark = polarity == Polarity::Dark;
    const auto row = [&](int y) {
        return bgra.data() + std::size_t(std::clamp(y, 0, height - 1)) * rowPitch;
    };
    const auto column = [width](int x) { return std::clamp(x, 0, width - 1); };
    std::vector<ChannelSummary> vertical(width);
    std::vector<std::uint8_t> result(std::size_t(width) * height);

    for (int j = -Radius; j <= Radius; ++j) {
        const auto* line = row(j);
        for (int x = 0; x < width; ++x) vertical[x].Add(Features(line + 4 * x, dark));
    }
    for (int y = 0; y < height; ++y) {
        const auto* line = row(y);
        auto* mask = result.data() + std::size_t(y) * width;
        ChannelSummary square;
        for (int i = -Radius; i <= Radius; ++i) square.Add(vertical[column(i)]);
        for (int x = 0; x < width; ++x) {
            mask[x] = Ink(Features(line + 4 * x, dark), square, dark);
            square.Slide(vertical[column(x + Radius + 1)], vertical[column(x - Radius)]);
        }
        const auto* leading = row(y + Radius + 1);
        const auto* trailing = row(y - Radius);
        for (int x = 0; x < width; ++x) {
            vertical[x].Slide(Features(leading + 4 * x, dark), Features(trailing + 4 * x, dark));
        }
    }
    return result;
}

}
