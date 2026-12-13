// SPDX-License-Identifier: GPL-3.0-only
//! IB input kernel. Only this module exports C symbols. The native owner
//! constructs one private, aligned Stream per broker, initializes it before
//! first use and borrows it exclusively for the duration of each call.
#![no_std]

mod contact;
mod handoff;
mod motion;
mod playback;
mod relay;
mod stream;
#[cfg(test)]
mod tests;

use core::mem::{MaybeUninit, align_of, needs_drop, offset_of, size_of};
use motion::{Point, Sample};
use stream::{ButtonOrder, Commands, Edge, Epoch, Stamp, Stream};

// Match the host declarations, including fields that can change places
// without affecting sizeof. Only one owner borrows each opaque state.
const _: () = {
    assert!(
        size_of::<handoff::Handoff>() <= 40
            && align_of::<handoff::Handoff>() <= 8
            && !needs_drop::<handoff::Handoff>()
    );
    assert!(size_of::<handoff::Anchor>() == 20 && size_of::<handoff::Reply>() == 24);
    assert!(
        size_of::<playback::Run>() == 16
            && align_of::<playback::Run>() == 8
            && !needs_drop::<playback::Run>()
    );
    assert!(
        size_of::<relay::Session>() <= 32
            && align_of::<relay::Session>() <= 8
            && !needs_drop::<relay::Session>()
    );
    assert!(size_of::<relay::View>() == 4 && align_of::<relay::View>() == 1);
    assert!(size_of::<contact::Path>() == 260 && align_of::<contact::Path>() == 4);
    assert!(size_of::<Stream>() <= 176 && align_of::<Stream>() <= 8 && !needs_drop::<Stream>());
    assert!(size_of::<Stamp>() == 24 && size_of::<Sample>() == 52);
    assert!(size_of::<Commands>() == 56 && size_of::<Edge>() == 16);
    assert!(size_of::<Point>() == 8 && size_of::<Epoch>() == 12);
    assert!(offset_of!(Epoch, physical) == 4 && offset_of!(Epoch, unrouted) == 8);
    assert!(offset_of!(Stamp, time) == 8 && offset_of!(Stamp, epoch) == 12);
    assert!(offset_of!(Sample, before) == 8 && offset_of!(Sample, placements) == 16);
    assert!(offset_of!(Sample, valid) == 40);
    assert!(offset_of!(Sample, opening) == 44);
    assert!(offset_of!(Edge, data) == 4 && offset_of!(Edge, physical) == 8);
    assert!(offset_of!(Commands, route) == 8 && offset_of!(Commands, movement) == 12);
    assert!(offset_of!(Commands, position) == 16 && offset_of!(Commands, before) == 24);
    assert!(offset_of!(Commands, time) == 32 && offset_of!(Commands, prior_edge) == 36);
    assert!(offset_of!(playback::Run, phase) == 8 && offset_of!(playback::Run, action) == 12);
    assert!(offset_of!(relay::View, stage) == 1 && offset_of!(relay::View, hover) == 2);
    assert!(offset_of!(relay::View, accepted) == 3);
    assert!(offset_of!(handoff::Anchor, stamp) == 8);
    assert!(offset_of!(handoff::Reply, phase) == 20 && offset_of!(handoff::Reply, decision) == 21);
    assert!(offset_of!(handoff::Reply, delay_ms) == 22);
    assert!(offset_of!(handoff::Reply, remaining_ms) == 23);
};

#[unsafe(no_mangle)]
pub extern "C" fn ib_contact_append(path: &mut contact::Path, point: Point) {
    path.append(point);
}

#[unsafe(no_mangle)]
pub extern "C" fn ib_mouse_init(storage: &mut MaybeUninit<Stream>) {
    storage.write(Stream::default());
}

#[unsafe(no_mangle)]
pub extern "C" fn ib_mouse_motion(state: &mut Stream, stamp: Stamp, sample: &Sample) -> Commands {
    state.on_motion(stamp, *sample)
}

#[unsafe(no_mangle)]
pub extern "C" fn ib_mouse_button(
    state: &mut Stream,
    stamp: Stamp,
    edge: Edge,
    order: u32,
) -> Commands {
    let order = match order {
        1 => ButtonOrder::HeldUp,
        2 => ButtonOrder::Press,
        _ => ButtonOrder::Other,
    };
    state.on_button(stamp, edge, order)
}

#[unsafe(no_mangle)]
pub extern "C" fn ib_mouse_raw(
    state: &mut Stream,
    stamp: Stamp,
    value: Point,
    absolute: u32,
    up: Edge,
) -> Commands {
    state.on_raw(stamp, value, absolute != 0, up)
}

#[unsafe(no_mangle)]
pub extern "C" fn ib_mouse_advance(state: &mut Stream, stamp: Stamp) -> Commands {
    state.advance(stamp)
}

#[unsafe(no_mangle)]
pub extern "C" fn ib_mouse_device(state: &mut Stream, epoch: Epoch, absolute: u32) -> u64 {
    state.remember_device(epoch, absolute != 0);
    state.deadline()
}

#[unsafe(no_mangle)]
pub extern "C" fn ib_mouse_delta(sample: &Sample, raw: Point, measured: u32) -> Point {
    sample.relative((measured != 0).then_some(raw))
}

#[unsafe(no_mangle)]
pub extern "C" fn ib_relay_init(storage: &mut MaybeUninit<relay::Session>) -> relay::View {
    storage.write(relay::Session::default()).view(true)
}

#[unsafe(no_mangle)]
pub extern "C" fn ib_takeover_progress(elapsed: u64, captured: u32) -> relay::Progress {
    relay::takeover_progress(elapsed, captured != 0)
}

#[unsafe(no_mangle)]
pub extern "C" fn ib_relay_progress(
    state: &relay::Session,
    now: u64,
    queued_taps: u32,
    previous_reply: u64,
) -> relay::Progress {
    state.progress(now, queued_taps, previous_reply)
}

#[unsafe(no_mangle)]
pub extern "C" fn ib_relay_step(
    state: &mut relay::Session,
    action: u32,
    captured: u32,
    tick: u64,
    queued_taps: u32,
) -> relay::View {
    match relay::decode(action, captured != 0, tick, queued_taps) {
        Some(event) => state.step(event),
        None => state.view(false),
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn ib_run_init() -> playback::Run {
    playback::Run::default()
}

#[unsafe(no_mangle)]
pub extern "C" fn ib_run_transition(
    generation: u64,
    phase: u32,
    observed: u64,
    code: u32,
    capabilities: u32,
) -> playback::Run {
    playback::Run::dispatch(generation, phase, observed, code, capabilities)
}

#[unsafe(no_mangle)]
pub extern "C" fn ib_handoff_init(storage: &mut MaybeUninit<handoff::Handoff>) -> handoff::Reply {
    storage.write(handoff::Handoff::Idle).view()
}

#[unsafe(no_mangle)]
pub extern "C" fn ib_handoff_step(
    state: &mut handoff::Handoff,
    action: u32,
    facts: u32,
    anchor: handoff::Anchor,
    now: u64,
) -> handoff::Reply {
    let Some(event) = handoff::decode(action, anchor, facts & 1 != 0, facts & 2 != 0) else {
        return state.view();
    };
    state.step(event, now)
}
