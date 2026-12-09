# SPDX-License-Identifier: GPL-3.0-only
"""Observe stable dialogue geometry without moving the user's last acknowledged box."""

from dataclasses import dataclass
from statistics import median

import numpy as np

from proposal import Box, envelope, overlap


@dataclass(frozen=True)
class Region:
    box: Box
    layout: str


@dataclass(frozen=True)
class Sample:
    frame_id: int
    time_ms: int
    size: tuple[int, int]
    candidates: tuple[Region, ...]
    strong_ink: np.ndarray | None
    highlights: float


@dataclass(frozen=True)
class Decision:
    selection: Region
    action: str
    reason: str
    pending_samples: int = 0
    proposed: Region | None = None


def iou(a, b):
    return overlap(a, b) / (a.area + b.area - overlap(a, b))


def contains(outer, inner, fraction=.98):
    return overlap(outer, inner) >= inner.area * fraction


def small_extension(current, observed, original):
    if not contains(observed, current, .80):
        return None
    bounds = envelope((current, observed))
    x_margin = max(6, round(original.width * .20))
    y_margin = max(6, round(original.height * .25))
    if bounds.area > original.area * 1.35 or not contains(original.grow(x_margin, y_margin), bounds, 1):
        return None
    return bounds


def median_region(items):
    samples = [item.box.pixels() for item in items]
    return Region(Box(*(round(median(axis)) for axis in zip(*samples, strict=True))), items[0].layout)


def strong_patch(mask, box):
    return mask[box.top:box.bottom, box.left:box.right]


@dataclass
class InkAnchor:
    pixels: np.ndarray
    rows: np.ndarray
    counts: int

    @classmethod
    def from_sample(cls, sample, region):
        if sample.strong_ink is None:
            return None
        pixels = strong_patch(sample.strong_ink, region.box).copy()
        counts = int(np.count_nonzero(pixels))
        if counts < 24:
            return None
        rows = np.count_nonzero(pixels, axis=1) >= max(3, region.box.width // 96)
        return cls(pixels, rows, counts)

    def visible(self, sample, region):
        if sample.strong_ink is None:
            return False
        actual = strong_patch(sample.strong_ink, region.box)
        # One pixel of displacement is ordinary raster/codec variation.
        padded = np.pad(actual, 1)
        near = np.logical_or.reduce(
            [padded[dy:dy + actual.shape[0], dx:dx + actual.shape[1]]
             for dy in range(3) for dx in range(3)]
        )
        if np.count_nonzero(self.pixels & near) >= .24 * self.counts:
            return True
        inside = int(np.count_nonzero(actual[self.rows]))
        if not inside:
            return False
        outside = int(np.count_nonzero(actual[~self.rows]))
        # Retain a fixed row layout even when the words themselves change.
        return inside >= .50 * self.counts and inside >= outside * 2


class Tracker:
    """Advise on geometry. Only an explicitly requested benchmark simulates acceptance."""

    def __init__(self, chosen, mode="guarded", *, simulate_acceptance=False):
        if mode not in ("stateless", "quorum", "guarded"):
            raise ValueError("Unknown tracker mode")
        if chosen.box.left < 0 or chosen.box.top < 0 or chosen.box.width <= 0 or chosen.box.height <= 0:
            raise ValueError("The acknowledged selection must be a visible rectangle")
        self.mode = mode
        self.simulate_acceptance = simulate_acceptance
        self.selection = chosen
        self.initial_box = chosen.box
        self.size = None
        self.anchor = None
        self.pending = []
        self.start = 0
        self.pending_action = ""
        self.last_time = -1
        self.last_frame = -1

    def _keep(self, reason):
        self.pending.clear()
        return Decision(self.selection, "hold", reason)

    def _commit(self, sample, value, action):
        self.pending.clear()
        reason = "persistent evidence" if self.mode != "stateless" else "single-frame result"
        if not self.simulate_acceptance:
            return Decision(self.selection, f"propose {action}", reason, proposed=value)
        self.selection = value
        if action != "refine":
            self.initial_box = value.box
        self.anchor = InkAnchor.from_sample(sample, value)
        return Decision(self.selection, action, reason)

    def _old_present(self, sample, selected):
        if self.anchor and self.anchor.visible(sample, selected):
            return True
        return any(item.layout == selected.layout and contains(selected.box, item.box, .80)
                   for item in sample.candidates)

    def _propose(self, sample, value, action):
        if (not self.pending or self.pending_action != action or value.layout != self.pending[0].layout
                or iou(self.pending[0].box, value.box) < .76):
            self.pending = [value]
            self.pending_action = action
            self.start = sample.time_ms
        else:
            self.pending.append(value)
        if len(self.pending) < 4 or sample.time_ms - self.start < 450:
            return Decision(self.selection, "hold", f"pending {action}", len(self.pending))
        stable = median_region(self.pending)
        if action == "refine":
            stable = Region(envelope((stable.box, self.selection.box)), stable.layout)
        return self._commit(sample, stable, action)

    def step(self, sample):
        if sample.time_ms <= self.last_time or sample.frame_id <= self.last_frame:
            return Decision(self.selection, "hold", "duplicate or out-of-order sample", len(self.pending))
        if sample.time_ms - self.last_time > 375:
            self.pending.clear()
        self.last_time = sample.time_ms
        self.last_frame = sample.frame_id
        if self.size is not None and self.size != sample.size:
            return self._keep("capture geometry changed")
        boxes = (self.selection.box, *(value.box for value in sample.candidates))
        if any(box.width <= 0 or box.height <= 0 or box != box.clip(*sample.size) for box in boxes):
            return self._keep("rectangle outside the observed viewport")
        if sample.strong_ink is not None and sample.strong_ink.shape != sample.size[::-1]:
            return self._keep("ink mask geometry differs")
        if self.size is None:
            self.size = sample.size
            self.anchor = InkAnchor.from_sample(sample, self.selection)
        if self.mode == "guarded" and sample.highlights < 48:
            return self._keep("faded or dark frame")
        if len(sample.candidates) != 1:
            return self._keep("ambiguous observation" if sample.candidates else "no valid observation")
        observed, = sample.candidates
        selected = self.selection
        if self.mode == "stateless":
            return (self._keep("same selection") if selected == observed
                    else self._commit(sample, observed, "retarget"))
        if observed.layout == selected.layout and contains(selected.box, observed.box):
            if self.mode == "guarded" and self.anchor is None:
                self.anchor = InkAnchor.from_sample(sample, selected)
            return self._keep("existing selection covers the observation")
        if self.mode == "quorum":
            return self._propose(sample, observed, "retarget")

        common = overlap(selected.box, observed.box)
        old_visible = self._old_present(sample, selected)
        if old_visible:
            extension = small_extension(selected.box, observed.box, self.initial_box) if observed.layout == selected.layout else None
            if extension and extension != selected.box:
                return self._propose(sample, Region(extension, selected.layout), "refine")
            return self._keep("previous dialogue still visible")
        if self.anchor is None:
            return self._keep("no prior ink anchor")
        if common > .22 * min(selected.box.area, observed.box.area):
            return self._keep("uncertain overlap with previous selection")
        return self._propose(sample, observed, "retarget")
