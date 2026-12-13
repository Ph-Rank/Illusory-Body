// SPDX-License-Identifier: GPL-3.0-only
//! Player-side ownership. A single transition retires a delivered edge.
//! Capture after an acknowledged up can defer the next placement, but can
//! never create a second release obligation.
#![forbid(unsafe_code)]

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(u8)]
pub enum Owner {
    #[default]
    None,
    Remote,
    LocalTouch,
    LocalNative,
}

impl Owner {
    fn local(self) -> bool {
        matches!(self, Self::LocalTouch | Self::LocalNative)
    }
}

// Receiving an up in the broker does not mean the game has dispatched it.
// A capture acquired and then released by the target is useful evidence.
// Without it the target only gets a short opportunity to read GetCursorPos.
// Both budgets start at the up acknowledgement, never at the next movement.
const DISPATCH_MS: u64 = 4;
const RELEASE_MS: u64 = 32;
// Wait for the current probe unless several complete clicks need to be
// drained. In a burst of four complete gestures allow one overlap after
// two dispatch intervals. At twice that pressure use the dispatch floor.
// A late reply from the preceding gesture still delays the next probe.
const BURST_TAPS: u32 = 4;
const OVERLAP_MS: u64 = 2 * DISPATCH_MS;

// The desktop checks a busy queue every two milliseconds. Use that
// first turn for a proven backlog, never for a lone edge or a drag.
// Both the progress query and the transition see the same depth.
fn dispatch_floor(depth: u32) -> u64 {
    if depth >= BURST_TAPS { 2 } else { DISPATCH_MS }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Capture {
    Preexisting,
    Unobserved,
    Acquired,
    Released,
}

impl Capture {
    fn at_release(before: bool, captured: bool) -> Self {
        match (before, captured) {
            (true, _) => Self::Preexisting,
            (false, true) => Self::Acquired,
            _ => Self::Unobserved,
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
enum Gesture {
    #[default]
    Idle,
    Pressing {
        captured_before: bool,
    },
    Held {
        captured_before: bool,
    },
    Releasing {
        capture: Capture,
    },
    Draining {
        capture: Capture,
        acknowledged: u64,
    },
}

// Arrival alone never authorizes a physical edge. A local position can
// become reusable either through an ordered press or through two distinct
// acknowledgements (native move, then a stationary cursor sample). Neither
// path can survive an intervening placement or a change of ownership.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(u8)]
pub enum Hover {
    #[default]
    Away,
    Positioned,
    Ordered,
    MoveDelivered,
    Sampled,
}

impl Hover {
    fn revoke(&mut self) {
        if *self != Self::Away {
            *self = Self::Positioned;
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Session {
    owner: Owner,
    gesture: Gesture,
    hover: Hover,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum Stage {
    Idle,
    Pressing,
    Held,
    Releasing,
    Draining,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(C)]
pub struct View {
    pub owner: Owner,
    pub stage: Stage,
    pub hover: Hover,
    pub accepted: u8,
}

#[derive(Clone, Copy, Debug)]
pub enum Action {
    Select(Owner),
    Arrive,
    Leave,
    Press {
        captured: bool,
    },
    Pressed,
    Withdrawn,
    Release {
        captured: bool,
    },
    Released {
        captured: bool,
        now: u64,
    },
    Observe {
        captured: bool,
        now: u64,
        queued_taps: u32,
    },
    Disarm,
    Invalidate,
    Reset,
    MoveDelivered,
    Sampled,
}

// Returned only while an up has been accepted and the button is disarmed.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum Progress {
    Skip,
    WaitForCurrent,
    WaitForPrevious,
    LetQueueRun,
}

// An interrupted remote drag ends through the broker, outside the
// player's ordinary local release path. An up in the low-level hook can
// still be queued when Windows reports the key as up. Preserve the same
// dispatch floor and ceiling before changing the native pointer position.
pub fn takeover_progress(elapsed: u64, captured: bool) -> Progress {
    if elapsed >= RELEASE_MS {
        Progress::Skip
    } else if elapsed < DISPATCH_MS || captured {
        Progress::LetQueueRun
    } else {
        Progress::WaitForCurrent
    }
}

impl Session {
    pub fn view(&self, accepted: bool) -> View {
        use Gesture::*;
        View {
            owner: self.owner,
            stage: match self.gesture {
                Idle => Stage::Idle,
                Pressing { .. } => Stage::Pressing,
                Held { .. } => Stage::Held,
                Releasing { .. } => Stage::Releasing,
                Draining { .. } => Stage::Draining,
            },
            hover: self.hover,
            accepted: accepted as u8,
        }
    }

    // A target can take and release capture entirely inside its down
    // handler. Past capture evidence cannot tell us that its up has run.
    // The caller separately observes capture that is still active.
    pub fn progress(&self, now: u64, queued_taps: u32, previous_reply: u64) -> Progress {
        let Gesture::Draining { acknowledged, .. } = self.gesture else {
            return Progress::Skip;
        };
        let age = now.saturating_sub(acknowledged);
        if self.owner != Owner::LocalNative
            || !(dispatch_floor(queued_taps)..RELEASE_MS).contains(&age)
        {
            Progress::Skip
        } else if previous_reply > acknowledged && now.saturating_sub(previous_reply) < OVERLAP_MS {
            // The last handler was still executing when this up arrived.
            // Consecutive sent messages can run ahead of both queued edges.
            // Give the receiver a turn before submitting another probe.
            Progress::LetQueueRun
        } else if queued_taps >= BURST_TAPS && (age >= OVERLAP_MS || queued_taps >= 2 * BURST_TAPS)
        {
            Progress::WaitForPrevious
        } else {
            Progress::WaitForCurrent
        }
    }

    fn drain(
        &self,
        capture: Capture,
        captured: bool,
        acknowledged: u64,
        now: u64,
        queued_taps: u32,
    ) -> Gesture {
        let elapsed = now.saturating_sub(acknowledged);
        // A new capture may first become visible after the up acknowledgement
        // when Windows delivered down and up in a single time slice.
        let capture = match (capture, captured) {
            (Capture::Unobserved, true) => Capture::Acquired,
            // Some targets take capture only inside button-down. Its release
            // ends the longer capture wait, but cannot prove the up has run.
            // Keep the same short native dispatch window as an uncaptured up.
            (Capture::Acquired, false) => Capture::Released,
            _ => capture,
        };
        let budget = match (self.owner, capture) {
            (Owner::LocalNative | Owner::LocalTouch, Capture::Acquired) => RELEASE_MS,
            (Owner::LocalNative, _) => dispatch_floor(queued_taps),
            _ => 0,
        };
        if elapsed >= budget {
            Gesture::Idle
        } else {
            Gesture::Draining {
                capture,
                acknowledged,
            }
        }
    }

    fn advance(&mut self, action: Action) -> bool {
        use Gesture::*;
        match (self.gesture, action) {
            (_, Action::Reset) => *self = Self::default(),
            (_, Action::Select(Owner::None)) => return false,
            (Idle, Action::Select(next)) => {
                if next.local() != self.owner.local() {
                    self.hover = Hover::Away;
                } else if next != self.owner {
                    self.hover.revoke();
                }
                self.owner = next;
            }
            // A change of source requires a real handoff, never an accidental
            // release from someone else's button.
            (Held { .. }, Action::Select(next)) if next == self.owner => {}
            (Idle | Held { .. }, Action::Arrive) if self.owner != Owner::None => {
                self.hover = Hover::Positioned;
            }
            (Idle, Action::MoveDelivered)
                if self.owner == Owner::LocalNative && self.hover == Hover::Positioned =>
            {
                self.hover = Hover::MoveDelivered;
            }
            (Idle, Action::Sampled)
                if self.owner == Owner::LocalNative && self.hover == Hover::MoveDelivered =>
            {
                self.hover = Hover::Sampled;
            }
            (_, Action::Leave) => self.hover = Hover::Away,
            (Idle, Action::Press { captured }) if self.owner != Owner::None => {
                if matches!(self.hover, Hover::MoveDelivered | Hover::Sampled) {
                    self.hover = Hover::Positioned;
                }
                self.gesture = Pressing {
                    captured_before: captured,
                };
            }
            // The broker claimed an unissued job before SendInput. Revoke
            // all reuse: even the prefix move may never have taken effect.
            (Pressing { .. }, Action::Withdrawn) if self.owner == Owner::LocalNative => {
                self.gesture = Idle;
                self.hover = Hover::Away;
            }
            (Pressing { captured_before }, Action::Pressed) => {
                if self.owner == Owner::LocalNative && self.hover == Hover::Positioned {
                    self.hover = Hover::Ordered;
                }
                self.gesture = Held { captured_before }
            }
            (Held { captured_before }, Action::Release { captured }) => {
                self.gesture = Releasing {
                    capture: Capture::at_release(captured_before, captured),
                }
            }
            (Releasing { capture }, Action::Released { captured, now }) => {
                self.gesture = self.drain(capture, captured, now, now, 0);
            }
            (
                Draining {
                    capture,
                    acknowledged,
                },
                Action::Observe {
                    captured,
                    now,
                    queued_taps,
                },
            ) => {
                self.gesture = self.drain(capture, captured, acknowledged, now, queued_taps);
            }
            (Draining { .. }, Action::Invalidate) | (_, Action::Disarm) => {
                self.hover.revoke();
                self.gesture = Idle;
            }
            (_, Action::Invalidate) => self.hover.revoke(),
            _ => return false,
        }
        true
    }

    pub fn step(&mut self, action: Action) -> View {
        let ok = self.advance(action);
        self.view(ok)
    }
}

// Only plain integers cross from the adapter. No foreign enum discriminant
// can construct an invalid session. Keep this list paired with RelaySession.
pub fn decode(code: u32, captured: bool, tick: u64, queued_taps: u32) -> Option<Action> {
    use Action::*;
    Some(match code {
        1 => Select(Owner::Remote),
        2 => Select(Owner::LocalTouch),
        3 => Select(Owner::LocalNative),
        4 => Arrive,
        5 => Leave,
        6 => Press { captured },
        7 => Pressed,
        8 => Release { captured },
        9 => Released {
            captured,
            now: tick,
        },
        10 => Observe {
            queued_taps,
            captured,
            now: tick,
        },
        11 => Disarm,
        12 => Invalidate,
        13 => Reset,
        14 => MoveDelivered,
        15 => Sampled,
        16 => Withdrawn,
        _ => return None,
    })
}

#[cfg(test)]
mod tests {
    use super::{Action::*, *};

    #[test]
    fn takeover_reuses_release_deadlines_even_if_capture_arrives_late() {
        use Progress::*;
        for age in 0..=RELEASE_MS + 1 {
            assert_eq!(
                takeover_progress(age, true),
                if age >= RELEASE_MS { Skip } else { LetQueueRun }
            );
            assert_eq!(
                takeover_progress(age, false),
                if age < DISPATCH_MS {
                    LetQueueRun
                } else if age < RELEASE_MS {
                    WaitForCurrent
                } else {
                    Skip
                }
            );
        }
        assert_eq!(takeover_progress(u64::MAX, true), Skip);
    }

    #[test]
    fn pump_checks_survive_a_brief_capture_and_remain_bounded() {
        use Progress::*;
        for owner in [Owner::Remote, Owner::LocalTouch, Owner::LocalNative] {
            for before in [false, true] {
                for during in [false, true] {
                    for after in [false, true] {
                        let mut p = delivered(owner, before, during, after);
                        for tick in 95..=150 {
                            for depth in [0, BURST_TAPS - 1, BURST_TAPS, u32::MAX] {
                                let should_wait = owner == Owner::LocalNative
                                    && ((if depth < 4 { 104 } else { 102 })..132).contains(&tick);
                                let expected = if !should_wait {
                                    Skip
                                } else if depth < BURST_TAPS
                                    || (depth < 2 * BURST_TAPS && tick < 100 + OVERLAP_MS)
                                {
                                    WaitForCurrent
                                } else {
                                    WaitForPrevious
                                };
                                assert_eq!(p.progress(tick, depth, 0), expected);
                            }
                        }
                        assert_eq!(p.progress(u64::MAX, 0, 0), Skip);
                        p.step(Disarm);
                        assert_eq!(p.progress(110, 0, 0), Skip);
                    }
                }
            }
        }
        let mut p = delivered(Owner::LocalNative, false, false, false);
        p.step(Observe {
            queued_taps: 0,
            captured: true,
            now: 101,
        });
        p.step(Observe {
            queued_taps: 0,
            captured: false,
            now: 102,
        });
        assert_eq!(p.progress(105, 0, 0), WaitForCurrent);
        p.step(Observe {
            queued_taps: 0,
            captured: false,
            now: 105,
        });
        assert_eq!(p.view(true).stage, Stage::Idle);
        assert_eq!(p.progress(105, 0, 0), Skip);
    }

    #[test]
    fn a_burst_can_use_the_first_poll_but_cannot_override_capture() {
        use Progress::*;
        for depth in [0, 1, 3, 4, 7, 8, u32::MAX] {
            for age in 0..=32 {
                for captured in [false, true] {
                    let mut p = delivered(Owner::LocalNative, false, false, false);
                    let poll = p.progress(100 + age, depth, 0);
                    let floor = if depth < 4 { 4 } else { 2 };
                    let ready = age >= floor && !captured;
                    if !captured {
                        assert_eq!(poll != Skip, ready && age < 32);
                    }
                    let outcome = p.step(decode(10, captured, 100 + age, depth).unwrap());
                    assert_eq!(outcome.accepted, 1);
                    assert_eq!(outcome.stage == Stage::Idle, ready || age >= 32);
                }
            }
        }
        let p = delivered(Owner::LocalNative, false, false, false);
        assert_eq!(p.progress(102, 4, 0), WaitForCurrent);
        assert_eq!(p.progress(102, 8, 0), WaitForPrevious);
        assert_eq!(p.progress(102, 8, 101), LetQueueRun);
    }

    #[test]
    fn a_late_probe_cannot_authorize_a_second_queued_release() {
        use Progress::*;
        let p = delivered(Owner::LocalNative, false, false, false);
        for tick in 96..=140 {
            for previous in [0, 99, 100, 101, 104, 113, 124, 131, u64::MAX] {
                for depth in [0, 3, 4, 7, 8] {
                    let normal = p.progress(tick, depth, 0);
                    let delayed = p.progress(tick, depth, previous);
                    if !((if depth < 4 { 104 } else { 102 })..132).contains(&tick) {
                        assert_eq!(delayed, Skip);
                    } else if previous > 100 && tick < previous.saturating_add(8) {
                        assert_eq!(delayed, LetQueueRun);
                    } else {
                        assert_eq!(delayed, normal);
                    }
                }
            }
        }
        assert_eq!(p.progress(104, 8, 0), WaitForPrevious);
        assert_eq!(p.progress(104, 7, 0), WaitForCurrent);
        assert_eq!(p.progress(130, 0, 122), WaitForCurrent);
        assert_eq!(p.progress(130, 4, 122), WaitForPrevious);
    }

    fn delivered(owner: Owner, before: bool, during: bool, after: bool) -> Session {
        let mut p = Session::default();
        for event in [
            Select(owner),
            Arrive,
            Press { captured: before },
            Pressed,
            Release { captured: during },
            Released {
                captured: after,
                now: 100,
            },
        ] {
            assert_eq!(p.step(event).accepted, 1);
        }
        assert_eq!(p.step(Release { captured: false }).accepted, 0);
        assert_eq!(
            p.step(Released {
                captured: false,
                now: 101
            })
            .accepted,
            0
        );
        p
    }

    #[test]
    fn only_an_unsettled_local_release_can_delay_the_next_placement() {
        for owner in [Owner::Remote, Owner::LocalNative, Owner::LocalTouch] {
            for before in [false, true] {
                for during in [false, true] {
                    for after in [false, true] {
                        let mut p = delivered(owner, before, during, after);
                        let acquired = !before && (during || after);
                        let wait = if owner == Owner::Remote {
                            0
                        } else if acquired && after {
                            RELEASE_MS
                        } else if owner == Owner::LocalNative {
                            DISPATCH_MS
                        } else {
                            0
                        };
                        assert_eq!(
                            p.view(true).stage,
                            if wait == 0 {
                                Stage::Idle
                            } else {
                                Stage::Draining
                            }
                        );
                        if wait != 0 {
                            let mut cancelled = p;
                            assert_eq!(cancelled.step(Invalidate).stage, Stage::Idle);
                            assert_eq!(
                                p.step(Observe {
                                    queued_taps: 0,
                                    captured: after,
                                    now: 99 + wait
                                })
                                .stage,
                                Stage::Draining
                            );
                            assert_eq!(
                                p.step(Observe {
                                    queued_taps: 0,
                                    captured: after,
                                    now: 100 + wait
                                })
                                .stage,
                                Stage::Idle
                            );
                        }
                        assert_eq!(p.step(Select(Owner::LocalNative)).accepted, 1);
                    }
                }
            }
        }
    }

    #[test]
    fn transient_capture_does_not_release_or_extend_the_dispatch_window() {
        for held_at_ack in [false, true] {
            let mut p = delivered(Owner::LocalNative, false, true, held_at_ack);
            for (elapsed, captured) in [(1, false), (2, true), (3, false)] {
                assert_eq!(
                    p.step(Observe {
                        queued_taps: 0,
                        captured,
                        now: 100 + elapsed,
                    })
                    .stage,
                    Stage::Draining
                );
                assert_eq!(p.step(Press { captured }).accepted, 0);
            }
            assert_eq!(
                p.step(Observe {
                    queued_taps: 0,
                    captured: true,
                    now: 100 + DISPATCH_MS,
                })
                .stage,
                Stage::Idle
            );
        }
    }

    #[test]
    fn late_capture_uses_the_original_deadline_and_retires_exactly_once() {
        let mut p = delivered(Owner::LocalNative, false, false, false);
        assert_eq!(
            p.step(Observe {
                queued_taps: 0,
                captured: true,
                now: 102
            })
            .stage,
            Stage::Draining
        );
        assert_eq!(
            p.step(Observe {
                queued_taps: 0,
                captured: true,
                now: 126
            })
            .stage,
            Stage::Draining
        );
        let mut expired = p;
        assert_eq!(
            expired
                .step(Observe {
                    queued_taps: 0,
                    captured: true,
                    now: 132
                })
                .stage,
            Stage::Idle
        );
        assert_eq!(
            p.step(Observe {
                queued_taps: 0,
                captured: false,
                now: 127
            })
            .stage,
            Stage::Idle
        );
        assert_eq!(
            p.step(Observe {
                queued_taps: 0,
                captured: true,
                now: 128
            })
            .accepted,
            0
        );
        assert_eq!(p.step(Select(Owner::Remote)).accepted, 1);
    }

    #[test]
    fn stationary_sampling_needs_the_same_native_placement() {
        use Action::*;
        let mut p = Session::default();
        for owner in [Owner::LocalTouch, Owner::Remote] {
            p.step(Select(owner));
            p.step(Arrive);
            assert_eq!(p.step(MoveDelivered).accepted, 0);
            assert_eq!(p.step(Sampled).accepted, 0);
        }
        p.step(Select(Owner::LocalNative));
        p.step(Arrive);
        assert_eq!(p.step(Sampled).accepted, 0);
        assert_eq!(p.step(MoveDelivered).hover, Hover::MoveDelivered);
        for event in [
            Arrive,
            Leave,
            Invalidate,
            Disarm,
            Select(Owner::Remote),
            Select(Owner::LocalTouch),
            Reset,
            Press { captured: false },
        ] {
            let mut changed = p;
            changed.step(event);
            assert_eq!(changed.step(Sampled).accepted, 0);
            let mut sampled = p;
            assert_eq!(sampled.step(Sampled).hover, Hover::Sampled);
            assert_ne!(sampled.step(event).hover, Hover::Sampled);
        }
        assert_eq!(p.step(Sampled).hover, Hover::Sampled);
        assert_eq!(p.step(Sampled).accepted, 0);
        assert_eq!(p.step(Press { captured: false }).hover, Hover::Positioned);
        assert_eq!(p.step(Pressed).hover, Hover::Ordered);
    }

    #[test]
    fn ordered_press_can_be_reused_at_the_same_placement() {
        let mut p = Session::default();
        p.step(Select(Owner::LocalNative));
        assert_eq!(p.step(Arrive).hover, Hover::Positioned);
        p.step(Press { captured: false });
        assert_eq!(p.step(Arrive).accepted, 0);
        assert_eq!(p.step(Pressed).hover, Hover::Ordered);
        let mut drag = p;
        assert_eq!(drag.step(Arrive).hover, Hover::Positioned);
        drag.step(Release { captured: true });
        assert_eq!(
            drag.step(Released {
                captured: false,
                now: 5
            })
            .hover,
            Hover::Positioned
        );
        p.step(Release { captured: true });
        p.step(Released {
            captured: false,
            now: 5,
        });
        assert_eq!(p.view(true).stage, Stage::Draining);
        assert_eq!(
            p.step(Observe {
                queued_taps: 0,
                captured: false,
                now: 5 + DISPATCH_MS,
            })
            .stage,
            Stage::Idle
        );
        let reuse = p.step(Select(Owner::LocalNative));
        assert_eq!(reuse.accepted, 1);
        assert_eq!(reuse.hover, Hover::Ordered);
        for action in [
            Leave,
            Invalidate,
            Disarm,
            Arrive,
            Select(Owner::LocalTouch),
            Select(Owner::Remote),
            Reset,
        ] {
            let mut changed = p;
            assert_ne!(changed.step(action).hover, Hover::Ordered);
            assert_ne!(
                changed.step(Select(Owner::LocalNative)).hover,
                Hover::Ordered
            );
        }
    }

    #[test]
    fn every_reachable_session_rejects_invalid_or_stale_transitions() {
        // Close the finite transition graph, including cancellation in flight.
        // Include both sides of both deadlines. A graph containing only
        // sub-dispatch ticks cannot reach the ordered idle state again.
        const TIMES: [u64; 6] = [
            0,
            DISPATCH_MS - 1,
            DISPATCH_MS,
            RELEASE_MS - 1,
            RELEASE_MS,
            RELEASE_MS + 1,
        ];
        let mut reachable = [Session::default(); 192];
        let mut n = 1;
        let mut next = 0;
        while next < n {
            let original = reachable[next];
            next += 1;
            for code in 1..=16 {
                for captured in [false, true] {
                    for tick in TIMES {
                        let mut p = original;
                        let action = decode(code, captured, tick, 0).unwrap();
                        let result = p.step(action);
                        if matches!(action, Withdrawn) {
                            let permitted = original.owner == Owner::LocalNative
                                && matches!(original.gesture, Gesture::Pressing { .. });
                            assert_eq!(result.accepted != 0, permitted);
                            if permitted {
                                assert_eq!(result.stage, Stage::Idle);
                                assert_eq!(result.hover, Hover::Away);
                                assert_eq!(result.owner, Owner::LocalNative);
                            }
                        }
                        if result.accepted == 0 {
                            assert_eq!(p, original);
                        }
                        if result.owner == Owner::None {
                            assert_eq!(p, Session::default());
                        }
                        if matches!(result.hover, Hover::Sampled | Hover::MoveDelivered) {
                            assert_eq!(result.owner, Owner::LocalNative);
                            assert_eq!(result.stage, Stage::Idle);
                            if result.hover != original.hover {
                                match result.hover {
                                    Hover::Sampled => {
                                        assert_eq!(original.hover, Hover::MoveDelivered);
                                        assert!(matches!(action, Sampled));
                                    }
                                    Hover::MoveDelivered => {
                                        assert_eq!(original.hover, Hover::Positioned);
                                        assert!(matches!(action, MoveDelivered));
                                    }
                                    _ => unreachable!(),
                                }
                            }
                        }
                        if result.hover == Hover::Ordered {
                            assert_eq!(result.owner, Owner::LocalNative);
                            assert!(
                                original.hover == Hover::Ordered
                                    || (result.accepted != 0 && matches!(action, Pressed))
                            );
                        }
                        if result.stage == Stage::Draining {
                            assert!(result.owner.local());
                        }
                        if matches!(action, Reset) {
                            assert_eq!(p, Session::default());
                        }
                        if !matches!(original.gesture, Gesture::Idle) && !matches!(action, Reset) {
                            assert_eq!(result.owner, original.owner);
                        }
                        if result.accepted != 0 {
                            match action {
                                Pressed => {
                                    assert!(matches!(original.gesture, Gesture::Pressing { .. }))
                                }
                                Release { .. } => {
                                    assert!(matches!(original.gesture, Gesture::Held { .. }))
                                }
                                Released { .. } => {
                                    assert!(matches!(original.gesture, Gesture::Releasing { .. }))
                                }
                                _ => (),
                            }
                        }
                        if !reachable[..n].contains(&p) {
                            reachable[n] = p;
                            n += 1;
                        }
                    }
                }
            }
        }
        // For each placement and actual owner there is one idle state,
        // two pressing, two held and three releasing states. Only a native
        // owner can drain four capture types. Local touch can drain one.
        const ACTIVE: usize = 1 + 2 + 2 + 3;
        const NON_ORDERED: usize = 1 + 2 * (3 * ACTIVE + 5 * TIMES.len());
        assert_eq!(
            reachable[..n]
                .iter()
                .filter(|p| matches!(p.hover, Hover::Away | Hover::Positioned))
                .count(),
            NON_ORDERED
        );
        // Native-only ordered placement, plus the two idle sampling states.
        assert_eq!(n, NON_ORDERED + ACTIVE + 4 * TIMES.len() + 2);
        for code in [0, 17, u32::MAX] {
            assert!(decode(code, false, 0, 0).is_none());
        }
    }
}
