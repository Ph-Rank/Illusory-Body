// SPDX-License-Identifier: GPL-3.0-only
//! A hook supplies Windows pixel coordinates. A relative raw packet supplies
//! device counts, including direction, but does not include acceleration.
#![forbid(unsafe_code)]

use core::ops::{Add, Sub};

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
pub struct Point {
    pub x: i32,
    pub y: i32,
}

impl Add for Point {
    type Output = Self;
    fn add(self, other: Self) -> Self {
        Self {
            x: self.x.saturating_add(other.x),
            y: self.y.saturating_add(other.y),
        }
    }
}

impl Sub for Point {
    type Output = Self;
    fn sub(self, other: Self) -> Self {
        Self {
            x: self.x.saturating_sub(other.x),
            y: self.y.saturating_sub(other.y),
        }
    }
}

impl Point {
    pub fn size(self) -> i64 {
        i64::from(self.x.unsigned_abs().max(self.y.unsigned_abs()))
    }

    fn reversed(self, counts: Self) -> bool {
        fn axis(a: i32, b: i32) -> bool {
            a.signum() == -b.signum()
        }
        axis(self.x, counts.x) && axis(self.y, counts.y)
    }

    fn agrees(self, counts: Self) -> bool {
        fn axis(pixels: i32, counts: i32) -> bool {
            if counts == 0 {
                return pixels == 0;
            }
            let steps = i64::from(counts).abs();
            let distance = i64::from(pixels).abs();
            (pixels == 0 || pixels.signum() == counts.signum())
                && distance >= steps / 8
                && distance <= 6 * steps + 2
        }
        axis(self.x, counts.x) && axis(self.y, counts.y)
    }
}

/// Each alternate origin is a recently confirmed warp, not a second motion.
#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct Sample {
    pub proposed: Point,
    pub before: Point,
    pub placements: [Point; 3],
    pub valid: u32,
    pub opening: Point,
}

impl Sample {
    /// Offset between the projected displacement and a second validated
    /// origin. Only the adapter's linear-device slot can prove a whole batch.
    pub fn linear_offset(&self, displacement: Point) -> Point {
        // A split batch can report its prefix before the last move. A
        // putative last step of zero cannot prove a second origin.
        if self.valid & (1 << 3) != 0 && self.proposed != self.placements[2] {
            (self.proposed - self.placements[2]) - displacement
        } else {
            Point::default()
        }
    }

    pub fn opening_delta(&self) -> Option<Point> {
        const LINEAR_OPENING: u32 = (1 << 3) | (1 << 5);
        // As with linear_offset, a zero-length tail cannot be evidence
        // that the first packet contains a reversal as well.
        (self.valid & LINEAR_OPENING == LINEAR_OPENING && self.proposed != self.opening)
            .then(|| self.proposed - self.opening)
    }

    /// A single move can cross a placement which cancels one axis
    /// exactly. The other axis must reverse and the device must match
    /// both coordinates from the fresh alternate origin. A batch does
    /// not establish this correspondence for its last report.
    pub fn isolated_reversal(&self, delta: Point, counts: Point) -> bool {
        self.valid & (1 << 4) != 0
            && self.proposed - self.placements[2] == counts
            && ((delta.x == 0 && delta.y != 0 && delta.y.signum() == -counts.y.signum())
                || (delta.y == 0 && delta.x != 0 && delta.x.signum() == -counts.x.signum()))
    }

    // Only the fresh enhanced-precision origin can explain a movement
    // perpendicular to a single device report. Require the entire stray
    // component to equal the placement and leave the moving axis intact.
    pub fn perpendicular_step(&self, delta: Point, counts: Point) -> Option<Point> {
        if self.valid & (1 << 4) == 0 || delta.x == 0 || delta.y == 0 {
            return None;
        }
        let other = self.proposed - self.placements[2];
        let axis_match = (counts.x == 0 && counts.y != 0 && other == Point { x: 0, y: delta.y })
            || (counts.y == 0 && counts.x != 0 && other == Point { x: delta.x, y: 0 });
        (axis_match && other.agrees(counts)).then_some(other)
    }

    pub fn relative(&self, counts: Option<Point>) -> Point {
        let mut best = self.proposed - self.before;
        if let Some(raw) = counts
            && raw != Point::default()
            && self.opening_delta() == Some(raw)
        {
            return raw;
        }
        // The hook may observe either side of a just committed game warp.
        // For a linear pointer, require exact device confirmation. For
        // enhanced precision also require a fresh placement and opposite
        // signs on every moving axis. Leave plausible Windows gain alone.
        if let Some(raw) = counts
            && raw != Point::default()
            && (self.valid & (1 << 3) != 0 || self.valid & (1 << 4) != 0 && best.reversed(raw))
            && self.proposed - self.placements[2] == raw
        {
            return raw;
        }
        // Adjacent reports can share a timestamp and reverse direction. Only
        // discard a plausible accelerated displacement for a large mismatch.
        if let Some(raw) = counts
            && (best.agrees(raw) || best.size() <= (3 * raw.size()).max(2))
        {
            return best;
        }
        for (i, &origin) in self.placements.iter().enumerate() {
            if self.valid & (1 << i) == 0 {
                continue;
            }
            let candidate = self.proposed - origin;
            let prefer = match counts {
                Some(raw) => {
                    candidate.agrees(raw) && (!best.agrees(raw) || candidate.size() < best.size())
                }
                None => candidate.size() <= 32 && best.size() > 4 * candidate.size() + 16,
            };
            if prefer {
                best = candidate;
            }
        }
        match counts {
            Some(raw) if !best.agrees(raw) => raw,
            _ => best,
        }
    }
}
