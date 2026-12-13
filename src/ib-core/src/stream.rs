// SPDX-License-Identifier: GPL-3.0-only
//! Deterministic desktop mouse ordering. No HWNDs, timers, locks, allocations,
//! injection, GPU or clock reads. The adapter executes the returned commands.
#![forbid(unsafe_code)]

use crate::motion::{Point, Sample};

const MOTION_WAIT_MS: u64 = 8;
const PAIR_WAIT_MS: u64 = 18;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
pub struct Epoch {
    pub layout: u32,
    pub physical: u32,
    pub unrouted: u32,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
pub struct Edge {
    pub message: u32,
    pub data: u32,
    pub physical: Point,
}

#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct Stamp {
    pub now: u64,
    pub time: u32,
    pub epoch: Epoch,
}

#[derive(Clone, Copy, Debug)]
struct PendingEdge {
    edge: Edge,
    time: u32,
    deadline: u64,
}

impl PendingEdge {
    fn new(edge: Edge, stamp: Stamp) -> Self {
        Self {
            edge,
            time: stamp.time,
            deadline: stamp.now.saturating_add(PAIR_WAIT_MS),
        }
    }
    fn matches(self, edge: Edge, time: u32) -> bool {
        // DWORD input timestamps wrap. The session clock never participates
        // in device timestamp comparison.
        self.edge.message == edge.message
            && self.edge.data >> 16 == edge.data >> 16
            && (-16..=32).contains(&(time.wrapping_sub(self.time) as i32))
    }
}

#[derive(Clone, Copy, Debug, Default)]
enum Phase {
    #[default]
    Tracking,
    // DOWN arrived after a hook move, but the device packet identifying
    // that movement (absolute position or relative delta) has not arrived.
    AfterMotion(Edge),
    // Only a hook edge can cause a release. A raw edge establishes ordering.
    AwaitDevice(PendingEdge),
    AwaitHook(PendingEdge),
}

#[derive(Clone, Copy, Debug)]
struct Motion {
    latest: Sample,
    time: u32,
    deadline: u64,
    delta: Point,
    crossing: Point,
    confirmed_absolute: Option<bool>,
}

impl Motion {
    fn confirm_relative(&self, counts: Point) -> Point {
        // Windows may combine multiple raw moves. A game placement can
        // race the first, a middle, or the last hook event. Correct at
        // most one crossing, and only on an exact two-axis match. Never
        // add a placement to a batch which is already correct.
        let last = self.latest.relative(None);
        if counts == self.delta
            || counts == self.delta + self.crossing
            || counts == self.delta + self.latest.linear_offset(last)
        {
            return counts;
        }
        self.delta + (self.latest.relative(Some(counts)) - last)
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(u32)]
pub enum Route {
    #[default]
    Continue,
    Consumed,
    ReleaseFirst,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(u32)]
pub enum Movement {
    #[default]
    None,
    Relative,
    Absolute,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ButtonOrder {
    Other,
    HeldUp,
    Press,
}

/// Execute motion, then a buffered hook edge, then route the incoming
/// event. ReleaseFirst bypasses all pending *later* movement.
#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct Commands {
    pub deadline: u64,
    pub route: Route,
    pub movement: Movement,
    pub position: Point,
    pub before: Point,
    pub time: u32,
    pub prior_edge: Edge,
}

#[derive(Debug, Default)]
pub struct Stream {
    epoch: Epoch,
    phase: Phase,
    motion: Option<Motion>,
    last_absolute: bool,
}

impl Stream {
    fn begin(&mut self, epoch: Epoch) {
        if self.epoch != epoch {
            *self = Self {
                epoch,
                ..Self::default()
            };
        }
    }

    pub fn remember_device(&mut self, epoch: Epoch, absolute: bool) {
        self.begin(epoch);
        self.last_absolute = absolute;
    }

    pub fn deadline(&self) -> u64 {
        match self.phase {
            Phase::AwaitDevice(edge) | Phase::AwaitHook(edge) => edge.deadline,
            Phase::Tracking | Phase::AfterMotion(_) => self.motion.map_or(0, |m| m.deadline),
        }
    }

    pub fn on_motion(&mut self, stamp: Stamp, sample: Sample) -> Commands {
        self.begin(stamp.epoch);
        let mut out = Commands::default();
        // Never merge motion on opposite sides of a press. Missing device
        // data can delay an edge only until the original motion deadline,
        // another hook event, or invalidation of the input epoch.
        if matches!(self.phase, Phase::AfterMotion(_)) {
            self.flush_motion(&mut out);
        }
        let delta = sample.relative(None);
        let motion = self.motion.get_or_insert(Motion {
            latest: sample,
            time: stamp.time,
            deadline: stamp.now.saturating_add(MOTION_WAIT_MS),
            delta: Point::default(),
            crossing: Point::default(),
            confirmed_absolute: None,
        });
        if motion.crossing == Point::default() {
            motion.crossing = sample.linear_offset(delta);
        }
        motion.latest = sample;
        motion.time = stamp.time;
        motion.delta = motion.delta + delta;
        motion.confirmed_absolute = None;
        // Additional reports cannot keep an earlier event alive indefinitely.
        out.deadline = self.deadline();
        out
    }

    fn flush_motion(&mut self, out: &mut Commands) {
        let Some(m) = self.motion.take() else { return };
        // A small motion near the native game pixel continues from the
        // displayed pixel, even following an absolute tablet packet.
        let absolute = m
            .confirmed_absolute
            .unwrap_or_else(|| self.last_absolute && m.latest.relative(None).size() > 32);
        out.movement = if absolute {
            Movement::Absolute
        } else {
            Movement::Relative
        };
        out.position = if absolute { m.latest.proposed } else { m.delta };
        out.before = m.latest.before;
        out.time = m.time;
        if let Phase::AfterMotion(down) = self.phase {
            self.phase = Phase::Tracking;
            out.prior_edge = down;
        }
    }

    fn drain(&mut self, out: &mut Commands) {
        self.flush_motion(out);
        if let Phase::AwaitDevice(prior) = core::mem::take(&mut self.phase) {
            out.prior_edge = prior.edge;
        }
    }

    pub fn on_button(&mut self, stamp: Stamp, edge: Edge, order: ButtonOrder) -> Commands {
        self.begin(stamp.epoch);
        let held_up = order == ButtonOrder::HeldUp;
        let mut out = Commands::default();
        if let Phase::AwaitHook(raw) = self.phase
            && held_up
            && raw.matches(edge, stamp.time)
        {
            self.phase = Phase::Tracking;
            out.route = Route::ReleaseFirst;
        } else if matches!(self.phase, Phase::Tracking) && held_up && self.motion.is_some() {
            self.phase = Phase::AwaitDevice(PendingEdge::new(edge, stamp));
            out.route = Route::Consumed;
        } else if matches!(self.phase, Phase::Tracking)
            && order == ButtonOrder::Press
            && self.motion.is_some_and(|m| m.confirmed_absolute.is_none())
        {
            self.phase = Phase::AfterMotion(edge);
            out.route = Route::Consumed;
        } else {
            self.drain(&mut out);
        }
        out.deadline = self.deadline();
        out
    }

    // A raw packet may contain both movement and an up edge. Pair it once.
    pub fn on_raw(&mut self, stamp: Stamp, value: Point, absolute: bool, up: Edge) -> Commands {
        self.begin(stamp.epoch);
        let mut out = Commands::default();
        let moved = absolute || value != Point::default();
        let paired = matches!(self.phase, Phase::AwaitDevice(hook) if hook.matches(up, stamp.time));
        if moved
            && let Some(m) = &mut self.motion
            && (stamp.time.wrapping_sub(m.time) as i32) >= 0
            && (!absolute || (value - m.latest.proposed).size() <= 2)
        {
            // Multiple device packets can arrive while a later motion is
            // held behind a raw-first release. Correct that sample only once.
            if m.confirmed_absolute.is_none() {
                if !absolute {
                    m.delta = m.confirm_relative(value);
                }
                m.crossing = Point::default();
                m.confirmed_absolute = Some(absolute);
                self.last_absolute = absolute;
            }
            if !matches!(self.phase, Phase::AwaitHook(_)) {
                self.flush_motion(&mut out);
            }
            out.route = Route::Consumed;
        }
        if paired {
            if moved {
                self.flush_motion(&mut out);
            }
            if let Phase::AwaitDevice(hook) = core::mem::take(&mut self.phase) {
                out.prior_edge = hook.edge;
            }
        } else if up.message != 0 && matches!(self.phase, Phase::Tracking) {
            self.phase = Phase::AwaitHook(PendingEdge::new(up, stamp));
        }
        out.deadline = self.deadline();
        out
    }

    pub fn advance(&mut self, stamp: Stamp) -> Commands {
        self.begin(stamp.epoch);
        let mut out = Commands::default();
        if stamp.now >= self.deadline() {
            self.drain(&mut out);
        }
        out.deadline = self.deadline();
        out
    }
}
