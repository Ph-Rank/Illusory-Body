// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "VnPointerRelay.h"
#include <array>
#include <atomic>
#include <optional>

namespace Magpie::InputCore {
struct RelayView {
	RECT picture{}, revealArea{};
	HWND guard{}, toolbar{};
	ULONGLONG time = 0;
	DWORD layout = 0;
	bool active = false;
	std::optional<VnPointerRelay::ParkedPosition> parked;

	static constexpr ULONGLONG Lifetime = 110;
	bool IsFresh(ULONGLONG now) const noexcept {
		// The player can refresh after the input thread samples its clock.
		return now <= time || now - time <= Lifetime;
	}

	bool ConfirmsHover(POINT native, POINT visual, ULONGLONG now) const noexcept {
		return active && IsFresh(now) && parked && !parked->dragging &&
			native.x == parked->native.x && native.y == parked->native.y &&
			visual.x == parked->visual.x && visual.y == parked->visual.y;
	}
};

// An original (unmodified) remote up was checked at both endpoints before
// passing through the hook. Its release can be queued while the player is
// still publishing a dragging view. Only the first subsequent hardware
// report can inherit those exact endpoints. It does not inherit a press.
struct ReleasedHover {
	POINT native, visual;
	DWORD layout, physical, nextHardware, activity;
	ULONGLONG time;

	bool Confirms(const RelayView& view, POINT anchor, POINT displayed, DWORD revision,
		DWORD hardware, DWORD button, ULONGLONG now) const noexcept {
		if (!view.active || !view.IsFresh(now) || layout != view.layout || physical != revision ||
			nextHardware != hardware || (button && activity != button) ||
			now < time || now - time > RelayView::Lifetime ||
			native.x != anchor.x || native.y != anchor.y ||
			visual.x != displayed.x || visual.y != displayed.y) return false;
		return !view.parked || (view.parked->native.x == anchor.x && view.parked->native.y == anchor.y &&
			view.parked->visual.x == displayed.x && view.parked->visual.y == displayed.y);
	}
};

// One player publisher, desktop readers. A heartbeat belongs to exactly one
// slot. Interrupting a publish must never lend its timestamp to an old view.
class RelayViews {
public:
	struct Scope {
		DWORD layout;
		bool active;
		bool Allows(DWORD expected) const noexcept { return active && layout == expected; }
	};

	Scope Current() const noexcept { return Decode(_stamp.load(std::memory_order_acquire)); }

	void Publish(const RelayView& view) noexcept {
		const uint64_t stamp = Next(_stamp.load(std::memory_order_relaxed), view);
		// Before reusing a slot we have already published a different one.
		// A reader that sees even one reused field must see at least that
		// intervening stamp when it checks again after the acquire fence.
		std::atomic_thread_fence(std::memory_order_release);
		_slots[Index(stamp)].Write(view);
		_stamp.store(stamp, std::memory_order_release);
	}

	void Refresh(ULONGLONG now) noexcept {
		_slots[Index(_stamp.load(std::memory_order_relaxed))].time.store(now, std::memory_order_release);
	}

	void Deactivate() noexcept { _stamp.fetch_and(~ActiveBit, std::memory_order_release); }

	std::optional<RelayView> Read() const noexcept {
		for (int attempt = 0; attempt < 4; ++attempt) {
			const uint64_t stamp = _stamp.load(std::memory_order_acquire);
			const auto view = _slots[Index(stamp)].Read(Decode(stamp));
			std::atomic_thread_fence(std::memory_order_acquire);
			if (_stamp.load(std::memory_order_relaxed) == stamp) return view;
		}
		return std::nullopt;
	}

private:
	// [layout:32 | publication:31 | active:1]. A single read never pairs
	// an active bit with another layout. Bit 1 alternates the two slots.
	static constexpr uint64_t ActiveBit = 1;
	static Scope Decode(uint64_t stamp) noexcept { return {DWORD(stamp >> 32), (stamp & ActiveBit) != 0}; }
	static size_t Index(uint64_t stamp) noexcept { return (stamp >> 1) & 1u; }
	static uint64_t Next(uint64_t previous, const RelayView& view) noexcept {
		const uint32_t sequence = (uint32_t(previous) & ~1u) + 2u;
		return (uint64_t(view.layout) << 32) | sequence | uint64_t(view.active);
	}

	static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<POINT>::is_always_lock_free &&
		std::atomic<HWND>::is_always_lock_free && std::atomic<bool>::is_always_lock_free);
	static constexpr auto Relaxed = std::memory_order_relaxed;
	struct Bounds {
		std::atomic<POINT> start{}, end{};
		void Write(RECT r) noexcept {
			start.store({r.left, r.top}, Relaxed);
			end.store({r.right, r.bottom}, Relaxed);
		}
		RECT Read() const noexcept {
			const POINT a = start.load(Relaxed), b = end.load(Relaxed);
			return {a.x, a.y, b.x, b.y};
		}
	};
	struct Slot {
		Bounds picture, revealArea;
		std::atomic<HWND> guard{}, toolbar{};
		std::atomic<ULONGLONG> time{};
		std::atomic<POINT> native{}, visual{};
		std::atomic<uint64_t> ticket{};
		std::atomic<HWND> sampledHit{};
		std::atomic<bool> parked{}, dragging{};

		void Write(const RelayView& view) noexcept {
			picture.Write(view.picture);
			revealArea.Write(view.revealArea);
			guard.store(view.guard, Relaxed);
			toolbar.store(view.toolbar, Relaxed);
			time.store(view.time, Relaxed);
			parked.store(view.parked.has_value(), Relaxed);
			if (view.parked) {
				native.store(view.parked->native, Relaxed);
				visual.store(view.parked->visual, Relaxed);
				ticket.store(view.parked->nativeEdgeTicket, Relaxed);
				sampledHit.store(view.parked->sampledHit, Relaxed);
				dragging.store(view.parked->dragging, Relaxed);
			}
		}
		RelayView Read(Scope scope) const noexcept {
			RelayView view{picture.Read(), revealArea.Read(), guard.load(Relaxed), toolbar.load(Relaxed),
				time.load(Relaxed), scope.layout, scope.active, {}};
			if (parked.load(Relaxed)) {
				view.parked = VnPointerRelay::ParkedPosition{native.load(Relaxed), visual.load(Relaxed),
					dragging.load(Relaxed), ticket.load(Relaxed), sampledHit.load(Relaxed)};
			}
			return view;
		}
	};
	std::atomic<uint64_t> _stamp{};
	std::array<Slot, 2> _slots{};
};
} // namespace Magpie::InputCore
