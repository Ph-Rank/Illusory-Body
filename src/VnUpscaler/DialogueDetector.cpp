// SPDX-License-Identifier: GPL-3.0-only
#include "DialogueDetector.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>

namespace VnDialogue {
namespace {

struct Box {
    int left, top, right, bottom;

    int Width() const noexcept { return right - left; }
    int Height() const noexcept { return bottom - top; }
    int Area() const noexcept { return Width() * Height(); }
    double CenterX() const noexcept { return (left + right) * .5; }
    double CenterY() const noexcept { return (top + bottom) * .5; }
    std::array<int, 4> Pixels() const noexcept { return {left, top, right, bottom}; }
    void Include(Box other) noexcept {
        left = std::min(left, other.left);
        top = std::min(top, other.top);
        right = std::max(right, other.right);
        bottom = std::max(bottom, other.bottom);
    }
    Box Expanded(int x, int y, int width, int height) const noexcept {
        return {std::max(0, left - x), std::max(0, top - y), std::min(width, right + x), std::min(height, bottom + y)};
    }
    Box Scaled(int scale) const noexcept { return {left * scale, top * scale, right * scale, bottom * scale}; }
};

int Intersection(Box a, Box b) noexcept {
    return std::max(0, std::min(a.right, b.right) - std::max(a.left, b.left))
        * std::max(0, std::min(a.bottom, b.bottom) - std::max(a.top, b.top));
}

int RoundEven(double positive) noexcept {
    const int whole = int(positive);
    const double fraction = positive - whole;
    return whole + (fraction > .5 || (fraction == .5 && whole % 2));
}

struct Run {
    int left, right, y;
    std::uint32_t parent;
};

std::uint32_t Root(std::vector<Run>& runs, std::uint32_t index) noexcept {
    while (runs[index].parent != index) {
        runs[index].parent = runs[runs[index].parent].parent;
        index = runs[index].parent;
    }
    return index;
}

std::vector<Box> Strokes(std::span<const std::uint8_t> mask, int width, int height, int maximum) {
    std::vector<Run> runs;
    std::size_t prior = 0;
    for (int y = 0; y < height; ++y) {
        const auto row = mask.subspan(std::size_t(y) * width, std::size_t(width));
        const auto end = runs.size();
        int x = 0;
        while (x < width) {
            if (!(row[x] & 1)) {
                ++x;
                continue;
            }
            const int left = x++;
            while (x < width && (row[x] & 1)) ++x;
            const auto node = std::uint32_t(runs.size());
            runs.push_back({left, x, y, node});
            while (prior < end && runs[prior].right < left) ++prior;
            for (auto candidate = prior; candidate < end && runs[candidate].left <= x; ++candidate) {
                runs[Root(runs, node)].parent = Root(runs, std::uint32_t(candidate));
            }
        }
        prior = end;
    }

    struct Component { Box box; int ink; };
    constexpr auto absent = std::numeric_limits<std::uint32_t>::max();
    std::vector<std::uint32_t> slot(runs.size(), absent);
    std::vector<Component> components;
    for (std::size_t index = 0; index < runs.size(); ++index) {
        auto& where = slot[Root(runs, std::uint32_t(index))];
        const auto [left, right, y, parent] = runs[index];
        const Box bounds{left, y, right, y + 1};
        if (where == absent) {
            where = std::uint32_t(components.size());
            components.push_back({bounds, bounds.Width()});
        } else {
            components[where].box.Include(bounds);
            components[where].ink += bounds.Width();
        }
    }

    std::vector<Box> result;
    for (const auto& [box, ink] : components) {
        const int w = box.Width(), h = box.Height();
        if (w >= 2 && w <= maximum && h >= 3 && h <= maximum && ink >= 5 && h <= 4 * w && w <= 5 * h) {
            result.push_back(box);
        }
    }
    return result;
}

struct Counts {
    int ink = 0;
    int strong = 0;
};

class Integral {
public:
    Integral(std::span<const std::uint8_t> mask, int width, int height)
        : _step(width + 1), _table(std::size_t(_step) * (height + 1)) {
        for (int y = 1; y <= height; ++y) {
            const auto* input = mask.data() + std::size_t(y - 1) * width;
            const auto* prior = _table.data() + std::size_t(y - 1) * _step;
            auto* current = _table.data() + std::size_t(y) * _step;
            Counts sum;
            for (int x = 1; x <= width; ++x) {
                const auto flags = input[x - 1];
                sum.ink += (flags & 1);
                sum.strong += (flags >> 1);
                current[x] = {prior[x].ink + sum.ink, prior[x].strong + sum.strong};
            }
        }
    }

    Counts At(Box box) const noexcept {
        const auto* bottom = _table.data() + std::size_t(box.bottom) * _step;
        const auto* top = _table.data() + std::size_t(box.top) * _step;
        return {bottom[box.right].ink - top[box.right].ink - bottom[box.left].ink + top[box.left].ink,
                bottom[box.right].strong - top[box.right].strong - bottom[box.left].strong + top[box.left].strong};
    }

private:
    int _step;
    std::vector<Counts> _table;
};

struct Line {
    Box box;
    double score;
    double medianHeight;
    double strongShare;
};

template<class T>
double Median(std::vector<T>& values) {
    std::sort(values.begin(), values.end());
    return (values[values.size() / 2] + values[(values.size() - 1) / 2]) * .5;
}

std::string Shape(std::span<const std::uint8_t> mask, int width, Box box) {
    std::string signature;
    signature.reserve(std::size_t(box.Area()) + 2);
    signature.push_back(char(box.Width()));
    signature.push_back(char(box.Height()));
    for (int y = box.top; y < box.bottom; ++y) {
        const auto row = mask.subspan(std::size_t(y) * width + box.left, std::size_t(box.Width()));
        for (auto flags : row) signature.push_back(char(flags & 1));
    }
    return signature;
}

bool ContainsRepeatingMarks(std::span<const Box> group, std::span<const std::uint8_t> mask,
    int width, double medianHeight) {
    std::map<std::string, int> shapeCounts;
    int shapes = 0, maxCount = 0;
    for (const auto& mark : group) {
        if (mark.Height() >= medianHeight * .75) {
            ++shapes;
            maxCount = std::max(maxCount, ++shapeCounts[Shape(mask, width, mark)]);
        }
    }
    return double(maxCount) / shapes > .49;
}

std::vector<Line> Lines(std::vector<Box>& strokes, std::span<const std::uint8_t> mask, int width, int height) {
    const Integral table(mask, width, height);
    std::stable_sort(strokes.begin(), strokes.end(), [](Box a, Box b) { return a.CenterY() < b.CenterY(); });
    std::set<std::array<int, 4>> observed;
    std::vector<Line> candidates;
    std::vector<Box> peers;
    std::vector<int> heights;
    for (const Box stroke : strokes) {
        const double allowance = std::clamp(.4 * stroke.Height(), 2.5, 7.0);
        const auto first = std::lower_bound(strokes.begin(), strokes.end(), stroke.CenterY() - allowance,
            [](Box box, double y) { return box.CenterY() < y; });
        const auto last = std::upper_bound(first, strokes.end(), stroke.CenterY() + allowance,
            [](double y, Box box) { return y < box.CenterY(); });
        peers.clear();
        for (auto ptr = first; ptr != last; ++ptr) {
            if (ptr->Height() >= .45 * stroke.Height() && ptr->Height() <= stroke.Height() * 2.1) {
                peers.push_back(*ptr);
            }
        }
        std::stable_sort(peers.begin(), peers.end(), [](Box a, Box b) { return a.left < b.left; });
        const double gap = std::min(35.0, std::max({13.0, .026 * width, 2.6 * stroke.Height()}));
        for (std::size_t start = 0; start < peers.size();) {
            Box box = peers[start];
            auto end = start + 1;
            while (end < peers.size() && peers[end].left - box.right <= gap) box.Include(peers[end++]);
            const auto group = std::span(peers).subspan(start, end - start);
            start = end;
            if (group.size() < 5 || box.Width() < std::max({35.0, width * .042, 3.1 * box.Height()}) ||
                !observed.insert(box.Pixels()).second) {
                continue;
            }
            const int margin = std::max(2, RoundEven(box.Height() * .65));
            const Box around = box.Expanded(margin, margin, width, height);
            const Counts inner = table.At(box), outer = table.At(around);
            const double fill = double(inner.ink) / box.Area();
            const double clear = double(inner.strong) / box.Area();
            const double clutter = double(outer.ink - inner.ink) / (around.Area() - box.Area());
            if (fill < .15 || fill > .75 || clear < .073 || clutter > .105 || fill < 3.0 * clutter) continue;

            heights.clear();
            for (Box mark : group) heights.push_back(mark.Height());
            const double typical = Median(heights);
            if (ContainsRepeatingMarks(group, mask, width, typical)) continue;
            const double score = (clear + .09 * double(std::min(group.size(), std::size_t(12))) / 12
                                  + .06 * std::max(0.0, 1 - 10 * clutter));
            candidates.push_back({box, score, typical, clear});
        }
    }

    const auto score = [width](const Line& line) { return line.score * std::min(1.0, line.box.Width() / (width * .19)); };
    std::stable_sort(candidates.begin(), candidates.end(), [&](const Line& a, const Line& b) { return score(a) > score(b); });
    std::vector<Line> result;
    for (const auto& line : candidates) {
        if (std::ranges::none_of(result, [&](const Line& other) {
            return Intersection(line.box, other.box) >= .40 * std::min(line.box.Area(), other.box.Area());
        })) {
            result.push_back(line);
            if (result.size() > 18) return result;
        }
    }
    std::stable_sort(result.begin(), result.end(), [](const Line& a, const Line& b) {
        return a.box.CenterY() < b.box.CenterY();
    });
    return result;
}

bool Aligned(const Line& first, const Line& second, int width, int height) noexcept {
    const int gap = second.box.top - first.box.bottom;
    const int scale = std::max(first.box.Height(), second.box.Height());
    const double hRatio = first.medianHeight / second.medianHeight;
    return gap >= std::max(1.0, .17 * scale) && gap <= .10 * height && hRatio >= .5 && hRatio <= 2.0
        && (std::abs(first.box.left - second.box.left) <= std::max(11.0, width * .027)
            || std::abs(first.box.CenterX() - second.box.CenterX()) <= width * .045);
}

struct Sequence {
    Layout layout;
    Box bounds;
    std::vector<const Line*> lines;
    double score;
};

std::vector<Sequence> Sequences(const std::vector<Line>& lines, int width, int height) {
    std::vector<Sequence> possible;
    for (auto first = lines.begin(); first != lines.end(); ++first) {
        for (auto second = first + 1; second != lines.end(); ++second) {
            if (!Aligned(*first, *second, width, height)) continue;
            std::vector chain{&*first, &*second};
            const double expected = second->box.CenterY() - first->box.CenterY();
            for (const Line& candidate : lines) {
                const auto* last = chain.back();
                const double distance = candidate.box.CenterY() - last->box.CenterY();
                if (Aligned(*last, candidate, width, height) && std::abs(expected - distance) <= std::max(4.0, expected * .28)) {
                    chain.push_back(&candidate);
                }
            }
            Box extent = first->box;
            double strength = 0.0, score = 0.0;
            for (const auto* line : chain) {
                extent.Include(line->box);
                strength += line->strongShare;
                score += line->score;
            }
            if (strength / double(chain.size()) < .11) continue;
            const bool choiceHeight = extent.top >= .25 * height && extent.bottom <= .74 * height
                && extent.Height() <= .28 * height;
            const bool centered = std::abs(extent.CenterX() - .5 * width) <= .10 * width && extent.Width() <= .34 * width;
            Layout layout;
            if (extent.top >= .57 * height) layout = Layout::Adv;
            else if (choiceHeight && centered) layout = Layout::Choices;
            else if (chain.size() >= 3 && extent.Height() >= .13 * height) layout = Layout::Nvl;
            else if (choiceHeight) layout = Layout::Choices;
            else continue;
            possible.push_back({layout, extent, std::move(chain), score});
        }
    }
    std::stable_sort(possible.begin(), possible.end(), [](const Sequence& a, const Sequence& b) {
        return std::tuple{a.lines.size(), a.score} > std::tuple{b.lines.size(), b.score};
    });
    std::vector<Sequence> result;
    for (auto& sequence : possible) {
        if (std::ranges::none_of(result, [&](const Sequence& other) {
            return Intersection(sequence.bounds, other.bounds) >= .36 * std::min(sequence.bounds.Area(), other.bounds.Area());
        })) result.push_back(std::move(sequence));
    }
    return result;
}

Box ExpandDialogueLineEnds(Box draft, const Sequence& sequence, std::span<const Line> lines,
    int imageWidth, int gridScale, int largestHeight) noexcept {
    Box observed = sequence.bounds.Scaled(gridScale);
    for (const auto* selected : sequence.lines) {
        const Box line = selected->box.Scaled(gridScale);
        for (const auto& candidate : lines) {
            const Box fragment = candidate.box.Scaled(gridScale);
            const int span = std::max(line.Height(), fragment.Height());
            const int gap = std::max({0, fragment.left - line.right, line.left - fragment.right});
            if (std::abs(line.CenterY() - fragment.CenterY()) > std::max(2.0, .25 * span)
                || std::min(line.Height(), fragment.Height()) < .62 * span || gap > 4 * span) {
                continue;
            }
            // A wider gap is treated as part of the same line only while another
            // accepted row backs at least a quarter of the fragment's width.
            if (gap <= .5 * span || std::ranges::any_of(sequence.lines, [&](const Line* witness) {
                const Box support = witness->box.Scaled(gridScale);
                return support.Pixels() != line.Pixels()
                    && std::min(fragment.right, support.right) - std::max(fragment.left, support.left)
                       >= .25 * fragment.Width();
            })) {
                observed.Include(fragment);
            }
        }
    }
    const int margin = std::clamp(int(std::ceil(1.70 * (largestHeight * gridScale))), 9, 40);
    draft.left = std::max(0, std::min(draft.left, observed.left - margin));
    draft.right = std::min(imageWidth, std::max(draft.right, observed.right + margin));
    return draft;
}

enum class Grid { Native, Exact2x, Nearly2x };

bool SameColor(const std::uint8_t* a, const std::uint8_t* b) noexcept {
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2];
}

Grid CheckGrid(std::span<const std::uint8_t> bgra, std::size_t pitch, int w, int h) noexcept {
    if (w < 400 || h < 400 || w % 2 || h % 2) return Grid::Native;
    const int mismatchLimit = (w / 2) * (h / 2) * 3 / 500;
    int different = 0;
    for (int y = 0; y < h; y += 2) {
        const auto* first = bgra.data() + std::size_t(y) * pitch;
        const auto* second = first + pitch;
        for (int x = 0; x < w; x += 2) {
            const auto* reference = first + 4 * x;
            const auto* next = second + 4 * x;
            different += !SameColor(reference, reference + 4);
            different += !SameColor(reference, next);
            different += !SameColor(reference, next + 4);
            if (different > mismatchLimit) return Grid::Native;
        }
    }
    return different ? Grid::Nearly2x : Grid::Exact2x;
}

Proposal Analyze(std::span<const std::uint8_t> bgra, std::size_t rowPitch,
    int width, int height, Polarity polarity, int gridScale) {
    const auto mask = BuildInkMask(bgra, width, height, rowPitch, polarity);
    const auto ink = std::ranges::count_if(mask, [](auto flags) { return flags & 1; });
    if (double(ink) / double(mask.size()) > .29) return {Outcome::DenseInk, {}, gridScale};
    auto marks = Strokes(mask, width, height, std::clamp(height / 31, 23, 37));
    if (double(marks.size()) > width * height * .003) return {Outcome::DenseInk, {}, gridScale};
    if (marks.empty()) return {Outcome::InsufficientEvidence, {}, gridScale};
    const auto lines = Lines(marks, mask, width, height);
    if (lines.size() > 18) return {Outcome::TooManyLines, {}, gridScale};

    std::vector<Candidate> candidates;
    for (const auto& sequence : Sequences(lines, width, height)) {
        std::vector<double> heights;
        int largest = 0;
        for (const Line* line : sequence.lines) {
            heights.push_back(line->medianHeight);
            largest = std::max(largest, line->box.Height());
        }
        const double typical = Median(heights);
        const int horizontal = std::min(32, std::max({7, int(std::ceil(typical * 1.15)), int(std::ceil(largest * .90))}));
        const int vertical = std::max(5, RoundEven(largest * .55));
        const Box draft = sequence.bounds.Expanded(horizontal, vertical, width, height).Scaled(gridScale);
        const Box bounds = ExpandDialogueLineEnds(draft, sequence, lines, width * gridScale, gridScale, largest);
        candidates.push_back({sequence.layout, bounds.Pixels(), sequence.lines.size()});
    }
    const Outcome outcome = candidates.empty() ? Outcome::InsufficientEvidence
        : candidates.size() == 1 ? Outcome::Single : Outcome::Ambiguous;
    return {outcome, std::move(candidates), gridScale};
}

}

Proposal ProposeDialogueRegions(std::span<const std::uint8_t> bgra, std::size_t rowPitch,
    int width, int height, Polarity polarity) {
    if (width < 200 || height < 200 || width > 1920 || height > 1920 ||
        rowPitch < std::size_t(width) * 4 || bgra.size() / rowPitch < std::size_t(height)) {
        return {Outcome::UnsupportedGeometry, {}};
    }
    switch (CheckGrid(bgra, rowPitch, width, height)) {
    case Grid::Native:
        return Analyze(bgra, rowPitch, width, height, polarity, 1);
    case Grid::Nearly2x:
        return {Outcome::InexactPointGrid, {}};
    case Grid::Exact2x:
        break;
    }
    // Every aligned 2x2 block had the same RGB codes. Recover its logical image,
    // using a quarter-size input and mapping all detected coordinates back.
    const int logicalWidth = width / 2, logicalHeight = height / 2;
    const auto logicalPitch = std::size_t(logicalWidth) * 4;
    std::vector<std::uint8_t> logical(logicalPitch * logicalHeight);
    for (int y = 0; y < logicalHeight; ++y) {
        const auto* from = bgra.data() + std::size_t(y) * 2 * rowPitch;
        auto* to = logical.data() + std::size_t(y) * logicalPitch;
        for (int x = 0; x < logicalWidth; ++x) std::copy_n(from + 8 * x, 4, to + 4 * x);
    }
    return Analyze(logical, logicalPitch, logicalWidth, logicalHeight, polarity, 2);
}

}
