// SPDX-License-Identifier: GPL-3.0-only
//! One controller owns each request, from queue admission to first frame and
//! retirement. A retry is a new attempt even if HWND and PID do not change.
#![forbid(unsafe_code)]

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(u32)]
pub enum Phase {
    #[default]
    Idle,
    Starting,
    TryingFastAdapter,
    TryingGdi,
    Playing,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(u32)]
pub enum Action {
    #[default]
    Ignore,
    Queue,
    Activate,
    RetryOnDisplay,
    RetryWithGdi,
    Fail,
    Retire,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
pub struct Run {
    pub generation: u64,
    pub phase: Phase,
    pub action: Action,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Event {
    Begin {
        prefer_fast: bool,
    },
    Presented,
    Failed {
        can_change_adapter: bool,
        can_change_capture: bool,
    },
    Stop,
}

impl Run {
    fn next(self, phase: Phase, action: Action) -> Self {
        match self.generation.checked_add(1) {
            Some(generation) => Self {
                generation,
                phase,
                action,
            },
            None => self.finish(Action::Fail),
        }
    }

    fn finish(self, action: Action) -> Self {
        Self {
            generation: self.generation,
            phase: Phase::Idle,
            action,
        }
    }

    fn ignore(self) -> Self {
        Self {
            action: Action::Ignore,
            ..self
        }
    }

    pub fn transition(self, observed: u64, event: Event) -> Self {
        use Phase::*;
        if let Event::Begin { prefer_fast } = event {
            return self.next(
                if prefer_fast {
                    TryingFastAdapter
                } else {
                    Starting
                },
                Action::Queue,
            );
        }
        if self.phase == Idle || observed != self.generation {
            return self.ignore();
        }
        match event {
            Event::Presented if self.phase != Playing => Self {
                generation: observed,
                phase: Playing,
                action: Action::Activate,
            },
            Event::Failed {
                can_change_adapter,
                can_change_capture,
            } => {
                // After leaving the automatically selected adapter, a capture
                // retry must not send us back to it. Live errors are terminal.
                if self.phase == TryingFastAdapter && can_change_adapter {
                    self.next(Starting, Action::RetryOnDisplay)
                } else if matches!(self.phase, TryingFastAdapter | Starting) && can_change_capture {
                    self.next(TryingGdi, Action::RetryWithGdi)
                } else {
                    self.finish(Action::Fail)
                }
            }
            Event::Stop => self.finish(Action::Retire),
            _ => self.ignore(),
        }
    }

    // Raw values must be validated before constructing any enum. The last
    // action was an output only and is deliberately absent from the request.
    pub fn dispatch(
        generation: u64,
        phase: u32,
        observed: u64,
        code: u32,
        capabilities: u32,
    ) -> Self {
        use Phase::*;
        let mut state = Self {
            generation,
            ..Self::default()
        };
        state.phase = match phase {
            0 => Idle,
            1 => Starting,
            2 => TryingFastAdapter,
            3 => TryingGdi,
            4 => Playing,
            _ => return state.finish(Action::Fail),
        };
        state.command(observed, code, capabilities)
    }

    fn command(&mut self, observed: u64, code: u32, capabilities: u32) -> Self {
        let event = match (code, capabilities) {
            (1, 0..=1) => Event::Begin {
                prefer_fast: capabilities != 0,
            },
            (2, 0) => Event::Presented,
            (3, 0..=3) => Event::Failed {
                can_change_adapter: capabilities & 1 != 0,
                can_change_capture: capabilities & 2 != 0,
            },
            (4, 0) => Event::Stop,
            _ => return self.ignore(),
        };
        *self = self.transition(observed, event);
        *self
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_repeated_source_is_not_a_repeated_attempt() {
        let mut r = Run::default();
        let a = r.command(0, 1, 1);
        let b = r.command(a.generation, 1, 1);
        assert!(b.generation > a.generation);
        for code in 2..=4 {
            assert_eq!(r.command(a.generation, code, 3), b.ignore());
        }
        assert_eq!(r.command(b.generation, 2, 0).action, Action::Activate);
        assert_eq!(r.command(b.generation, 2, 0).action, Action::Ignore);
        assert_eq!(r.command(b.generation, 3, 3).action, Action::Fail);
        assert_eq!(r.phase, Phase::Idle);
        assert_eq!(r.command(b.generation, 2, 0).action, Action::Ignore);
    }

    #[test]
    fn wire_values_are_checked_before_interpreting_a_controller_command() {
        use Phase::*;
        let ticket = u64::from(u32::MAX) + 42;
        for phase in [Idle, Starting, TryingFastAdapter, TryingGdi, Playing] {
            for observed in [ticket, ticket - 1] {
                for code in [0, 1, 2, 3, 4, 5, u32::MAX] {
                    for flags in [0, 1, 2, 3, 4, u32::MAX] {
                        let mut r = Run {
                            generation: ticket,
                            phase,
                            action: Action::Queue,
                        };
                        let next = Run::dispatch(ticket, phase as u32, observed, code, flags);
                        assert_eq!(next, r.command(observed, code, flags));
                        if !matches!((code, flags), (1, 0..=1) | (2 | 4, 0) | (3, 0..=3)) {
                            assert_eq!(
                                (next.generation, next.phase, next.action),
                                (ticket, phase, Action::Ignore)
                            );
                        }
                    }
                }
            }
        }
        for phase in [5, u32::MAX] {
            let invalid = Run::dispatch(ticket, phase, ticket, 1, 0);
            assert_eq!(
                (invalid.generation, invalid.phase, invalid.action),
                (ticket, Idle, Action::Fail)
            );
        }
    }

    #[test]
    fn retries_do_not_loop_or_change_a_pinned_adapter() {
        for pref in [0, 1] {
            for initial in 0..4 {
                for later in 0..4 {
                    let mut r = Run::default();
                    r.command(0, 1, pref);
                    let first = r;
                    let second = r.command(first.generation, 3, initial);
                    assert_eq!(
                        second.action == Action::RetryOnDisplay,
                        pref == 1 && initial & 1 != 0
                    );
                    if second.phase != Phase::Idle {
                        assert_ne!(first.generation, second.generation);
                        assert_eq!(r.command(first.generation, 2, 0), second.ignore());
                    }
                    let third = r.command(second.generation, 3, later);
                    assert_ne!(third.action, Action::RetryOnDisplay);
                    if third.phase != Phase::Idle {
                        assert_eq!(third.action, Action::RetryWithGdi);
                        assert_eq!(r.command(third.generation, 3, 3).action, Action::Fail);
                    }
                    assert_eq!(r.phase, Phase::Idle);
                }
            }
        }
    }

    #[test]
    fn cancellation_rejects_all_late_feedback_and_tickets_never_wrap() {
        let mut r = Run::default();
        for _ in 0..100_000 {
            let id = r.command(0, 1, 1).generation;
            assert_ne!(id, 0);
            assert_eq!(r.command(id, 4, 0).action, Action::Retire);
            for (code, flags) in [(2, 0), (3, 3), (4, 0), (999, 0)] {
                assert_eq!(r.command(id, code, flags).action, Action::Ignore);
                assert_eq!(r.phase, Phase::Idle);
            }
        }
        r.generation = u64::MAX;
        assert_eq!(r.command(0, 1, 0).action, Action::Fail);
        assert_eq!(r.generation, u64::MAX);
    }
}
