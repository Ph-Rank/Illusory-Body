# SPDX-License-Identifier: GPL-3.0-only
"""Conservative selected-frame regions for light dialogue glyphs in a VN screenshot."""

from dataclasses import dataclass
from collections import Counter
from copy import deepcopy
from itertools import combinations
import json
import math
from pathlib import Path

import numpy as np
from PIL import Image


@dataclass(frozen=True)
class Box:
    left: int
    top: int
    right: int
    bottom: int

    @property
    def width(self):
        return self.right - self.left

    @property
    def height(self):
        return self.bottom - self.top

    @property
    def area(self):
        return self.width * self.height

    @property
    def y(self):
        return (self.top + self.bottom) * .5

    @property
    def x(self):
        return (self.left + self.right) * .5

    def pixels(self):
        return [self.left, self.top, self.right, self.bottom]

    def clip(self, width, height):
        return Box(max(0, self.left), max(0, self.top), min(self.right, width), min(self.bottom, height))

    def grow(self, x, y):
        return Box(self.left - x, self.top - y, self.right + x, self.bottom + y)


def envelope(boxes):
    return Box(min(box.left for box in boxes), min(box.top for box in boxes),
               max(box.right for box in boxes), max(box.bottom for box in boxes))


def overlap(a, b):
    return max(0, min(a.right, b.right) - max(a.left, b.left)) * max(0, min(a.bottom, b.bottom) - max(a.top, b.top))


def integral(data):
    dtype = np.float64 if np.issubdtype(data.dtype, np.floating) else np.int64
    return np.pad(data, ((1, 0), (1, 0))).cumsum(0, dtype=dtype).cumsum(1, dtype=dtype)


def sum_at(table, box):
    l, t, r, b = box.pixels()
    return float(table[b, r] - table[t, r] - table[b, l] + table[t, l])


def local_sum(gray, radius):
    width = radius * 2 + 1
    table = integral(np.pad(gray, radius, mode="edge"))
    return table[width:, width:] - table[:-width, width:] - table[width:, :-width] + table[:-width, :-width]


LUMA_SCALE = 10000
RADIUS = 4
NEIGHBORHOOD = (RADIUS * 2 + 1) ** 2


def ink_masks(frame: Image.Image, polarity: str):
    rgb = np.asarray(frame.convert("RGB"), dtype=np.int32)
    channel_range = rgb.max(axis=2) - rgb.min(axis=2)
    luma = rgb[..., 0] * 2126 + rgb[..., 1] * 7152 + rgb[..., 2] * 722
    if polarity == "dark":
        luma = 255 * LUMA_SCALE - luma
    scaled_average = local_sum(luma, RADIUS)
    prominence = luma * NEIGHBORHOOD - scaled_average
    neutral = (channel_range <= 59) | (channel_range * (100 * LUMA_SCALE) <= luma * 37)
    if polarity == "dark":
        # Allow darker saturated ink over bright backgrounds when the ink itself
        # increases local chroma. The light preset keeps the neutral-ink gate.
        new_chroma = channel_range * NEIGHBORHOOD - local_sum(channel_range, RADIUS)
        neutral |= ((new_chroma >= 24 * NEIGHBORHOOD) & (prominence >= 24 * LUMA_SCALE * NEIGHBORHOOD)
                    & (scaled_average <= 150 * LUMA_SCALE * NEIGHBORHOOD))
    ink = (luma >= 71 * LUMA_SCALE) & (prominence >= 17 * LUMA_SCALE * NEIGHBORHOOD) & neutral
    return ink, ink & (prominence >= 32 * LUMA_SCALE * NEIGHBORHOOD)


def blobs(mask, max_stroke):
    edges = np.diff(np.pad(mask, ((0, 0), (1, 1))).astype(np.int8), axis=1)
    y, starts = np.nonzero(edges == 1)
    _, ends = np.nonzero(edges == -1)
    parent = list(range(len(starts)))

    def root(node):
        while node != parent[node]:
            parent[node] = parent[parent[node]]
            node = parent[node]
        return node

    recent_start, recent_end, current_start = 0, 0, 0
    current_y = -10
    for index, (row, left, right) in enumerate(zip(y, starts, ends, strict=True)):
        if current_y != row:
            recent_start, recent_end = (current_start, index) if current_y == row - 1 else (index, index)
            current_start, current_y = index, row
        while recent_start < recent_end and ends[recent_start] < left:
            recent_start += 1
        for peer in range(recent_start, recent_end):
            if starts[peer] > right:
                break
            parent[root(index)] = root(peer)

    result = {}
    for index, (row, left, right) in enumerate(zip(y, starts, ends, strict=True)):
        key = root(index)
        if key not in result:
            result[key] = [left, row, right, row + 1, right - left]
        else:
            group = result[key]
            group[0], group[2] = min(group[0], left), max(group[2], right)
            group[3] = row + 1
            group[4] += right - left
    return [Box(*map(int, bounds[:4])) for bounds in result.values()
            if 2 <= bounds[2] - bounds[0] <= max_stroke and 3 <= bounds[3] - bounds[1] <= max_stroke
            and 5 <= bounds[4] and bounds[3] - bounds[1] <= 4 * (bounds[2] - bounds[0])
            and bounds[2] - bounds[0] <= 5 * (bounds[3] - bounds[1])]


@dataclass(frozen=True)
class Line:
    box: Box
    components: int
    score: float
    height: float
    ink: float
    clutter: float
    repeated_shape: float


def contiguous(strokes, gap):
    groups = []
    last = -1
    for stroke in sorted(strokes, key=lambda box: box.left):
        if not groups or stroke.left - last > gap:
            groups.append([])
            last = stroke.right
        groups[-1].append(stroke)
        last = max(last, stroke.right)
    return groups


def line_candidates(strokes, mask, strong, width, height):
    on, emphatic = integral(mask), integral(strong)
    strokes = sorted(strokes, key=lambda box: box.y)
    centers = np.array([stroke.y for stroke in strokes])
    observed = set()
    rows = []
    for stroke in strokes:
        # The text line is horizontal. CJK components can have detached strokes and
        # broad height variation within one line, so group approximate centers first.
        allowance = min(7, max(2.5, .4 * stroke.height))
        first = centers.searchsorted(stroke.y - allowance)
        last = centers.searchsorted(stroke.y + allowance, side="right")
        peers = [peer for peer in strokes[first:last] if .45 * stroke.height <= peer.height <= stroke.height * 2.1]
        for group in contiguous(peers, min(35, max(13, .026 * width, 2.6 * stroke.height))):
            if len(group) < 5:
                continue
            box = envelope(group)
            if box in observed or box.width < max(35, width * .042, 3.1 * box.height):
                continue
            observed.add(box)
            span = max(2, round(box.height * .65))
            around = box.grow(span, span).clip(width, height)
            coverage = sum_at(on, box) / box.area
            clear = sum_at(emphatic, box) / box.area
            clutter = (sum_at(on, around) - sum_at(on, box)) / (around.area - box.area)
            if not .15 <= coverage <= .75 or clear < .073 or clutter > .105 or coverage < 3.0 * clutter:
                continue
            aligned_heights = np.array([mark.height for mark in group])
            regular_height = float(np.median(aligned_heights))
            recurring = Counter((mark.width, mark.height,
                                 np.packbits(mask[mark.top:mark.bottom, mark.left:mark.right]).tobytes())
                                for mark in group if mark.height >= regular_height * .75)
            dominance = max(recurring.values()) / sum(recurring.values())
            if dominance > .49:
                continue
            score = (clear + .09 * min(len(group), 12) / 12 + .06 * max(0, 1 - 10 * clutter))
            rows.append(Line(box, len(group), score, regular_height, clear, clutter, dominance))

    unique = []
    for line in sorted(rows, key=lambda item: item.score * min(1., item.box.width / (width * .19)), reverse=True):
        if any(overlap(line.box, other.box) >= .40 * min(line.box.area, other.box.area) for other in unique):
            continue
        unique.append(line)
    return sorted(unique, key=lambda item: item.box.y)


def close_aligned(a, b, width, max_gap):
    gap = b.box.top - a.box.bottom
    scale = max(a.box.height, b.box.height)
    return (max(1, .17 * scale) <= gap <= max_gap and .50 <= a.height / b.height <= 2.0
            and (abs(a.box.left - b.box.left) <= max(11, width * .027) or abs(a.box.x - b.box.x) <= width * .045))


def collect(lines, width, height):
    sequences = []
    for a, b in combinations(lines, 2):
        if not close_aligned(a, b, width, height * .10):
            continue
        expected = b.box.y - a.box.y
        chain = [a, b]
        for candidate in lines:
            last = chain[-1]
            if not close_aligned(last, candidate, width, height * .10):
                continue
            distance = candidate.box.y - last.box.y
            if abs(expected - distance) <= max(4, expected * .28):
                chain.append(candidate)
        box = envelope([item.box for item in chain])
        choice_height = box.top >= height * .25 and box.bottom <= height * .74 and box.height <= height * .28
        centered = abs(box.x - .5 * width) <= .10 * width and box.width <= .34 * width
        if box.top >= height * .57:
            layout = "adv"
        elif choice_height and centered:
            layout = "choices"
        elif len(chain) >= 3 and box.height >= height * .13:
            layout = "nvl"
        elif choice_height:
            layout = "choices"
        else:
            continue
        # Spare short clusters of menu text and geometric artwork repeated at low contrast.
        if min(item.components for item in chain) < 5 or np.mean([item.ink for item in chain]) < .11:
            continue
        sequences.append((layout, chain, box))
    selected = []
    for layout, chain, box in sorted(sequences, key=lambda item: (-len(item[1]),
                                                                  -sum(line.score for line in item[1]))):
        if any(overlap(box, previous) >= .36 * min(box.area, previous.area) for _, _, previous in selected):
            continue
        selected.append((layout, chain, box))
    return selected


def suggest_baseline(frame: Image.Image, polarity: str = "light") -> dict:
    if polarity not in ("light", "dark"):
        raise ValueError("Unknown text polarity")
    width, height = frame.size
    if min(width, height) < 200 or max(width, height) > 1920:
        return {"reason": "unsupported geometry", "proposal": None, "candidates": []}
    glyph, emphatic = ink_masks(frame, polarity)
    if glyph.mean() > .29:
        return {"reason": "dense glyph-like texture", "proposal": None, "candidates": []}
    strokes = blobs(glyph, min(37, max(23, height // 31)))
    if len(strokes) > width * height * .003:
        return {"reason": "dense glyph-like texture", "proposal": None, "candidates": [], "stroke_count": len(strokes)}
    lines = line_candidates(strokes, glyph, emphatic, width, height)
    if len(lines) > 18:
        return {"reason": "dense unstructured line candidates", "proposal": None, "candidates": [], "line_count": len(lines)}
    options = []
    for layout, chain, box in collect(lines, width, height):
        typical = float(np.median([line.height for line in chain]))
        largest = max(line.box.height for line in chain)
        # Keep space for detached CJK punctuation that narrowly misses the stroke gate.
        margin = min(32, max(7, math.ceil(typical * 1.15), math.ceil(largest * .90)))
        region = box.grow(margin, max(5, round(largest * .55))).clip(width, height)
        options.append({"layout": layout, "box": region.pixels(),
                        "normalized": [region.left / width, region.top / height, region.right / width, region.bottom / height],
                        "lines": len(chain), "area_share": region.area / (width * height),
                        "detected_lines": [{"box": line.box.pixels(), "components": line.components,
                                            "ink_share": line.ink, "collar_ink_share": line.clutter,
                                            "dominant_component_shape_share": line.repeated_shape} for line in chain]})
    reason = ("stable candidate" if len(options) == 1 else "separate text groups" if options
              else "insufficient repeated horizontal glyph evidence")
    return {"reason": reason, "proposal": options[0] if len(options) == 1 else None, "candidates": options,
            "stroke_count": len(strokes), "line_count": len(lines), "line_boxes": [line.box.pixels() for line in lines]}


def extend_rows(proposal, size):
    result = deepcopy(proposal)
    other_lines = [Box(*value) for value in result.get("line_boxes", [])]
    width, height = size
    for candidate in result["candidates"]:
        detected = [Box(*line["box"]) for line in candidate["detected_lines"]]
        fragments = []
        for line in detected:
            for other in other_lines:
                span = max(line.height, other.height)
                gap = max(other.left - line.right, line.left - other.right, 0)
                adjacent_line_support = any(
                    min(other.right, witness.right) - max(other.left, witness.left) >= .25 * other.width
                    for witness in detected if witness != line
                )
                reaches_fragment = gap <= .5 * span or (adjacent_line_support and gap <= 4 * span)
                if (abs(line.y - other.y) <= max(2, .25 * span) and min(line.height, other.height) >= .62 * span
                        and reaches_fragment):
                    fragments.append(other)
        observed = envelope(detected + fragments)
        margin = min(40, max(9, math.ceil(1.70 * max(line.height for line in detected))))
        before = Box(*candidate["box"])
        updated = envelope([before, Box(observed.left - margin, before.top,
                                        observed.right + margin, before.bottom)]).clip(width, height)
        candidate["box"] = updated.pixels()
        candidate["normalized"] = [updated.left / width, updated.top / height, updated.right / width, updated.bottom / height]
        candidate["area_share"] = updated.area / (width * height)
    return result


def exact_point_proposal(frame, polarity):
    width, height = frame.size
    if min(width, height) < 400 or max(width, height) > 1920 or width % 2 or height % 2:
        return None
    rgb = np.asarray(frame.convert("RGB"), dtype=np.uint8)
    half = rgb[::2, ::2]
    differences = sum(np.count_nonzero(np.any(half != rgb[y::2, x::2], axis=2))
                      for x, y in ((1, 0), (0, 1), (1, 1)))
    if differences:
        if differences <= .002 * 3 * half.shape[0] * half.shape[1]:
            return {"reason": "inexact duplicated pixel grid", "proposal": None, "candidates": [],
                    "mismatched_pixel_pairs": int(differences)}
        return None

    result = suggest_baseline(Image.fromarray(half), polarity)
    result["exact_duplicated_pixel_scale"] = 2

    def scaled(box):
        return [axis * 2 for axis in box]

    if "line_boxes" in result:
        result["line_boxes"] = [scaled(box) for box in result["line_boxes"]]
    for candidate in result["candidates"]:
        candidate["box"] = scaled(candidate["box"])
        for line in candidate["detected_lines"]:
            line["box"] = scaled(line["box"])
    return result


def suggest(frame: Image.Image, polarity: str = "light") -> dict:
    if polarity not in ("light", "dark"):
        raise ValueError("Unknown text polarity")
    point = exact_point_proposal(frame, polarity)
    return extend_rows(point if point is not None else suggest_baseline(frame, polarity), frame.size)


if __name__ == "__main__":
    import argparse

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("frame", type=Path, help="Selected screenshot or source frame")
    parser.add_argument("--polarity", choices=("light", "dark"), default="light")
    args = parser.parse_args()
    with Image.open(args.frame) as frame:
        result = suggest(frame, args.polarity)
    print(json.dumps(result, indent=2))
