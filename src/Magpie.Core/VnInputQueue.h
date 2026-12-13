// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "VnPointerRelay.h"
#include "VnMouseButtons.h"
#include <array>
#include <atomic>

namespace Magpie::InputCore {
using Report = VnPointerRelay::Report;

// Never collapse a local/remote handoff, an unhandled hardware event, a
// toolbar/desktop exit, or a new target into an older hover.
inline bool SameRoute(const Report& a, const Report& b) noexcept {
	return a.layout == b.layout && a.physicalSequence == b.physicalSequence &&
		a.localMouse == b.localMouse && a.unroutedHardwareSequence == b.unroutedHardwareSequence;
}

inline bool SameMotionRun(const Report& a, const Report& b) noexcept {
	return a.message == WM_MOUSEMOVE && b.message == WM_MOUSEMOVE && SameRoute(a, b);
}

// One producer (desktop thread) and one consumer (player thread). No heap,
// waits or retries. The producer may publish a newer version of an unread
// trailing motion. The consumer claims one immutable copy before reading.
// The other copy cannot become visible after that claim, even on wraparound.
class ReportChannel {
public:
	static constexpr uint32_t Capacity = 64;
	static constexpr uint32_t ReleaseSlots = 5; // L, R, middle, X1, X2

	uint32_t Waiting() const noexcept {
		return _written.load(std::memory_order_relaxed) - _seen.load(std::memory_order_acquire);
	}

	// Only the consumer can attest that a particular view reflects a drained
	// queue. A later enqueue invalidates that view even if the consumer has
	// already fetched the new item into its private backlog.
	uint64_t ReadTicket() const noexcept {
		return uint64_t(_seen.load(std::memory_order_relaxed)) + 1;
	}
	bool IsSettled(uint64_t ticket) const noexcept {
		return ticket != 0 && ticket == uint64_t(_written.load(std::memory_order_relaxed)) + 1 &&
			Waiting() == 0;
	}

	bool Push(Report event, bool release, bool hovering) noexcept {
		// Count attempts before coalescing or reserving space for releases.
		// Two edges may become neighbors later in either bounded queue.
		event.ordinal = _nextOrdinal++;
		const auto next = _written.load(std::memory_order_relaxed);
		const auto waiting = next - _seen.load(std::memory_order_acquire);
		// Preserve the very first entry sample. A held drag is a path.
		if (hovering && waiting >= 2 && _slots[(next - 1) % Capacity].ReplaceHover(event))
			return true;
		if (waiting >= (release ? Capacity : Capacity - ReleaseSlots)) return false;
		auto& slot = _slots[next % Capacity];
		slot.data[0] = event;
		slot.live.store(0, std::memory_order_relaxed);
		_written.store(next + 1, std::memory_order_release);
		return true;
	}

	bool Read(Report& result) noexcept {
		const auto index = _seen.load(std::memory_order_relaxed);
		if (index == _written.load(std::memory_order_acquire)) return false;
		auto& slot = _slots[index % Capacity];
		const auto version = slot.live.exchange(Claimed, std::memory_order_acquire);
		result = slot.data[version & 1];
		_seen.store(index + 1, std::memory_order_release);
		return true;
	}

private:
	static constexpr uint32_t Claimed = 2;
	struct Slot {
		std::atomic<uint32_t> live{Claimed};
		Report data[2]{};

		bool ReplaceHover(const Report& event) noexcept {
			auto active = live.load(std::memory_order_relaxed);
			if (active >= Claimed || !SameMotionRun(data[active], event)) return false;
			const auto next = active ^ 1u;
			data[next] = event;
			return live.compare_exchange_strong(active, next, std::memory_order_release, std::memory_order_relaxed);
		}
	};

	std::atomic<uint32_t> _written{0};
	uint32_t _nextOrdinal = 0; // only touched by the producer
	std::array<Slot, Capacity> _slots{};
	std::atomic<uint32_t> _seen{0};
};

// The player can be busy validating a press when the next burst arrives.
// Keep the channel's full capacity and discard only superseded motion.
class ReportInbox {
public:
	bool empty() const noexcept { return _size == 0; }
	const Report& front() const noexcept { return _data[_head]; }

	// Windows may process a sent message while the player is choosing a
	// cursor or verifying a hit. A resumed operation must not consume a
	// replacement, even when the next report has identical coordinates.
	struct Pending {
		Report report;
		const ReportInbox* owner;
		uint64_t revision;
	};
	std::optional<Pending> Peek() const noexcept {
		if (empty()) return {};
		return Pending{front(), this, _revision};
	}
	bool Current(const Pending& pending) const noexcept {
		return !empty() && pending.owner == this && _revision == pending.revision;
	}
	[[nodiscard]] bool Consume(const Pending& pending, std::optional<uint32_t> release = {}) noexcept {
		if (!Current(pending) || (release && FrontTiming(true).pairedRelease != release)) return false;
		pop_front();
		if (release) pop_front();
		return true;
	}

	struct Timing {
		ULONGLONG deadline;
		std::optional<uint32_t> pairedRelease;

		// A transaction too close to expiry must not enter a native
		// dispatch slot. A late rejection there would cancel younger input.
		bool Expired(ULONGLONG now) const noexcept {
			return now > deadline || (pairedRelease && deadline - now < VnPointerRelay::LocalAckGrace);
		}
	};

	// Only adjacent, matching edges constitute a delayed tap. A motion,
	// another button, a new owner or a direct edge keeps the short deadline.
	Timing FrontTiming(bool allowTap) const noexcept {
		return TimingAt(0, allowTap);
	}

	// Only cursor artwork may use the newest sample in this run. The
	// command consumer always reads the front, even when the display is
	// several clicks ahead. A direct hardware edge or wheel is a barrier.
	std::optional<POINT> LatestLocalPoint() const noexcept {
		std::optional<POINT> point;
		for (size_t i = 0; i < _size; ++i) {
			const auto& report = At(i);
			if (!report.localMouse || report.originalButton || !SameRoute(report, front())) break;
			if (report.message != WM_MOUSEMOVE && !FindButtonTransition(report.message, HIWORD(report.data))) break;
			point = report.position;
		}
		return point;
	}

	// Pressure comes from complete gestures in the same local run. A single
	// late press, a drag, or an old hover cannot rush the previous release.
	uint32_t QueuedTaps() const noexcept { return ScanTaps().count; }

	// A burst ends at the exact release observed in the queue, never at
	// "the next idle tick". Do not lose overlap in the last few clicks of
	// that same burst if their ordinary press window has already elapsed.
	// A lone late input or any later batch has no inherited pressure.
	uint32_t DrainPressure(ULONGLONG now) noexcept {
		const auto run = ScanTaps();
		if (!run.count) return 0;
		if (run.count >= _burst.count) _burst = {run.count, run.through};
		const bool delayed = now > run.first && now - run.first > VnPointerRelay::LocalMaxPressAge;
		return delayed ? _burst.count : run.count;
	}

	// Only the prevalidated local pair may lose its release after the
	// broker has positively withdrawn the corresponding unissued press.
	bool WithdrawRelease(const VnPointerRelay::DeliveryRequest& press) noexcept {
		if (empty() || !press.pairedRelease || !press.Press() || !press.unroutedHardwareSequence)
			return false;
		const auto* button = TrackedButton(MAKELONG(press.message, press.buttonData));
		const auto& up = front();
		if (!button || *press.pairedRelease != up.ordinal || up.originalButton || !up.localMouse ||
			up.message != button->up || HIWORD(up.data) != button->data || up.layout != press.layout ||
			up.physicalSequence != press.physicalSequence || up.unroutedHardwareSequence != *press.unroutedHardwareSequence ||
			up.position.x != press.visual.x || up.position.y != press.visual.y) return false;
		pop_front();
		return true;
	}

	// A local native press sends its own exact motion prefix. When the
	// producer has already queued a complete click at the same pixel, that
	// prefix can also deliver the immediately preceding move. Retain the
	// motion if any report intervened or the pair can already be withdrawn.
	bool FoldNativeTapMotion(ULONGLONG now) noexcept {
		if (_size < 3) return false;
		const auto& move = front();
		const auto& press = At(1);
		if (move.message != WM_MOUSEMOVE || move.originalButton || !move.localMouse ||
			!SameRoute(move, press) || press.ordinal != move.ordinal + 1u ||
			press.position.x != move.position.x || press.position.y != move.position.y ||
			press.enqueuedAt < move.enqueuedAt) return false;
		const auto tap = TimingAt(1, true);
		if (!tap.pairedRelease || tap.Expired(now)) return false;
		pop_front();
		return true;
	}

	bool DiscardExpiredTap(ULONGLONG now) noexcept {
		if (empty()) return false;
		const auto timing = FrontTiming(true);
		if (!timing.pairedRelease || !timing.Expired(now)) return false;
		pop_front();
		pop_front();
		return true;
	}

	void clear() noexcept { _head = _size = 0; _burst = {}; ++_revision; }
	void pop_front() noexcept {
		if (empty()) return;
		EraseFromBurst(0);
		++_revision;
		_head = (_head + 1) % _data.size();
		--_size;
	}

	bool Push(const Report& event, bool entering) noexcept {
		if (_size && !(_size == 1 && entering) && SameMotionRun(At(_size - 1), event)) {
			if (_size == 1) ++_revision;
			At(_size - 1) = event;
			return true;
		}
		if (_size == _data.size()) {
			if (event.message == WM_MOUSEMOVE) return true;
			size_t i = entering ? 1 : 0;
			while (i < _size && At(i).message != WM_MOUSEMOVE) ++i;
			if (i == _size) return false;
			EraseFromBurst(i);
			if (!i) ++_revision;
			for (; i + 1 < _size; ++i) At(i) = At(i + 1);
			--_size;
		}
		At(_size++) = event;
		return true;
	}

private:
	struct Burst {
		uint32_t count;
		size_t through;
	} _burst{};
	struct TapRun {
		uint32_t count;
		size_t through;
		ULONGLONG first;
	};

	void EraseFromBurst(size_t i) noexcept {
		if (i >= _burst.through) return;
		if (--_burst.through == 0) _burst = {};
	}

	TapRun ScanTaps() const noexcept {
		TapRun run{};
		for (size_t i = 0; i < _size; ++i) {
			const auto& report = At(i);
			if (!report.localMouse || report.originalButton || !SameRoute(report, front())) break;
			if (report.message == WM_MOUSEMOVE) continue;
			if (!TimingAt(i, true).pairedRelease) break;
			if (!run.count) run.first = report.enqueuedAt;
			++run.count;
			run.through = i + 2;
			++i;
		}
		return run;
	}

	Timing TimingAt(size_t offset, bool allowTap) const noexcept {
		const auto& first = At(offset);
		if (!first.localMouse) return {first.enqueuedAt + VnPointerRelay::MaxPressAge};
		const Timing ordinary{first.enqueuedAt + VnPointerRelay::LocalMaxPressAge};
		if (!allowTap || offset + 1 >= _size || first.originalButton) return ordinary;
		const auto* button = FindButtonTransition(first.message, HIWORD(first.data));
		if (!button || button->down != first.message) return ordinary;
		const auto& second = At(offset + 1);
		if (second.ordinal != first.ordinal + 1u || second.originalButton ||
			second.message != button->up || HIWORD(second.data) != button->data ||
			!SameRoute(first, second) || first.position.x != second.position.x || first.position.y != second.position.y ||
			second.enqueuedAt < first.enqueuedAt || second.enqueuedAt > ordinary.deadline) return ordinary;
		return {first.enqueuedAt + VnPointerRelay::LocalTapBudget, second.ordinal};
	}

	const Report& At(size_t i) const noexcept { return _data[(_head + i) % _data.size()]; }
	Report& At(size_t i) noexcept { return _data[(_head + i) % _data.size()]; }
	std::array<Report, ReportChannel::Capacity> _data{};
	size_t _head = 0, _size = 0;
	uint64_t _revision = 0;
};
} // namespace Magpie::InputCore
