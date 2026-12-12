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
        captured_before: bool,
    },
    Draining {
        until: u64,
    },
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Session {
    owner: Owner,
    gesture: Gesture,
    hover: bool,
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
    pub hover: u8,
    pub accepted: u8,
}

#[derive(Clone, Copy, Debug)]
pub enum Action {
    Select(Owner),
    Arrive,
    Leave,
    Press { captured: bool },
    Pressed,
    Release,
    Released { until: Option<u64> },
    Observe { captured: bool, now: u64 },
    Disarm,
    Invalidate,
    Reset,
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
            hover: self.hover as u8,
            accepted: accepted as u8,
        }
    }

    fn advance(&mut self, action: Action) -> bool {
        use Gesture::*;
        match (self.gesture, action) {
            (_, Action::Reset) => *self = Self::default(),
            (_, Action::Select(Owner::None)) => return false,
            (Idle, Action::Select(next)) => {
                if next.local() != self.owner.local() {
                    self.hover = false;
                }
                self.owner = next;
            }
            // A change of source requires a real handoff, never an accidental
            // release from someone else's button.
            (Held { .. }, Action::Select(next)) if next == self.owner => {}
            (_, Action::Arrive) if self.owner != Owner::None => self.hover = true,
            (_, Action::Leave) => self.hover = false,
            (Idle, Action::Press { captured }) if self.owner != Owner::None => {
                self.gesture = Pressing {
                    captured_before: captured,
                };
            }
            (Pressing { captured_before }, Action::Pressed) => {
                self.gesture = Held { captured_before }
            }
            (Held { captured_before }, Action::Release) => {
                self.gesture = Releasing { captured_before }
            }
            (Releasing { captured_before }, Action::Released { until }) => {
                // A receiver that already had capture before the press can
                // retain it for its entire lifetime. Never wait on it.
                self.gesture = match until {
                    Some(until) if !captured_before && self.owner.local() => Draining { until },
                    _ => Idle,
                };
            }
            (Draining { until }, Action::Observe { captured, now }) => {
                if !captured || now >= until {
                    self.gesture = Idle;
                }
            }
            (Draining { .. }, Action::Invalidate) | (_, Action::Disarm) => self.gesture = Idle,
            (_, Action::Invalidate) => {}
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
pub fn decode(code: u32, captured: bool, tick: u64) -> Option<Action> {
    use Action::*;
    Some(match code {
        1 => Select(Owner::Remote),
        2 => Select(Owner::LocalTouch),
        3 => Select(Owner::LocalNative),
        4 => Arrive,
        5 => Leave,
        6 => Press { captured },
        7 => Pressed,
        8 => Release,
        9 => Released {
            until: captured.then_some(tick),
        },
        10 => Observe {
            captured,
            now: tick,
        },
        11 => Disarm,
        12 => Invalidate,
        13 => Reset,
        _ => return None,
    })
}

#[cfg(test)]
mod tests {
    use super::{Action::*, *};

    #[test]
    fn only_new_local_capture_can_delay_the_next_placement() {
        for owner in [Owner::Remote, Owner::LocalNative, Owner::LocalTouch] {
            for before in [false, true] {
                for after in [false, true] {
                    let mut p = Session::default();
                    for event in [
                        Select(owner),
                        Arrive,
                        Press { captured: before },
                        Pressed,
                        Release,
                        Released {
                            until: after.then_some(32),
                        },
                    ] {
                        assert_eq!(p.step(event).accepted, 1);
                    }
                    let wait = owner.local() && !before && after;
                    assert_eq!(
                        p.view(true).stage,
                        if wait { Stage::Draining } else { Stage::Idle }
                    );
                    if wait {
                        let mut expired = p;
                        assert_eq!(
                            expired
                                .step(Observe {
                                    captured: true,
                                    now: 31
                                })
                                .stage,
                            Stage::Draining
                        );
                        assert_eq!(
                            expired
                                .step(Observe {
                                    captured: true,
                                    now: 32
                                })
                                .stage,
                            Stage::Idle
                        );
                        let mut invalidated = p;
                        assert_eq!(invalidated.step(Invalidate).stage, Stage::Idle);
                        assert_eq!(
                            p.step(Observe {
                                captured: false,
                                now: 1
                            })
                            .stage,
                            Stage::Idle
                        );
                    }
                    assert_eq!(p.step(Release).accepted, 0);
                    assert_eq!(p.step(Released { until: None }).accepted, 0);
                    assert_eq!(p.step(Select(Owner::LocalNative)).accepted, 1);
                }
            }
        }
    }

    #[test]
    fn every_reachable_session_rejects_invalid_or_stale_transitions() {
        // Close the finite transition graph, including cancellation in flight.
        let mut reachable = [Session::default(); 128];
        let mut n = 1;
        let mut next = 0;
        while next < n {
            let original = reachable[next];
            next += 1;
            for code in 1..=13 {
                for captured in [false, true] {
                    for tick in [0, 1, 2] {
                        let mut p = original;
                        let action = decode(code, captured, tick).unwrap();
                        let result = p.step(action);
                        if result.accepted == 0 {
                            assert_eq!(p, original);
                        }
                        if result.owner == Owner::None {
                            assert_eq!(p, Session::default());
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
                                Release => {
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
        assert_eq!(n, 55);
        for code in [0, 14, u32::MAX] {
            assert!(decode(code, false, 0).is_none());
        }
    }
}
