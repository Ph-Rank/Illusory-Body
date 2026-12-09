// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "DialoguePreprocess.h"

#include <array>

namespace VnDialogue {

enum class Layout { Adv, Nvl, Choices };
enum class Outcome { UnsupportedGeometry, InexactPointGrid, DenseInk, TooManyLines, InsufficientEvidence, Single, Ambiguous };

struct Candidate {
    Layout layout;
    std::array<int, 4> sourcePixels;
    std::size_t lineCount;
};

struct Proposal {
    Outcome outcome;
    std::vector<Candidate> candidates;
    int sampleGridScale = 1;
};

// BGRA8, top-down. Rectangles are half-open source pixels. Unsupported geometry or
// an incomplete buffer returns no proposal. Multiple candidates require a manual choice.
Proposal ProposeDialogueRegions(std::span<const std::uint8_t> bgra, std::size_t rowPitch,
    int width, int height, Polarity polarity);

}
