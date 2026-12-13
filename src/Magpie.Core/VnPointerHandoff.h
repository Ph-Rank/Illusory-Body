// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstddef>
#include <cstdint>
#include <windows.h>

namespace Magpie::InputCore {

// Hardware changes on real device input even when the relay owns the report.
// The physical revision also changes on a change of input owner.
struct CursorStamp {
	DWORD layout, physical, hardware;
	bool operator==(const CursorStamp&) const noexcept = default;
};
struct CursorAnchor {
	POINT point;
	CursorStamp stamp;
};
enum class HandoffDecision : uint8_t {
	Ignore, Wait, FollowActual, FollowCommitted, Present, Cancel, Correct, Settled, Superseded
};

namespace Detail {
enum class HandoffPhase : uint8_t { Idle, Tracking, Settling };
struct alignas(8) HandoffStorage { std::byte data[40]; };
struct HandoffReply {
	CursorAnchor anchor;
	HandoffPhase phase;
	HandoffDecision decision;
	uint8_t delayMs, remainingMs;
};
static_assert(sizeof(CursorAnchor) == 20 && offsetof(CursorAnchor, stamp) == 8);
static_assert(sizeof(HandoffReply) == 24 && offsetof(HandoffReply, phase) == 20 && offsetof(HandoffReply, decision) == 21);
static_assert(offsetof(HandoffReply, delayMs) == 22 && offsetof(HandoffReply, remainingMs) == 23);

extern "C" {
	HandoffReply ib_handoff_init(HandoffStorage&) noexcept;
	HandoffReply ib_handoff_step(HandoffStorage&, uint32_t, uint32_t, CursorAnchor, uint64_t) noexcept;
}
}

// All times use MonotonicMillis. Windows observes the desktop and applies
// decisions. No coordinates from a retired projection renew their lease.
class PointerHandoff {
	enum class Event : uint32_t { Begin = 1, EndTracking, Desktop, Committed, HeldAtOrigin, Retire, Observe, Incoming };
public:
	PointerHandoff() noexcept { Reset(); }
	PointerHandoff(const PointerHandoff&) = delete;
	PointerHandoff& operator=(const PointerHandoff&) = delete;

	bool Tracking() const noexcept { return _view.phase == Detail::HandoffPhase::Tracking; }
	bool Settling() const noexcept { return _view.phase == Detail::HandoffPhase::Settling; }
	CursorAnchor Anchor() const noexcept { return _view.anchor; }
	uint8_t Remaining() const noexcept { return _view.remainingMs; }
	uint8_t Delay() const noexcept { return _view.delayMs; }

	void Reset() noexcept { _view = Detail::ib_handoff_init(_state); }
	void Begin(uint64_t now) noexcept { Step(Event::Begin, now); }
	void EndTracking() noexcept { Step(Event::EndTracking, 0); }
	[[nodiscard]] HandoffDecision Desktop(uint64_t now, bool reached, bool reentered) noexcept {
		return Step(Event::Desktop, now, reached, reentered);
	}
	[[nodiscard]] HandoffDecision Committed(uint64_t now, bool parked, bool current) noexcept {
		return Step(Event::Committed, now, parked, current);
	}
	[[nodiscard]] HandoffDecision HeldAtOrigin(uint64_t now) noexcept {
		return Step(Event::HeldAtOrigin, now);
	}
	[[nodiscard]] bool Retire(uint64_t now, CursorAnchor anchor) noexcept {
		return Step(Event::Retire, now, false, false, anchor) == HandoffDecision::Wait;
	}
	[[nodiscard]] HandoffDecision Incoming() noexcept { return Step(Event::Incoming, 0); }
	[[nodiscard]] HandoffDecision Observe(uint64_t now, CursorAnchor live, bool parked, bool inside) noexcept {
		return Step(Event::Observe, now, parked, inside, live);
	}

private:
	HandoffDecision Step(Event event, uint64_t now, bool first = false, bool second = false,
		CursorAnchor anchor = {}) noexcept {
		_view = Detail::ib_handoff_step(_state, uint32_t(event), unsigned(first) | (unsigned(second) << 1), anchor, now);
		return _view.decision;
	}
	Detail::HandoffStorage _state;
	Detail::HandoffReply _view;
};
} // namespace Magpie::InputCore
