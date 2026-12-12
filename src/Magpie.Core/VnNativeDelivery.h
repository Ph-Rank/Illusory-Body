// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "VnPointerRelay.h"
#include "VnInputCore.h"

namespace Magpie::InputCore {

// A real device move and a masked cursor placement can cross in either
// order. Only the two endpoints of that one placement can be competing
// origins. Check both the device tick and the local monotonic clock to
// exclude delayed observations, layout changes and wrapped timestamps.
struct NativePlacement {
	Stamp at;
	POINT from, to;

	std::optional<POINT> OtherOrigin(Stamp current, POINT observed) const noexcept {
		constexpr DWORD oneTick = 16;
		if (at.epoch != current.epoch || current.now - at.now > oneTick ||
			(current.time - at.time > oneTick && at.time - current.time > oneTick) ||
			(from.x == to.x && from.y == to.y)) return {};
		if (observed.x == from.x && observed.y == from.y) return to;
		if (observed.x == to.x && observed.y == to.y) return from;
		return {};
	}
};

// One shared request/reply slot has exactly one owner. Motion, press and
// release cannot independently retry or acknowledge a different slot.
struct NativeDelivery {
	using Request = VnPointerRelay::DeliveryRequest;
	enum class Step { Reject, MoveBeforeEdge, Complete };

	Request request;
	DWORD activity; // buttonToRelease while this operation owns the slot
	ULONG_PTR tag = 0;
	ULONGLONG retryAt = 0;
	bool retried = false, passedHook = false;

	bool Motion() const noexcept { return request.message == WM_MOUSEMOVE; }
	bool Press() const noexcept { return request.nativePress; }
	bool Release() const noexcept { return !Motion() && !Press(); }

	// A completed, immediately preceding native move already updated the
	// game's cursor cache. Never extend that receipt across a handoff, a
	// different hit window, an expired placement or a change of pixel.
	static bool PrecedesPress(const Request& motion, const Request& down, ULONGLONG now) noexcept {
		return motion.message == WM_MOUSEMOVE && down.nativePress &&
			motion.unroutedHardwareSequence && motion.unroutedHardwareSequence == down.unroutedHardwareSequence &&
			motion.physicalSequence == down.physicalSequence && motion.layout == down.layout &&
			motion.hit && motion.hit == down.hit && now <= motion.deadline &&
			motion.position.x == down.position.x && motion.position.y == down.position.y &&
			motion.visual.x == down.visual.x && motion.visual.y == down.visual.y;
	}

	// Only an up that never reached the hook may be resubmitted once.
	bool CanSendRelease(ULONGLONG now) const noexcept {
		return Release() && !request.originalRelease && !passedHook && !retried && now >= retryAt;
	}
	void SubmittedRelease(ULONG_PTR next, ULONGLONG now) noexcept {
		retried = tag != 0;
		tag = next;
		retryAt = now + 10;
	}

	Step Inspect(ULONG_PTR incoming, UINT message, WORD data) const noexcept {
		if (!tag || incoming != tag || passedHook) return Step::Reject;
		if (message == WM_MOUSEMOVE && request.unroutedHardwareSequence)
			return Motion() ? Step::Complete : Step::MoveBeforeEdge;
		return !Motion() && message == request.message && data == request.buttonData ?
			Step::Complete : Step::Reject;
	}

	// A movement can be seen by the hook before its new pixel is visible to
	// GetPhysicalCursorPos. Edges must always land on the requested pixel.
	static bool MatchesPixel(const Request& request, POINT actual, bool moving, bool masked) noexcept {
		if (request.moveFrom && (!request.unroutedHardwareSequence || !masked)) return false;
		const auto matches = [actual](POINT p) { return p.x == actual.x && p.y == actual.y; };
		return matches(request.position) || (moving && request.moveFrom && matches(*request.moveFrom));
	}
};

} // namespace Magpie::InputCore
