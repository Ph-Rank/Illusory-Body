// SPDX-License-Identifier: GPL-3.0-only
use super::*;
use stream::{Movement, Route};
const L: Edge = Edge {
    message: 0x202,
    data: 0,
    physical: Point { x: 321, y: 232 },
};
const DOWN: Edge = Edge {
    message: 0x201,
    ..L
};
const EPOCH: Epoch = Epoch {
    layout: 13,
    physical: 5,
    unrouted: 53,
};

fn at(time: u32) -> Stamp {
    Stamp {
        now: time as u64 + 123,
        time,
        epoch: EPOCH,
    }
}
fn movement(dx: i32) -> Sample {
    Sample {
        proposed: Point {
            x: 321 + dx,
            y: 232,
        },
        before: L.physical,
        ..Sample::default()
    }
}
fn assert_empty(c: Commands) {
    assert_eq!(c.movement, Movement::None);
    assert_eq!(c.prior_edge.message, 0);
}

#[test]
fn raw_before_hook_keeps_next_motion_behind_release() {
    let mut s = Stream::default();
    assert_empty(s.on_raw(at(10), Point::default(), false, L));
    s.on_motion(at(11), movement(7));
    assert_empty(s.on_raw(at(11), Point { x: 7, y: 0 }, false, Edge::default()));
    let up = s.on_button(at(10), L, ButtonOrder::HeldUp);
    assert_eq!(up.route, Route::ReleaseFirst);
    assert_empty(up);
    let m = s.advance(at(19));
    assert_eq!(m.movement, Movement::Relative);
    assert_eq!(m.position.x, 7);
    assert_eq!(m.deadline, 0);
}

#[test]
fn hook_before_raw_obeys_the_release_packet() {
    for moved in [true, false] {
        let mut s = Stream::default();
        s.on_motion(at(12), movement(7));
        assert_eq!(
            s.on_button(at(13), L, ButtonOrder::HeldUp).route,
            Route::Consumed
        );
        assert_empty(s.advance(at(21)));
        let up = s.on_raw(
            at(13),
            Point {
                x: if moved { 7 } else { 0 },
                y: 0,
            },
            false,
            L,
        );
        assert_eq!(up.prior_edge.message, L.message);
        assert_eq!(up.prior_edge.physical, L.physical);
        assert_eq!(
            up.movement,
            if moved {
                Movement::Relative
            } else {
                Movement::None
            }
        );
        let next = s.advance(at(40));
        assert_eq!(next.prior_edge.message, 0);
        assert_eq!(
            next.movement,
            if moved {
                Movement::None
            } else {
                Movement::Relative
            }
        );
    }
}

#[test]
fn missing_counterpart_does_not_synthesize_or_repeat_buttons() {
    let mut s = Stream::default();
    s.on_raw(at(1), Point::default(), false, L);
    assert_empty(s.advance(at(19)));
    s.on_motion(at(20), movement(5));
    s.on_button(at(20), L, ButtonOrder::HeldUp);
    assert_empty(s.advance(at(37)));
    let first = s.advance(at(38));
    assert_eq!(first.prior_edge.message, L.message);
    assert_eq!(first.position.x, 5);
    assert_empty(s.advance(at(100)));
}

#[test]
fn new_input_epochs_cannot_replay_old_displacements_or_releases() {
    for epoch in [
        Epoch {
            layout: 14,
            ..EPOCH
        },
        Epoch {
            physical: 6,
            ..EPOCH
        },
        Epoch {
            unrouted: 54,
            ..EPOCH
        },
    ] {
        let mut s = Stream::default();
        s.on_motion(at(2), movement(20));
        s.on_button(at(3), L, ButtonOrder::HeldUp);
        let c = s.advance(Stamp { epoch, ..at(35) });
        assert_empty(c);
        assert_eq!(c.deadline, 0);
    }
}

#[test]
fn raw_correction_is_consumed_once() {
    let mut s = Stream::default();
    s.on_raw(at(1), Point::default(), false, L);
    s.on_motion(at(2), movement(450));
    for t in 2..6 {
        assert_empty(s.on_raw(at(t), Point { x: 4, y: 0 }, false, Edge::default()));
    }
    assert_eq!(
        s.on_button(at(1), L, ButtonOrder::HeldUp).route,
        Route::ReleaseFirst
    );
    assert_eq!(s.advance(at(22)).position.x, 4);
}

#[test]
fn delayed_raw_fallback_and_wraparound_respect_device_time() {
    let mut s = Stream::default();
    s.on_motion(
        Stamp {
            time: u32::MAX,
            ..at(1)
        },
        movement(5),
    );
    let c = s.on_raw(at(1), Point { x: 5, y: 0 }, false, Edge::default());
    assert_eq!(c.position.x, 5);
    s.on_raw(
        Stamp {
            time: u32::MAX,
            ..at(2)
        },
        Point::default(),
        false,
        L,
    );
    assert_eq!(
        s.on_button(at(3), L, ButtonOrder::HeldUp).route,
        Route::ReleaseFirst
    );
    for t in 10..16 {
        assert_eq!(s.on_motion(at(t), movement(1)).deadline, at(10).now + 8);
    }
    assert_eq!(s.advance(at(18)).position.x, 6);
}

#[test]
fn unrelated_raw_inputs_cannot_confirm_an_edge_or_teleport() {
    let mut s = Stream::default();
    let x1 = Edge {
        message: 0x20c,
        data: 1 << 16,
        ..L
    };
    let x2 = Edge {
        data: 2 << 16,
        ..x1
    };
    s.on_raw(at(1), Point::default(), false, x1);
    assert_eq!(
        s.on_button(at(1), x2, ButtonOrder::HeldUp).route,
        Route::Continue
    );
    s.on_motion(at(3), movement(3));
    assert_empty(s.on_raw(at(2), Point { x: 2, y: 0 }, false, Edge::default()));
    assert_empty(s.on_raw(at(3), Point { x: 70, y: 90 }, true, Edge::default()));
    let c = s.on_raw(at(3), Point { x: 324, y: 231 }, true, Edge::default());
    assert_eq!(c.movement, Movement::Absolute);
    assert_eq!(c.position, Point { x: 324, y: 232 });
}

#[test]
fn later_button_drains_earlier_release_exactly_once() {
    let mut s = Stream::default();
    s.on_motion(at(2), movement(2));
    s.on_button(at(3), L, ButtonOrder::HeldUp);
    let down = Edge {
        message: 0x201,
        ..L
    };
    let c = s.on_button(at(4), down, ButtonOrder::Press);
    assert_eq!(c.route, Route::Continue);
    assert_eq!(c.position.x, 2);
    assert_eq!(c.prior_edge.message, L.message);
    assert_empty(s.advance(at(30)));
}

#[test]
fn placement_and_acceleration_use_physical_origins() {
    let sample = Sample {
        before: Point { x: 860, y: 550 },
        placements: [L.physical; 3],
        valid: 1,
        ..movement(9)
    };
    for raw in [None, Some(Point { x: 4, y: 0 })] {
        assert_eq!(sample.relative(raw), Point { x: 9, y: 0 });
    }
    assert_eq!(movement(8).relative(Some(Point { x: 3, y: 0 })).x, 8);
    let extreme = Sample {
        before: Point {
            x: i32::MIN,
            y: i32::MAX,
        },
        proposed: Point {
            x: i32::MAX,
            y: i32::MIN,
        },
        ..Sample::default()
    };
    assert_eq!(
        extreme.relative(None),
        Point {
            x: i32::MAX,
            y: i32::MIN
        }
    );
}

#[test]
fn hook_edges_are_emitted_once_in_order_within_each_epoch() {
    // Give every hook edge a distinct position. An equal count alone
    // would miss losing one edge and delivering another one twice.
    for mut code in 0..7u32.pow(6) {
        let mut s = Stream::default();
        let mut epoch = EPOCH;
        let mut expected = [Edge::default(); 6];
        let (mut hooks, mut delivered) = (0, 0);
        for i in 0..=6 {
            let stamp = Stamp {
                epoch,
                ..at(if i == 6 { 64 } else { i * 4 })
            };
            let action = if i == 6 { 6 } else { code % 7 };
            code /= 7;
            let mut incoming = Edge::default();
            let c = match action {
                0 => s.on_motion(stamp, movement(2)),
                1 => s.on_raw(stamp, Point::default(), false, L),
                2 | 4 => {
                    let (edge, order) = if action == 2 {
                        (L, ButtonOrder::HeldUp)
                    } else {
                        (DOWN, ButtonOrder::Press)
                    };
                    incoming = edge;
                    incoming.physical.y += i as i32;
                    expected[hooks] = incoming;
                    hooks += 1;
                    s.on_button(stamp, incoming, order)
                }
                3 => s.on_raw(stamp, Point { x: 323, y: 232 }, true, Edge::default()),
                5 => {
                    epoch.layout += 1;
                    hooks = 0;
                    delivered = 0;
                    continue;
                }
                _ => s.advance(stamp),
            };
            if c.route == Route::Consumed {
                incoming = Edge::default();
            }
            for edge in [c.prior_edge, incoming] {
                if edge.message == 0 {
                    continue;
                }
                assert!(delivered < hooks);
                assert_eq!(edge.message, expected[delivered].message);
                assert_eq!(edge.physical, expected[delivered].physical);
                delivered += 1;
            }
        }
        assert_eq!(delivered, hooks);
        assert_eq!(s.deadline(), 0);
    }
}

#[test]
fn concurrent_position_requires_exact_relative_evidence() {
    let from = Point { x: 586, y: 445 };
    let to = Point { x: 591, y: 447 };
    let counts = Point { x: 9, y: 4 };
    for (before, other) in [(from, to), (to, from)] {
        let mut sample = Sample {
            before,
            proposed: other + counts,
            placements: [Point::default(), Point::default(), other],
            ..Sample::default()
        };
        let measured = sample.proposed - before;
        assert_eq!(sample.relative(Some(counts)), measured);
        sample.valid = 1 << 3;
        assert_eq!(sample.relative(None), measured);
        assert_eq!(sample.relative(Some(Point { x: 9, y: 5 })), measured);
        assert_eq!(sample.relative(Some(counts)), counts);
        // A fallback motion without raw evidence keeps its Windows delta.
        let mut stream = Stream::default();
        stream.on_motion(at(1), sample);
        assert_eq!(stream.advance(at(100)).position, measured);
        stream.on_motion(at(120), sample);
        let raw = stream.on_raw(at(120), counts, false, Edge::default());
        assert_eq!(raw.position, counts);
        assert_eq!(raw.movement, Movement::Relative);
    }
}

#[test]
fn press_uses_the_device_class_of_its_motion() {
    for absolute in [false, true] {
        for raw_first in [false, true] {
            let mut s = Stream::default();
            s.remember_device(EPOCH, !absolute);
            let motion = movement(480);
            let raw = if absolute {
                motion.proposed
            } else {
                Point { x: 240, y: 0 }
            };
            s.on_motion(at(1), motion);
            let committed = if raw_first {
                let m = s.on_raw(at(1), raw, absolute, Edge::default());
                let down = s.on_button(at(1), DOWN, ButtonOrder::Press);
                assert_eq!(down.route, Route::Continue);
                assert_empty(down);
                m
            } else {
                let down = s.on_button(at(1), DOWN, ButtonOrder::Press);
                assert_eq!(down.route, Route::Consumed);
                assert_empty(down);
                let m = s.on_raw(at(1), raw, absolute, Edge::default());
                assert_eq!(m.prior_edge.message, DOWN.message);
                assert_eq!(m.prior_edge.physical, DOWN.physical);
                m
            };
            assert_eq!(
                committed.movement,
                if absolute {
                    Movement::Absolute
                } else {
                    Movement::Relative
                }
            );
            assert_eq!(committed.position.x, if absolute { 801 } else { 480 });
            assert_empty(s.advance(at(50)));
        }
    }
}

#[test]
fn delayed_press_is_bounded_ordered_and_cancelled_with_its_epoch() {
    for variant in 0..6 {
        let mut s = Stream::default();
        assert_eq!(
            s.on_button(at(1), DOWN, ButtonOrder::Press).route,
            Route::Continue
        );
        s.on_motion(at(2), movement(4));
        let down = s.on_button(at(6), DOWN, ButtonOrder::Press);
        assert_eq!(down.deadline, at(10).now);
        assert_eq!(down.route, Route::Consumed);
        assert_empty(s.on_raw(at(1), movement(4).proposed, true, Edge::default()));
        assert_empty(s.on_raw(at(7), movement(99).proposed, true, Edge::default()));
        assert_empty(s.advance(at(9)));
        let prior = match variant {
            0 => s.advance(at(10)),
            1 => s.on_motion(at(10), movement(3)),
            2 => s.on_button(at(10), L, ButtonOrder::Other),
            3 => s.on_button(at(10), DOWN, ButtonOrder::Press),
            _ => {
                let mut next = at(10);
                if variant == 4 {
                    next.epoch.layout += 1;
                } else {
                    next.epoch.physical += 1;
                }
                assert_empty(s.advance(next));
                assert_empty(s.advance(at(50)));
                continue;
            }
        };
        assert_eq!(prior.route, Route::Continue);
        assert_eq!(prior.position.x, 4);
        assert_eq!(prior.prior_edge.message, DOWN.message);
        let next = s.advance(at(50));
        assert_eq!(next.prior_edge.message, 0);
        assert_eq!(next.position.x, if variant == 1 { 3 } else { 0 });
    }
}

#[test]
fn merged_motion_accepts_only_the_proved_placement_once() {
    let raw = Point { x: 8, y: 2 };
    let warp = Point { x: 5, y: 2 };
    let plain = Sample {
        proposed: L.physical + raw,
        before: L.physical,
        ..Sample::default()
    };
    let crossed = Sample {
        before: L.physical + warp,
        placements: [Point::default(), Point::default(), L.physical],
        valid: 1 << 3,
        ..plain
    };
    let sum = raw + raw + raw;
    for i in 0..3 {
        let mut stream = Stream::default();
        for j in 0..3 {
            stream.on_motion(at(1 + j), if i == j { crossed } else { plain });
        }
        assert_eq!(stream.deadline(), at(1).now + 8);
        let press = stream.on_button(at(4), L, ButtonOrder::Press);
        assert_eq!(press.route, Route::Consumed);
        let result = stream.on_raw(at(4), sum, false, Edge::default());
        assert_eq!(result.position, sum);
        assert_eq!(result.prior_edge, L);
        assert_empty(stream.on_raw(at(5), sum, false, Edge::default()));
    }
    for y in [4, 5, 7] {
        let mut stream = Stream::default();
        for sample in [plain, crossed, plain] {
            stream.on_motion(at(1), sample);
        }
        let result = stream.on_raw(at(2), Point { x: sum.x, y }, false, Edge::default());
        assert_eq!(result.position, sum - warp);
    }

    // A real reversal can cancel a placement-sized move. If raw already
    // proves the sum, a last-event-only correction would count it twice.
    let mut stream = Stream::default();
    stream.on_motion(
        at(1),
        Sample {
            proposed: L.physical + warp,
            ..plain
        },
    );
    stream.on_motion(at(2), crossed);
    assert_eq!(
        stream.on_raw(at(2), raw, false, Edge::default()).position,
        raw
    );
}

#[test]
fn enhanced_precision_preserves_gain_and_requires_both_axes_for_a_reversal() {
    let raw = Point { x: -8, y: -2 };
    for (measured, correct) in [
        (Point { x: 8, y: 3 }, true),
        (Point { x: -17, y: -5 }, false),
        (Point { x: 8, y: -2 }, false),
        (Point { x: 8, y: 0 }, false),
    ] {
        let sample = Sample {
            before: L.physical,
            proposed: L.physical + measured,
            placements: [
                Point::default(),
                Point::default(),
                L.physical + measured - raw,
            ],
            valid: 1 << 4,
            ..Sample::default()
        };
        assert_eq!(sample.linear_offset(measured), Point::default());
        assert_eq!(sample.relative(None), measured);
        assert_eq!(
            sample.relative(Some(raw)),
            if correct { raw } else { measured }
        );
        assert_eq!(sample.relative(Some(Point { x: -7, y: -2 })), measured);
    }
}

fn linear_step(delta: Point, other: Point) -> Sample {
    let proposed = L.physical + delta;
    Sample {
        proposed,
        before: L.physical,
        placements: [Point::default(), Point::default(), proposed - other],
        valid: 1 << 3,
        ..Sample::default()
    }
}

#[test]
fn earlier_part_of_one_device_burst_can_complete_the_two_axis_proof() {
    let mut s = Stream::default();
    let delta = Point { x: -8, y: -2 };
    let middle = Point { x: -12, y: -3 };
    let first = Stamp {
        time: u32::MAX - 9,
        ..at(0)
    };
    let last = Stamp { time: 6, ..at(3) };
    s.on_motion(first, linear_step(delta, delta));
    s.on_motion(first, linear_step(middle, delta));
    s.on_motion(last, linear_step(delta, delta));
    let early = Stamp {
        time: first.time,
        ..at(4)
    };
    assert_empty(s.on_raw(early, delta + delta, false, Edge::default()));
    let final_part = Stamp {
        time: last.time,
        ..at(5)
    };
    let complete = s.on_raw(final_part, delta, false, Edge::default());
    assert_eq!(complete.position, delta + delta + delta);
    assert_eq!(s.deadline(), 0);
    assert_empty(s.advance(at(8)));
}

#[test]
fn pending_prefix_survives_a_real_reversal_but_not_a_new_gesture() {
    let a = Point { x: 4, y: -2 };
    let b = Point { x: -15, y: 3 };
    let c = Point { x: 4, y: -1 };
    let d = Point { x: -8, y: -3 };
    let observed = Point { x: 9, y: 0 };
    let pending = || {
        let mut s = Stream::default();
        for (i, sample) in [
            linear_step(a, a),
            linear_step(b, b),
            linear_step(observed, c),
            linear_step(d, d),
        ]
        .into_iter()
        .enumerate()
        {
            s.on_motion(at(i as u32), sample);
        }
        let prefix = s.on_raw(at(4), a, false, Edge::default());
        assert_empty(prefix);
        assert_eq!(prefix.route, Route::Consumed);
        assert_eq!(prefix.deadline, at(8).now);
        s
    };
    for remainder in [&[b + c + d][..], &[b, c + d][..], &[b, c, d][..]] {
        let mut s = pending();
        let mut writes = 0;
        for &piece in remainder {
            let result = s.on_raw(at(6), piece, false, Edge::default());
            if result.movement != Movement::None {
                writes += 1;
                assert_eq!(result.position, a + b + c + d);
            }
        }
        assert_eq!(writes, 1);
        assert_eq!(s.deadline(), 0);
    }
    let mut s = pending();
    assert_eq!(s.advance(at(8)).position, a + b + observed + d);
    assert_empty(s.on_raw(at(9), b + c + d, false, Edge::default()));
    for (button, order) in [(DOWN, ButtonOrder::Press), (L, ButtonOrder::HeldUp)] {
        let mut s = pending();
        let next = s.on_button(at(5), button, order);
        assert_eq!(next.route, Route::Continue);
        assert_eq!(next.position, a + b + observed + d);
        assert_eq!(next.deadline, 0);
        assert_empty(s.on_raw(at(6), b + c + d, false, Edge::default()));
    }
    let mut s = pending();
    let changed = Stamp {
        epoch: Epoch {
            layout: 77,
            ..EPOCH
        },
        ..at(5)
    };
    assert_empty(s.on_raw(changed, b + c + d, false, Edge::default()));
    assert_eq!(s.deadline(), 0);
}

#[test]
fn no_hardware_proof_for_an_imaginary_zero_length_final_move() {
    let mut s = Stream::default();
    let first = Point { x: -10, y: -2 };
    let last = Point { x: 4, y: 1 };
    s.on_motion(at(0), linear_step(first, first));
    s.on_motion(at(3), linear_step(last, Point::default()));
    s.on_button(at(3), DOWN, ButtonOrder::Press);
    let report = s.on_raw(at(4), first, false, Edge::default());
    assert_eq!(report.position, first + last);
    assert_eq!(report.prior_edge, DOWN);
}

#[test]
fn an_isolated_crossing_can_cancel_one_axis_while_reversing_the_other() {
    let raw = Point { x: -8, y: -2 };
    for (observed, expected) in [
        (Point { x: 2, y: 0 }, raw),
        (Point { x: 0, y: 2 }, raw),
        (Point { x: 2, y: -1 }, Point { x: 2, y: -1 }),
        (Point { x: -2, y: 0 }, Point { x: -2, y: 0 }),
    ] {
        let mut sample = linear_step(observed, raw);
        sample.valid = 1 << 4;
        let mut s = Stream::default();
        s.on_motion(at(2), sample);
        assert_eq!(
            s.on_raw(at(3), raw, false, Edge::default()).position,
            expected
        );
    }
}

#[test]
fn a_fresh_horizontal_placement_must_not_tilt_a_vertical_hardware_report() {
    // One full-screen turn while a queued press moved the masked
    // pointer from (580,441) to (591,441). Preserve all 41 pixels
    // of enhanced movement even though the mouse reported 23 counts.
    let down = Point { x: 0, y: 23 };
    let vertical = Point { x: 0, y: 41 };
    let tilted = Point { x: 11, y: 41 };
    let mut sample = Sample {
        before: Point { x: 580, y: 441 },
        proposed: Point { x: 591, y: 482 },
        placements: [Point::default(), Point::default(), Point { x: 591, y: 441 }],
        valid: 1 << 4,
        ..Sample::default()
    };
    let project = |motion, raw| {
        let mut s = Stream::default();
        s.on_motion(at(2), motion);
        s.on_raw(at(3), raw, false, Edge::default()).position
    };
    assert_eq!(project(sample, down), vertical);
    assert_eq!(project(sample, Point { x: 2, y: 23 }), tilted);
    assert_eq!(project(sample, Point { x: 0, y: -23 }), tilted);
    sample.valid = 0;
    assert_eq!(project(sample, down), tilted);
    sample.valid = 1 << 4;
    sample.placements[2].x -= 1;
    assert_eq!(project(sample, down), tilted);
    sample.placements[2] = Point { x: 591, y: 440 };
    assert_eq!(project(sample, down), tilted);
    sample.placements[2] = Point { x: 580, y: 454 };
    sample.proposed = Point { x: 551, y: 454 };
    assert_eq!(
        project(sample, Point { x: -17, y: 0 }),
        Point { x: -29, y: 0 }
    );
}

#[test]
fn leading_raw_report_cannot_overwrite_a_later_reversal() {
    let burst = |press: bool| {
        let mut s = Stream::default();
        s.on_motion(at(0), movement(4));
        s.on_motion(at(4), movement(-15));
        if press {
            assert_empty(s.on_button(at(4), DOWN, ButtonOrder::Press));
        }
        let c = s.on_raw(at(5), Point { x: 4, y: 0 }, false, Edge::default());
        (s, c)
    };

    let (mut s, receipt) = burst(false);
    assert_empty(receipt);
    assert_eq!(receipt.deadline, at(8).now);
    s.on_motion(at(5), movement(4));
    assert_empty(s.on_raw(at(5), Point { x: -15, y: 0 }, false, Edge::default()));
    let out = s.on_raw(at(6), Point { x: 4, y: 0 }, false, Edge::default());
    assert_eq!(out.position, Point { x: -7, y: 0 });
    assert_eq!(out.deadline, 0);

    let (mut s, _) = burst(false);
    assert_eq!(s.advance(at(8)).position.x, -11);
    let (mut s, pressed) = burst(true);
    assert_eq!(pressed.position.x, -11);
    assert_eq!(pressed.prior_edge, DOWN);
    assert_eq!(pressed.deadline, 0);
    assert_empty(s.on_raw(at(6), Point { x: -15, y: 0 }, false, Edge::default()));
}

#[test]
fn the_first_device_delta_can_fit_two_different_origins() {
    // The first hook straddles a (-5,-1) placement. Both the leading
    // movement and one possible total have the same two coordinates.
    let receipt = Point { x: -8, y: -3 };
    let tail = Point { x: 10, y: 2 };
    let prior = Point { x: -13, y: -4 };
    let peer = Point { x: 5, y: 1 };
    assert_eq!(prior + peer, receipt);
    let pending = || {
        let mut s = Stream::default();
        s.on_motion(at(0), linear_step(prior, receipt));
        s.on_motion(at(4), linear_step(tail, peer));
        let evidence = s.on_raw(at(7), receipt, false, Edge::default());
        assert_empty(evidence);
        assert_eq!(evidence.deadline, at(8).now);
        s
    };
    let mut s = pending();
    let out = s.on_raw(at(8), tail, false, Edge::default());
    assert_eq!(out.position, receipt + tail);
    assert_eq!(out.deadline, 0);

    // A single combined device packet keeps its original interpretation
    // when no more evidence is available. Neither result is applied twice.
    let mut s = pending();
    assert_eq!(s.advance(at(8)).position, receipt);
    assert_empty(s.on_raw(at(9), tail, false, Edge::default()));
    let mut s = pending();
    let out = s.on_button(at(7), DOWN, ButtonOrder::Press);
    assert_eq!(out.route, Route::Continue);
    assert_eq!(out.position, receipt);
    assert_eq!(out.deadline, 0);
}

#[test]
fn a_zero_length_opening_does_not_prove_the_burst_ended_early() {
    let mut s = Stream::default();
    let lead = Point { x: 6, y: -2 };
    let tail = Point { x: -3, y: 1 };
    let mut last = linear_step(tail, tail);
    last.opening = last.proposed;
    last.valid |= 1 << 5;
    assert_eq!(last.opening_delta(), None);
    s.on_motion(at(0), linear_step(lead, lead));
    s.on_motion(at(1), last);
    let c = s.on_raw(at(2), lead, false, Edge::default());
    assert_empty(c);
    assert_eq!(c.deadline, at(8).now);
    assert_eq!(s.advance(at(8)).position, lead + tail);
}

#[test]
fn one_device_packet_can_finish_a_split_reversal_and_release() {
    let lead = Point { x: -8, y: -3 };
    let tail = Point { x: 10, y: 2 };
    let burst = || {
        let mut s = Stream::default();
        s.on_motion(at(0), linear_step(Point { x: -13, y: -4 }, lead));
        s.on_motion(at(3), linear_step(tail, Point { x: 5, y: 1 }));
        s
    };
    // The tail shares the release packet. It must take part in the
    // two-axis check, without sending a release before the hook.
    let mut s = burst();
    assert_empty(s.on_raw(at(4), lead, false, Edge::default()));
    let r = s.on_raw(at(5), tail, false, L);
    assert_eq!(r.movement, Movement::Relative);
    assert_eq!(r.position, lead + tail);
    assert_eq!(r.prior_edge.message, 0);
    let edge = s.on_button(at(6), L, ButtonOrder::HeldUp);
    assert_eq!(edge.route, Route::ReleaseFirst);
    assert_eq!(edge.prior_edge.message, 0);
    assert_eq!(edge.deadline, 0);
    assert_empty(s.advance(at(50)));

    // If the earlier report predates the last hook tick the hook
    // release can be first. Deliver that edge with the finished motion.
    let mut s = burst();
    assert_empty(s.on_raw(Stamp { time: 0, ..at(4) }, lead, false, Edge::default()));
    let queued = s.on_button(at(5), L, ButtonOrder::HeldUp);
    assert_eq!(queued.route, Route::Consumed);
    let r = s.on_raw(at(6), tail, false, L);
    assert_eq!(r.position, lead + tail);
    assert_eq!(r.prior_edge, L);
    assert_eq!(r.deadline, 0);
    assert_empty(s.advance(at(50)));

    // An old release from before this burst cannot complete it.
    let mut s = burst();
    assert_empty(s.on_raw(at(4), lead, false, Edge::default()));
    assert_empty(s.on_raw(
        Stamp {
            time: u32::MAX,
            ..at(5)
        },
        tail,
        false,
        L,
    ));
    let out = s.advance(at(50));
    assert_eq!(out.position, lead);
    assert_eq!(out.prior_edge.message, 0);
}
