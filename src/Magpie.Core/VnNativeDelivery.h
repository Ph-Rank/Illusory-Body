// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "VnPointerRelay.h"
#include <atomic>
#include "VnInputCore.h"

namespace Magpie::InputCore {

// A proposed hardware point can race a masked game placement. Authorize
// only the other endpoint of a recent move in this same input epoch.
struct NativePlacement {
	Stamp at;
	POINT from, to;

	// Opening the guard and sending the first hover can both start
	// from the same desktop point. Preserve the intervening destination
	// for that one pair, without renewing its observation interval.
	struct Landing { Stamp at; POINT point; };
	bool opening = false;
	std::optional<Landing> landing{};

	static NativePlacement Hover(Stamp at, POINT from, POINT to,
		const std::optional<NativePlacement>& previous) noexcept {
		NativePlacement current{at, from, to};
		if (previous && previous->opening && Same(previous->from, from) &&
			!Same(previous->to, to) && previous->OtherOrigin(at, from))
			current.landing = Landing{previous->at, previous->to};
		return current;
	}

	std::optional<POINT> OtherOrigin(Stamp current, POINT observed) const noexcept {
		if (!Recent(at, current) || Same(from, to)) return {};
		if (Same(observed, from)) return to;
		if (Same(observed, to)) return from;
		return {};
	}

	void Describe(Sample& sample, Stamp current, bool (*isLinear)() noexcept) const noexcept {
		const auto other = OtherOrigin(current, sample.before);
		if (!other) return;
		const bool linear = isLinear();
		if (!linear && current.now - at.now > 2) return;
		sample.SetConcurrentOrigin(*other, linear);
		if (linear && landing && Recent(landing->at, current))
			sample.SetOpeningOrigin(landing->point);
	}

private:
	static bool Same(POINT a, POINT b) noexcept { return a.x == b.x && a.y == b.y; }
	static bool Recent(Stamp at, Stamp current) noexcept {
		constexpr DWORD oneTick = 16;
		return at.epoch == current.epoch && current.now - at.now <= oneTick &&
			(current.time - at.time <= oneTick || at.time - current.time <= oneTick);
	}
};

// A bounded tap may expire while its sender is still queued. Only one
// side can claim it. Reuse the gate after that worker has completed.
class TapSubmission {
public:
	void Prepare() noexcept { _claimed.clear(std::memory_order_relaxed); }
	bool Claim() noexcept { return !_claimed.test_and_set(std::memory_order_acq_rel); }

private:
	std::atomic_flag _claimed{};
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
	bool retried = false, prefixAccepted = false;
	// Only the hook can produce a final receipt for the tagged edge.
	// Seeing the preceding motion alone never confirms a button.
	enum class Receipt : uint8_t { Pending, Accepted, ExpiredTap };
	Receipt receipt = Receipt::Pending;

	bool Accepted() const noexcept { return receipt == Receipt::Accepted; }
	bool DeniedTap() const noexcept { return receipt == Receipt::ExpiredTap; }
	void Applied(Step step) noexcept {
		if (receipt != Receipt::Pending) return;
		if (step == Step::MoveBeforeEdge) prefixAccepted = true;
		else if (step == Step::Complete) receipt = Receipt::Accepted;
	}
	void Refused(Step step, ULONGLONG now) noexcept {
		if (receipt == Receipt::Pending && step == Step::Complete && tag && Press() &&
			request.pairedRelease && request.unroutedHardwareSequence && now > request.deadline)
			receipt = Receipt::ExpiredTap;
	}

	bool Motion() const noexcept { return request.message == WM_MOUSEMOVE; }
	bool Press() const noexcept { return request.Press(); }
	bool Release() const noexcept { return request.Release(); }

	// Only an up that never reached the hook may be resubmitted once.
	bool CanSendRelease(ULONGLONG now) const noexcept {
		return Release() && !request.originalRelease && receipt == Receipt::Pending && !retried && now >= retryAt;
	}
	void SubmittedRelease(ULONG_PTR next, ULONGLONG now) noexcept {
		prefixAccepted = false;
		retried = tag != 0;
		tag = next;
		retryAt = now + 10;
	}

	Step Inspect(ULONG_PTR incoming, UINT message, WORD data) const noexcept {
		if (!tag || incoming != tag || receipt != Receipt::Pending) return Step::Reject;
		if (message == WM_MOUSEMOVE && request.unroutedHardwareSequence)
			return Motion() ? Step::Complete : Step::MoveBeforeEdge;
		return !Motion() && message == request.message && data == request.buttonData ?
			Step::Complete : Step::Reject;
	}

	// During target validation the hook may admit this packet's prefix.
	// Only that forward transition can change a valid origin. It never
	// authorizes the edge itself or a return to the old position.
	bool OwnsTransition(POINT before, POINT after, bool masked) const noexcept {
		return prefixAccepted && tag && !Motion() && masked && request.unroutedHardwareSequence && request.moveFrom &&
			before.x == request.moveFrom->x && before.y == request.moveFrom->y &&
			after.x == request.position.x && after.y == request.position.y;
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
