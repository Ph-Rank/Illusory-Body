// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "VnPointerRelay.h"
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

	bool Push(const Report& event, bool release, bool hovering) noexcept {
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
	std::array<Slot, Capacity> _slots{};
	std::atomic<uint32_t> _seen{0};
};

// The player can be busy validating a press when the next burst arrives.
// Keep the channel's full capacity and discard only superseded motion.
class ReportInbox {
public:
	bool empty() const noexcept { return _size == 0; }
	const Report& front() const noexcept { return _data[_head]; }
	void clear() noexcept { _head = _size = 0; }
	void pop_front() noexcept {
		_head = (_head + 1) % _data.size();
		--_size;
	}

	// A local edge already emits a native move at this exact pixel.
	// A candidate stays in the queue until the caller confirms ownership.
	const Report* FollowingLocalEdge() noexcept {
		if (_size < 2) return nullptr;
		const auto& move = front();
		const auto& edge = At(1);
		if (move.message != WM_MOUSEMOVE || !move.localMouse || edge.originalButton || !SameRoute(move, edge) ||
			move.position.x != edge.position.x || move.position.y != edge.position.y) return nullptr;
		switch (edge.message) {
		case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_RBUTTONDOWN: case WM_RBUTTONUP:
		case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_XBUTTONDOWN: case WM_XBUTTONUP:
			return &edge;
		default:
			return nullptr;
		}
	}

	bool Push(const Report& event, bool entering) noexcept {
		if (_size && !(_size == 1 && entering) && SameMotionRun(At(_size - 1), event)) {
			At(_size - 1) = event;
			return true;
		}
		if (_size == _data.size()) {
			if (event.message == WM_MOUSEMOVE) return true;
			size_t i = entering ? 1 : 0;
			while (i < _size && At(i).message != WM_MOUSEMOVE) ++i;
			if (i == _size) return false;
			for (; i + 1 < _size; ++i) At(i) = At(i + 1);
			--_size;
		}
		At(_size++) = event;
		return true;
	}

private:
	Report& At(size_t i) noexcept { return _data[(_head + i) % _data.size()]; }
	std::array<Report, ReportChannel::Capacity> _data{};
	size_t _head = 0, _size = 0;
};
} // namespace Magpie::InputCore
