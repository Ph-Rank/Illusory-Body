// SPDX-License-Identifier: GPL-3.0-only
#include "DialogueDetector.h"

#include <charconv>
#include <chrono>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {

int Number(std::string_view text) {
    int result = 0;
    const char* limit = text.data() + text.size();
    const auto [end, status] = std::from_chars(text.data(), limit, result);
    if (end != limit || status != std::errc() || result <= 0) throw std::invalid_argument("Invalid dimension or pitch");
    return result;
}

std::string_view Name(VnDialogue::Layout layout) {
    switch (layout) {
    case VnDialogue::Layout::Adv: return "adv";
    case VnDialogue::Layout::Nvl: return "nvl";
    case VnDialogue::Layout::Choices: return "choices";
    }
    throw std::logic_error("Unhandled layout");
}

std::string_view Reason(VnDialogue::Outcome outcome) {
    switch (outcome) {
    case VnDialogue::Outcome::UnsupportedGeometry: return "unsupported geometry";
    case VnDialogue::Outcome::InexactPointGrid: return "inexact duplicated pixel grid";
    case VnDialogue::Outcome::DenseInk: return "dense glyph-like texture";
    case VnDialogue::Outcome::TooManyLines: return "dense unstructured line candidates";
    case VnDialogue::Outcome::InsufficientEvidence: return "insufficient repeated horizontal glyph evidence";
    case VnDialogue::Outcome::Single: return "stable candidate";
    case VnDialogue::Outcome::Ambiguous: return "separate text groups";
    }
    throw std::logic_error("Unhandled outcome");
}

void PrintProposal(const VnDialogue::Proposal& proposal, double milliseconds) {
    std::cout << "{\"reason\":\"" << Reason(proposal.outcome) << "\",\"cpu_ms\":" << milliseconds
              << ",\"point_scale\":" << proposal.sampleGridScale << ",\"candidates\":[";
    const char* separator = "";
    for (const auto& candidate : proposal.candidates) {
        const auto& box = candidate.sourcePixels;
        std::cout << separator << "{\"layout\":\"" << Name(candidate.layout) << "\",\"box\":["
                  << box[0] << ',' << box[1] << ',' << box[2] << ',' << box[3] << "],\"lines\":"
                  << candidate.lineCount << '}';
        separator = ",";
    }
    std::cout << "]}\n";
}

}

int main(int argc, char** argv) {
    if (argc != 7) {
        std::cerr << "Usage: DialoguePreprocess <W> <H> <row pitch> <light|dark> <input.bgra> <output.mask|--detect>\n";
        return 2;
    }
    try {
        const int width = Number(argv[1]), height = Number(argv[2]), pitch = Number(argv[3]);
        const bool detect = std::string_view(argv[6]) == "--detect";
        if ((!detect && (width > 1920 || height > 1920)) || width > 4096 || height > 4096 ||
            pitch < 4 * width || pitch > 16384) {
            throw std::invalid_argument("Dimension or row pitch exceeds fixture limits");
        }
        const std::string_view mode = argv[4];
        if (mode != "light" && mode != "dark") throw std::invalid_argument("Unknown polarity");
        const auto polarity = mode == "dark" ? VnDialogue::Polarity::Dark : VnDialogue::Polarity::Light;
        if (detect && (width < 200 || height < 200 || width > 1920 || height > 1920)) {
            PrintProposal(VnDialogue::ProposeDialogueRegions({}, pitch, width, height, polarity), 0);
            return 0;
        }
        std::vector<std::uint8_t> bgra(std::size_t(pitch) * height);
        std::ifstream input(argv[5], std::ios::binary);
        if (!input.read(reinterpret_cast<char*>(bgra.data()), std::streamsize(bgra.size())) ||
            input.peek() != std::char_traits<char>::eof()) {
            throw std::invalid_argument("Unexpected BGRA8 frame length");
        }
        const auto start = std::chrono::steady_clock::now();
        if (detect) {
            const auto proposal = VnDialogue::ProposeDialogueRegions(bgra, pitch, width, height, polarity);
            const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start);
            PrintProposal(proposal, elapsed.count());
            return 0;
        }
        const auto mask = VnDialogue::BuildInkMask(bgra, width, height, pitch, polarity);
        const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start);
        std::ofstream output(argv[6], std::ios::binary);
        if (!output.write(reinterpret_cast<const char*>(mask.data()), std::streamsize(mask.size()))) {
            throw std::runtime_error("Cannot write native mask");
        }
        std::cout << elapsed.count() << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
