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

// A partial packet is evidence of a relative device, but does not
// establish the end of a burst. A confirmed sample may remain queued
// behind a release until the matching hook arrives.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Observation {
    Waiting,
    Prefix,
    Relative,
    Absolute,
}

// Keep the first hook separately until this group is settled. Its
// alternate displacement can only come from that hook's own origin.
#[derive(Debug)]
struct Lead {
    delta: Point,
    alternate: Point,
}

impl Lead {
    fn matches(&self, value: Point) -> bool {
        self.delta == value || self.alternate == value
    }
}

#[derive(Debug)]
struct Motion {
    latest: Sample,
    time: u32,
    deadline: u64,
    delta: Point,
    crossing: Point,
    first: Option<Lead>,
    received: Option<Point>,
    observation: Observation,
}

impl Motion {
    fn start(sample: Sample, stamp: Stamp) -> Self {
        let delta = sample.relative(None);
        Self {
            latest: sample,
            time: stamp.time,
            deadline: stamp.now.saturating_add(MOTION_WAIT_MS),
            delta,
            crossing: sample.linear_offset(delta),
            first: None,
            received: None,
            observation: Observation::Waiting,
        }
    }

    fn append(&mut self, sample: Sample, time: u32) {
        self.first.get_or_insert(Lead {
            delta: self.delta,
            alternate: self.delta + self.crossing,
        });
        let delta = sample.relative(None);
        if self.crossing == Point::default() {
            self.crossing = sample.linear_offset(delta);
        }
        self.latest = sample;
        self.time = time;
        self.delta = self.delta + delta;
        if self.observation != Observation::Prefix {
            self.observation = Observation::Waiting;
        }
    }

    fn record_relative(&mut self, time: u32, counts: Point) {
        // WM_INPUT ticks are coarse. Earlier pieces from this burst
        // may predate the last hook by one tick. These counts can
        // supply evidence, never a movement on their own.
        if (-16..=16).contains(&(time.wrapping_sub(self.time) as i32)) {
            self.received = Some(self.received.unwrap_or_default() + counts);
        }
    }

    // Require exact agreement on both axes with at most one validated
    // change of origin. A whole report may also be split across packets.
    fn explains_total(&self, value: Point, last: Point) -> bool {
        value == self.delta
            || value == self.delta + self.crossing
            || value == self.delta + self.latest.linear_offset(last)
            || self
                .latest
                .opening_delta()
                .is_some_and(|d| self.delta + (d - last) == value)
    }

    fn final_delta(&self) -> Point {
        if self.observation == Observation::Prefix
            && let Some(sum) = self.received
            && self.explains_total(sum, self.latest.relative(None))
        {
            return sum;
        }
        self.delta
    }

    fn confirm_relative(&self, counts: Point, may_wait: bool) -> Option<Point> {
        let last = self.latest.relative(None);
        if self.first.is_none() {
            if self.latest.isolated_reversal(last, counts) {
                return Some(counts);
            }
            if self.received == Some(counts)
                && let Some(step) = self.latest.perpendicular_step(last, counts)
            {
                return Some(step);
            }
        }
        // The leading report may also look like the whole displacement,
        // especially during a reversal across a game placement. Wait only
        // within the original lifetime, never across a button or timeout.
        let leading = self
            .first
            .as_ref()
            .is_some_and(|first| self.received.is_some_and(|part| first.matches(part)));
        if leading && may_wait && self.received != Some(self.delta) {
            return None;
        }
        if self.first.is_some()
            && let Some(sum) = self.received
            && self.explains_total(sum, last)
        {
            return Some(sum);
        }
        if self.explains_total(counts, last) {
            return Some(counts);
        }
        if leading || self.observation == Observation::Prefix {
            return if may_wait { None } else { Some(self.delta) };
        }
        Some(self.delta + (self.latest.relative(Some(counts)) - last))
    }

    // None means the packet cannot yet identify this motion. Callers
    // must still process a release carried by that same packet.
    fn observe(
        &mut self,
        time: u32,
        value: Point,
        absolute: bool,
        has_up: bool,
        tracking: bool,
    ) -> Option<Observation> {
        let confirmed = matches!(
            self.observation,
            Observation::Relative | Observation::Absolute
        );
        let earlier = (time.wrapping_sub(self.time) as i32) < 0;
        // The last relative packet may also contain the release. It can
        // complete an existing prefix, but an older release cannot lend
        // its displacement to the gesture on the other side of the edge.
        if !absolute && !confirmed && (!has_up || (!earlier && self.received.is_some())) {
            self.record_relative(time, value);
        }
        if earlier || (absolute && (value - self.latest.proposed).size() > 2) {
            return None;
        }
        if confirmed {
            return Some(self.observation);
        }
        if absolute {
            self.observation = Observation::Absolute;
        } else {
            let Some(delta) = self.confirm_relative(value, tracking && !has_up) else {
                self.observation = Observation::Prefix;
                return Some(self.observation);
            };
            self.delta = delta;
            self.observation = Observation::Relative;
        }
        self.crossing = Point::default();
        self.first = None;
        self.received = None;
        Some(self.observation)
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
            Phase::Tracking | Phase::AfterMotion(_) => {
                self.motion.as_ref().map_or(0, |m| m.deadline)
            }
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
        if let Some(motion) = &mut self.motion {
            motion.append(sample, stamp.time);
        } else {
            self.motion = Some(Motion::start(sample, stamp));
        }
        // Additional reports cannot keep an earlier event alive indefinitely.
        out.deadline = self.deadline();
        out
    }

    fn flush_motion(&mut self, out: &mut Commands) {
        let Some(m) = self.motion.take() else { return };
        // A small motion near the native game pixel continues from the
        // displayed pixel, even following an absolute tablet packet.
        let absolute = match m.observation {
            Observation::Waiting => self.last_absolute && m.latest.relative(None).size() > 32,
            Observation::Prefix | Observation::Relative => false,
            Observation::Absolute => true,
        };
        out.movement = if absolute {
            Movement::Absolute
        } else {
            Movement::Relative
        };
        out.position = if absolute {
            m.latest.proposed
        } else {
            m.final_delta()
        };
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
        } else if matches!(self.phase, Phase::Tracking)
            && held_up
            && self
                .motion
                .as_ref()
                .is_some_and(|m| m.observation != Observation::Prefix)
        {
            self.phase = Phase::AwaitDevice(PendingEdge::new(edge, stamp));
            out.route = Route::Consumed;
        } else if matches!(self.phase, Phase::Tracking)
            && order == ButtonOrder::Press
            && self
                .motion
                .as_ref()
                .is_some_and(|m| m.observation == Observation::Waiting)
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
            && let Some(observed) = m.observe(
                stamp.time,
                value,
                absolute,
                up.message != 0,
                matches!(self.phase, Phase::Tracking),
            )
        {
            out.route = Route::Consumed;
            self.last_absolute = observed == Observation::Absolute;
            if observed != Observation::Prefix && !matches!(self.phase, Phase::AwaitHook(_)) {
                self.flush_motion(&mut out);
            }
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
