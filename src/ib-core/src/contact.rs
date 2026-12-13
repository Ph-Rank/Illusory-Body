// SPDX-License-Identifier: GPL-3.0-only
//! Bounded source-pixel path for a queued contact. Short straight runs
//! coalesce, turns and slider samples survive, endpoints never expire.
#![forbid(unsafe_code)]

use crate::motion::Point;

const LIMIT: usize = 32;
const STRIDE: i64 = 24;

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct Path {
    samples: [Point; LIMIT],
    len: u32,
}

fn delta(a: Point, b: Point) -> (i64, i64) {
    (
        i64::from(b.x) - i64::from(a.x),
        i64::from(b.y) - i64::from(a.y),
    )
}

// A full signed desktop delta can span 32 unsigned bits. Neither the
// oriented area nor the dot product need fit in a signed 64-bit value.
fn product(a: i64, b: i64) -> i128 {
    i128::from(a) * i128::from(b)
}

fn can_extend(a: Point, b: Point, c: Point) -> bool {
    let (x, y) = delta(a, c);
    if x.abs().max(y.abs()) >= STRIDE {
        return false;
    }
    let (u, v) = delta(a, b);
    let (w, z) = delta(b, c);
    product(u, z) == product(v, w) && product(u, w) + product(v, z) >= 0
}

fn cost(a: Point, b: Point, c: Point) -> (u128, i64) {
    let (u, v) = delta(a, b);
    let (w, z) = delta(a, c);
    (
        (product(u, z) - product(v, w)).unsigned_abs(),
        w.abs().max(z.abs()),
    )
}

// Test all points at once, including negative monitor coordinates.
// Offsetting [-16384, 16383] to [0, 32767] lets the optimizer vectorize
// the range check. Any larger coordinate sets a bit above the low 15.
fn fits_short_deltas(path: &[Point; LIMIT]) -> bool {
    let bits = path.iter().fold(0, |bits, p| {
        bits | p.x.wrapping_add(16384) as u32 | p.y.wrapping_add(16384) as u32
    });
    bits < 32768
}

// Every difference is at most 32767. Two products fit together in i32.
// Put span in the low halfword to break ties in the same order as cost.
fn small_cost(a: Point, b: Point, c: Point) -> u64 {
    let (u, v) = (b.x - a.x, b.y - a.y);
    let (w, z) = (c.x - a.x, c.y - a.y);
    (u64::from((u * z - v * w).unsigned_abs()) << 16)
        | u64::from(w.unsigned_abs().max(z.unsigned_abs()))
}

#[inline(always)]
fn least<K: Ord>(
    samples: &[Point; LIMIT],
    mut best: K,
    score: impl Fn(Point, Point, Point) -> K,
) -> usize {
    let mut remove = 1;
    for (i, [a, b, c]) in samples.array_windows().enumerate() {
        let bend = score(*a, *b, *c);
        if bend < best {
            best = bend;
            remove = i + 1;
        }
    }
    remove
}

impl Path {
    pub fn append(&mut self, point: Point) {
        let n = self.len as usize;
        let Some(current) = self.samples.get_mut(..n) else {
            return;
        };
        if current.last() == Some(&point) {
            return;
        }
        if let Some([a, b]) = current.last_chunk_mut()
            && can_extend(*a, *b, point)
        {
            *b = point;
            return;
        }
        if let Some(slot) = self.samples.get_mut(n) {
            *slot = point;
            self.len += 1;
            return;
        }

        // The first interior point of equal cost wins. Bounded work even
        // when a pen stays down for an entire scene.
        let remove = if fits_short_deltas(&self.samples) {
            least(&self.samples, u64::MAX, small_cost)
        } else {
            least(&self.samples, (u128::MAX, i64::MAX), cost)
        };
        if remove < LIMIT {
            self.samples.copy_within(remove + 1.., remove);
            self.samples[LIMIT - 1] = point;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn p(x: i32, y: i32) -> Point {
        Point { x, y }
    }

    #[test]
    fn compact_scores_match_wide_scores_and_choose_the_same_sample() {
        let mut path = [p(0, 0); LIMIT];
        for n in [i32::MIN, -16385, -16384, -1, 0, 16383, 16384, i32::MAX] {
            let fits = (-16384..16384).contains(&n);
            for position in 0..LIMIT {
                for pt in [p(0, n), p(n, 0)] {
                    path[position] = pt;
                    assert_eq!(fits_short_deltas(&path), fits);
                }
                path[position] = p(0, 0);
            }
        }
        let mut state = 11_u32;
        let mut coord = || {
            state = state.wrapping_mul(1664525).wrapping_add(1013904223);
            (state >> 17) as i32 - 16384
        };
        for i in 0..4096 {
            for pt in &mut path {
                *pt = match i % 3 {
                    0 => p(coord(), coord()),
                    1 => p(coord(), 7),
                    _ => p(
                        if coord() > 0 { -16384 } else { 16383 },
                        if coord() < 0 { -16384 } else { 16383 },
                    ),
                };
            }
            assert!(fits_short_deltas(&path));
            for &[a, b, c] in path.array_windows() {
                let score = small_cost(a, b, c);
                let (area, span) = cost(a, b, c);
                assert_eq!(area, u128::from(score >> 16));
                assert_eq!(span, (score & 0xffff) as i64);
            }
            assert_eq!(
                least(&path, u64::MAX, small_cost),
                least(&path, (u128::MAX, i64::MAX), cost)
            );
        }
    }

    #[test]
    fn preserves_turns_reversals_and_slider_intervals() {
        let mut path = Path::default();
        for x in 0..=70 {
            path.append(p(x, 11));
            path.append(p(x, 11));
        }
        assert_eq!(
            &path.samples[..path.len as usize],
            &[p(0, 11), p(23, 11), p(46, 11), p(69, 11), p(70, 11)]
        );
        for pt in [p(67, 11), p(67, 13), p(68, 15)] {
            path.append(pt);
        }
        assert_eq!(path.len, 8);
        assert_eq!(
            &path.samples[4..8],
            &[p(70, 11), p(67, 11), p(67, 13), p(68, 15)]
        );
    }

    #[test]
    fn oldest_lowest_cost_interior_sample_is_evicted() {
        let mut path = Path::default();
        for x in 0..=32 {
            path.append(p(x * 25, 0));
        }
        assert_eq!(path.len, 32);
        assert_eq!(path.samples[0], p(0, 0));
        assert_eq!(path.samples[1], p(50, 0));
        assert_eq!(path.samples[31], p(800, 0));
    }

    #[test]
    fn retains_endpoints_and_bend_at_desktop_limits() {
        let lo = i32::MIN;
        let hi = i32::MAX;
        let first = p(lo, lo);
        let corner = p(hi, lo);
        let opposite = p(hi, hi);
        assert_eq!(cost(first, corner, opposite).0, u128::from(u32::MAX).pow(2));
        assert!(!can_extend(first, opposite, first));
        let mut path = Path::default();
        for pt in [first, corner, opposite] {
            path.append(pt);
        }
        for y in 1..=500 {
            let last = p(hi, hi - y * 50);
            path.append(last);
            assert_eq!(path.samples[0], first);
            assert_eq!(path.samples[1], corner);
            assert_eq!(path.samples[path.len as usize - 1], last);
            assert!(path.len <= 32);
        }
    }
}
