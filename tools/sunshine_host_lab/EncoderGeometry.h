// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>
#include <optional>
#include <Windows.h>

namespace vn_lab {

constexpr bool valid_video_extent(SIZE size) noexcept {
    return size.cx > 0 && size.cx <= 16384 && size.cy > 0 && size.cy <= 16384;
}

// This lab accepts an aspect fit only when it has integer edges and symmetric padding.
constexpr std::optional<RECT> exact_encoded_viewport(SIZE capture, SIZE encoding) noexcept {
    if (!valid_video_extent(capture) || !valid_video_extent(encoding)) {
        return std::nullopt;
    }
    LONG width = encoding.cx;
    LONG height = encoding.cy;
    const auto on_width = std::int64_t(encoding.cx) * capture.cy;
    const auto on_height = std::int64_t(encoding.cy) * capture.cx;
    if (on_width < on_height) {
        if (on_width % capture.cx) {
            return std::nullopt;
        }
        height = LONG(on_width / capture.cx);
    } else if (on_width > on_height) {
        if (on_height % capture.cy) {
            return std::nullopt;
        }
        width = LONG(on_height / capture.cy);
    }
    const LONG pad_x = encoding.cx - width;
    const LONG pad_y = encoding.cy - height;
    if (!width || !height || pad_x % 2 || pad_y % 2) {
        return std::nullopt;
    }
    const LONG left = pad_x / 2;
    const LONG top = pad_y / 2;
    return RECT{left, top, left + width, top + height};
}

// Bounds are half-open pixels relative to the verified capture crop. The encoder and
// input mapping use the same content origin before applying their own rounding rules.
constexpr std::optional<RECT> encoded_block_region(SIZE capture, SIZE encoding, RECT source, LONG block) noexcept {
    const auto content = exact_encoded_viewport(capture, encoding);
    if (!content || block <= 0 || block > 128 || (block & (block - 1)) ||
        source.left < 0 || source.top < 0 || source.right > capture.cx || source.bottom > capture.cy ||
        source.left >= source.right || source.top >= source.bottom) {
        return std::nullopt;
    }

    const auto lower = [block](LONG point, LONG start, LONG end, LONG source_limit) constexpr {
        const auto pixel = std::int64_t(start) + std::int64_t(point) * (end - start) / source_limit;
        return LONG(pixel / block * block);
    };
    const auto upper = [block](LONG point, LONG start, LONG end, LONG source_limit, LONG limit) constexpr {
        const auto pixel = std::int64_t(start) + (std::int64_t(point) * (end - start) + source_limit - 1) / source_limit;
        const auto aligned = (pixel + block - 1) / block * block;
        return aligned < limit ? LONG(aligned) : limit;
    };
    return RECT{
        lower(source.left, content->left, content->right, capture.cx),
        lower(source.top, content->top, content->bottom, capture.cy),
        upper(source.right, content->left, content->right, capture.cx, encoding.cx),
        upper(source.bottom, content->top, content->bottom, capture.cy, encoding.cy),
    };
}

}
