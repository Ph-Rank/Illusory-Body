// SPDX-License-Identifier: GPL-3.0-only
#include "EncoderGeometry.h"

#include <cstdio>

namespace {

constexpr bool equals(std::optional<RECT> actual, RECT expected) noexcept {
    return actual && actual->left == expected.left && actual->top == expected.top &&
        actual->right == expected.right && actual->bottom == expected.bottom;
}

using vn_lab::encoded_block_region;
using vn_lab::exact_encoded_viewport;

// The exact 4:3 source and encoded canvas from the Windows pointer lab.
static_assert(equals(exact_encoded_viewport({640, 480}, {1280, 720}), {160, 0, 1120, 720}));
static_assert(equals(encoded_block_region({640, 480}, {1280, 720}, {40, 400, 260, 427}, 16), {208, 592, 560, 656}));
// The source-relative ROI from the padded codec experiment must use the 104-pixel content origin.
static_assert(equals(exact_encoded_viewport({640, 480}, {848, 480}), {104, 0, 744, 480}));
static_assert(equals(encoded_block_region({640, 480}, {848, 480}, {40, 390, 254, 426}, 16), {144, 384, 368, 432}));
// Non-macroblock-aligned padding may be touched by blocks, but the encoded area cannot be exceeded.
static_assert(equals(encoded_block_region({640, 480}, {790, 480}, {0, 0, 640, 480}, 16), {64, 0, 720, 480}));
static_assert(equals(encoded_block_region({640, 480}, {848, 480}, {0, 0, 640, 480}, 64), {64, 0, 768, 480}));
static_assert(!exact_encoded_viewport({640, 480}, {641, 480}));
static_assert(!exact_encoded_viewport({640, 481}, {1280, 720}));
static_assert(!exact_encoded_viewport({640, 480}, {0, 720}));
static_assert(!encoded_block_region({640, 480}, {848, 480}, {0, 0, 641, 480}, 16));
static_assert(!encoded_block_region({640, 480}, {848, 480}, {20, 30, 20, 40}, 16));
static_assert(!encoded_block_region({640, 480}, {848, 480}, {20, 30, 40, 60}, 24));

}

int main() {
    std::puts("encoded geometry: 12 assertions passed");
}
