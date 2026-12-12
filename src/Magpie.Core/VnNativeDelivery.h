// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "VnPointerRelay.h"

namespace Magpie::InputCore {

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
