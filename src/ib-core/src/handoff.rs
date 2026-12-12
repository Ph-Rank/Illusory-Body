// SPDX-License-Identifier: GPL-3.0-only
//! Time and ownership of a native mouse takeover. No calls into Windows.
//! The owner of a delayed correction is the device AND the projection that
//! observed the original point. A current position cannot renew an old claim.
#![forbid(unsafe_code)]

use crate::motion::Point;

const PRESENT_MS: u64 = 14;
const PRESENT_LIMIT_MS: u64 = 38;
const RETIRE_MS: u64 = 18;
const PROMOTION_MS: u64 = 20;
const RELEASE_MS: u64 = 26;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
pub struct Stamp {
    pub layout: u32,
    pub physical: u32,
    pub hardware: u32,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
pub struct Anchor {
    pub point: Point,
    pub stamp: Stamp,
}

#[derive(Clone, Copy, Debug, Default)]
pub enum Handoff {
    #[default]
    Idle,
    Tracking {
        start: u64,
        desktop: Option<u64>,
    },
    Settling {
        start: u64,
        anchor: Anchor,
        attempted: bool,
    },
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum Phase {
    Idle,
    Tracking,
    Settling,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum Decision {
    Ignore,
    Wait,
    FollowActual,
    FollowCommitted,
    Present,
    Cancel,
    Correct,
    Settled,
    Superseded,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(C)]
pub struct Reply {
    pub anchor: Anchor,
    pub phase: Phase,
    pub decision: Decision,
    pub delay_ms: u8,
    // Valid only for Correct. Never extend this budget at a later queue.
    pub remaining_ms: u8,
}

#[derive(Clone, Copy, Debug)]
pub enum Event {
    Begin,
    EndTracking,
    Desktop {
        reached: bool,
        reentered: bool,
    },
    Committed {
        parked: bool,
        current: bool,
    },
    HeldAtOrigin,
    Retire(Anchor),
    Incoming,
    Observe {
        live: Anchor,
        parked: bool,
        inside: bool,
    },
}

impl Handoff {
    pub fn view(&self) -> Reply {
        let (phase, anchor) = match *self {
            Self::Idle => (Phase::Idle, Anchor::default()),
            Self::Tracking { .. } => (Phase::Tracking, Anchor::default()),
            Self::Settling { anchor, .. } => (Phase::Settling, anchor),
        };
        Reply {
            anchor,
            phase,
            decision: Decision::Ignore,
            delay_ms: 0,
            remaining_ms: 0,
        }
    }

    pub fn step(&mut self, event: Event, now: u64) -> Reply {
        use Decision::*;
        let mut remaining_ms = 0;
        let (decision, delay_ms) = match (&mut *self, event) {
            (_, Event::Begin) => {
                *self = Self::Tracking {
                    start: now,
                    desktop: None,
                };
                (Ignore, 0)
            }
            (Self::Tracking { .. }, Event::EndTracking) => {
                *self = Self::Idle;
                (Ignore, 0)
            }
            (Self::Tracking { desktop, .. }, Event::Desktop { reached, reentered }) => {
                // The presentation clock starts on the first committed
                // desktop point, not on the earlier physical report.
                let elapsed = now.saturating_sub(*desktop.get_or_insert(now));
                if reentered || (reached && elapsed >= PRESENT_MS) || elapsed >= PRESENT_LIMIT_MS {
                    *self = Self::Idle;
                    (Present, 0)
                } else if reached {
                    (FollowActual, 1)
                } else {
                    (FollowCommitted, 1)
                }
            }
            (Self::Tracking { start, .. }, Event::Committed { parked, current }) => {
                if parked && current {
                    (FollowCommitted, 0)
                } else if !parked || now.saturating_sub(*start) >= PROMOTION_MS {
                    (FollowActual, 0)
                } else {
                    (Wait, 1)
                }
            }
            (Self::Tracking { start, .. }, Event::HeldAtOrigin) => {
                if now.saturating_sub(*start) < RELEASE_MS {
                    (Wait, 2)
                } else {
                    (Cancel, 0)
                }
            }
            (Self::Tracking { .. }, Event::Retire(anchor)) => {
                *self = Self::Settling {
                    start: now,
                    anchor,
                    attempted: false,
                };
                (Wait, 2)
            }
            // An injected absolute report can arrive without a hardware
            // transition. Once queued, it owns the next displayed position.
            (Self::Settling { .. }, Event::Incoming) => {
                *self = Self::Idle;
                (Superseded, 0)
            }
            (
                Self::Settling {
                    start,
                    anchor,
                    attempted,
                },
                Event::Observe {
                    live,
                    parked,
                    inside,
                },
            ) => {
                let elapsed = now.saturating_sub(*start);
                if now < *start || live.stamp != anchor.stamp {
                    *self = Self::Idle;
                    (Superseded, 0)
                } else if elapsed >= RETIRE_MS {
                    let matches = live.point == anchor.point;
                    *self = Self::Idle;
                    (if matches { Settled } else { Superseded }, 0)
                } else if !*attempted && parked && inside && live.point != anchor.point {
                    *attempted = true;
                    remaining_ms = (RETIRE_MS - elapsed) as u8;
                    (Correct, 1)
                } else {
                    (Wait, (RETIRE_MS - elapsed) as u8)
                }
            }
            _ => (Ignore, 0),
        };
        Reply {
            decision,
            delay_ms,
            remaining_ms,
            ..self.view()
        }
    }
}

// The C entry point supplies integers. Decode before touching the state.
pub fn decode(kind: u32, anchor: Anchor, first: bool, second: bool) -> Option<Event> {
    Some(match kind {
        1 => Event::Begin,
        2 => Event::EndTracking,
        3 => Event::Desktop {
            reached: first,
            reentered: second,
        },
        4 => Event::Committed {
            parked: first,
            current: second,
        },
        5 => Event::HeldAtOrigin,
        6 => Event::Retire(anchor),
        7 => Event::Observe {
            live: anchor,
            parked: first,
            inside: second,
        },
        8 => Event::Incoming,
        _ => return None,
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use Decision::*;

    const BASE: u64 = 1 << 37;
    const SOURCE: Point = Point { x: -230, y: 85 };
    const DISPLAY: Point = Point { x: -927, y: -80 };
    const OWNER: Stamp = Stamp {
        layout: 44,
        physical: 98,
        hardware: u32::MAX,
    };

    fn retiring() -> Handoff {
        let mut s = Handoff::Idle;
        assert_eq!(s.step(Event::Begin, BASE - 22).phase, Phase::Tracking);
        let reply = s.step(
            Event::Retire(Anchor {
                point: DISPLAY,
                stamp: OWNER,
            }),
            BASE,
        );
        assert_eq!(reply.phase, Phase::Settling);
        assert_eq!(reply.anchor.point, DISPLAY);
        s
    }
    fn observation(stamp: Stamp, point: Point, inside: bool) -> Event {
        Event::Observe {
            live: Anchor { stamp, point },
            parked: point == SOURCE,
            inside,
        }
    }

    #[test]
    fn never_renew_an_old_target_with_new_input_or_coordinates() {
        for elapsed in [0, 1, 17, 18, 19, 900] {
            for stamp in [
                Stamp {
                    layout: 45,
                    ..OWNER
                },
                Stamp {
                    physical: 97,
                    ..OWNER
                },
                Stamp {
                    hardware: 0,
                    ..OWNER
                },
            ] {
                for p in [SOURCE, DISPLAY] {
                    let mut s = retiring();
                    let r = s.step(observation(stamp, p, true), BASE + elapsed);
                    assert_eq!(r.decision, Superseded);
                    assert_eq!(r.phase, Phase::Idle);
                    assert_eq!(
                        s.step(observation(OWNER, SOURCE, true), BASE + elapsed + 1)
                            .decision,
                        Ignore
                    );
                }
            }
        }
    }

    #[test]
    fn promotion_has_one_correction_with_a_strict_deadline() {
        for elapsed in 0..=25 {
            for inside in [false, true] {
                for p in [DISPLAY, SOURCE, Point { x: 29, y: 862 }] {
                    let mut s = retiring();
                    let sample = observation(OWNER, p, inside);
                    let r = s.step(sample, BASE + elapsed);
                    assert_eq!(r.decision == Correct, inside && p == SOURCE && elapsed < 18);
                    assert_eq!(
                        r.remaining_ms,
                        if r.decision == Correct {
                            (18 - elapsed) as u8
                        } else {
                            0
                        }
                    );
                    assert_ne!(s.step(sample, BASE + elapsed).decision, Correct);
                    if elapsed < 18 {
                        let end = s.step(observation(OWNER, DISPLAY, true), BASE + 18);
                        assert_eq!(end.decision, Settled);
                        assert_eq!(end.phase, Phase::Idle);
                    } else {
                        assert_eq!(r.decision, if p == DISPLAY { Settled } else { Superseded });
                    }
                }
            }
        }
        assert_eq!(
            retiring()
                .step(observation(OWNER, SOURCE, true), BASE - 1)
                .decision,
            Superseded
        );
    }

    #[test]
    fn pending_report_owns_the_point_before_hardware_changes() {
        for age in [0, 17, 18, 19] {
            let mut state = retiring();
            assert_eq!(state.step(Event::Incoming, BASE + age).decision, Superseded);
            let resumed = state.step(observation(OWNER, SOURCE, true), BASE + age);
            assert_eq!(resumed.decision, Ignore);
            assert_eq!(resumed.phase, Phase::Idle);
        }
        assert_eq!(
            retiring()
                .step(observation(OWNER, DISPLAY, true), BASE - 1)
                .decision,
            Superseded
        );
    }

    #[test]
    fn cursor_waits_for_the_desktop_or_an_explicit_reentry() {
        for elapsed in 0..=40 {
            for reached in [false, true] {
                for reentered in [false, true] {
                    let mut s = Handoff::Idle;
                    s.step(Event::Begin, BASE);
                    s.step(
                        Event::Desktop {
                            reached: false,
                            reentered: false,
                        },
                        BASE + 300,
                    );
                    let r = s.step(Event::Desktop { reached, reentered }, BASE + 300 + elapsed);
                    let show = reentered || elapsed >= 38 || (reached && elapsed >= 14);
                    assert_eq!(r.decision == Present, show);
                    assert_eq!(r.phase == Phase::Idle, show);
                    if !show {
                        assert_eq!(
                            r.decision,
                            if reached {
                                FollowActual
                            } else {
                                FollowCommitted
                            }
                        );
                    }
                }
            }
        }
    }

    #[test]
    fn new_move_supersedes_pending_retirement_and_uses_its_own_clock() {
        let mut s = retiring();
        s.step(Event::Begin, BASE + 4);
        assert_eq!(
            s.step(observation(OWNER, SOURCE, true), BASE + 4).decision,
            Ignore
        );
        let check = Event::Committed {
            parked: true,
            current: false,
        };
        assert_eq!(s.step(check, BASE + 23).decision, Wait);
        assert_eq!(s.step(check, BASE + 24).decision, FollowActual);
        assert_eq!(
            s.step(
                Event::Committed {
                    parked: true,
                    current: true
                },
                BASE + 25
            )
            .decision,
            FollowCommitted
        );
        assert_eq!(s.step(Event::HeldAtOrigin, BASE + 29).decision, Wait);
        assert_eq!(s.step(Event::HeldAtOrigin, BASE + 30).decision, Cancel);
        s.step(Event::EndTracking, BASE + 31);
        assert_eq!(s.step(check, BASE + 32).decision, Ignore);
        assert!(decode(0, Anchor::default(), false, false).is_none());
    }
}
