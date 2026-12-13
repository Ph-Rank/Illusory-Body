// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstddef>
#include <cstdint>

namespace Magpie::InputCore {

enum class ReleaseWait : uint8_t { Skip, Current, Previous, LetQueueRun };

namespace Detail {
struct alignas(8) RelayStorage { std::byte data[32]; };
enum class Owner : uint8_t { Unassigned, Remote, LocalTouch, LocalNative };
enum class Stage : uint8_t { Idle, Pressing, Held, Releasing, Draining };
enum class Hover : uint8_t { Away, Positioned, Ordered, MoveDelivered, Sampled };
struct RelayView {
	Owner owner;
	Stage stage;
	Hover hover;
	uint8_t accepted;
};
static_assert(sizeof(RelayView) == 4 && alignof(RelayView) == 1);
static_assert(offsetof(RelayView, stage) == 1 && offsetof(RelayView, hover) == 2 && offsetof(RelayView, accepted) == 3);
extern "C" {
	RelayView ib_relay_init(RelayStorage&) noexcept;
	ReleaseWait ib_takeover_progress(uint64_t elapsed, uint32_t captured) noexcept;
	ReleaseWait ib_relay_progress(const RelayStorage&, uint64_t now, uint32_t queuedTaps, uint64_t previousReply) noexcept;
	RelayView ib_relay_step(RelayStorage&, uint32_t action, uint32_t capture, uint64_t tick, uint32_t queuedTaps) noexcept;
}
}

// The player thread holds one session per projection. The cached view is
// read-only to the adapter, including during a reentrant Windows call.
class RelaySession {
	using Owner = Detail::Owner;
	using Stage = Detail::Stage;
	enum class Action : uint32_t {
		SelectRemote = 1, SelectTouch, SelectNative, Arrive, Leave,
		Press, Pressed, Release, Released, Observe, Disarm, Invalidate, Reset, MoveDelivered, Sampled, Withdrawn
	};
public:
	RelaySession() noexcept : _view(Detail::ib_relay_init(_storage)) {}
	RelaySession(const RelaySession&) = delete;
	RelaySession& operator=(const RelaySession&) = delete;

	bool IsLocal() const noexcept { return _view.owner == Owner::LocalTouch || IsNative(); }
	bool IsNative() const noexcept { return _view.owner == Owner::LocalNative; }
	bool Hovering() const noexcept { return _view.hover != Detail::Hover::Away; }
	bool Pressed() const noexcept { return _view.stage != Stage::Idle && !Draining(); }
	bool Draining() const noexcept { return _view.stage == Stage::Draining; }
	bool SampledHover() const noexcept {
		return IsNative() && _view.stage == Stage::Idle && _view.hover == Detail::Hover::Sampled;
	}
	bool NativeEdgeReady() const noexcept {
		return SampledHover() || (IsNative() && _view.hover == Detail::Hover::Ordered &&
			(_view.stage == Stage::Idle || _view.stage == Stage::Held));
	}
	bool AwaitingPress() const noexcept { return _view.stage == Stage::Pressing; }
	bool AwaitingRelease() const noexcept { return _view.stage == Stage::Releasing; }

	[[nodiscard]] bool Select(bool local, bool native) noexcept {
		return Step(!local ? Action::SelectRemote : native ? Action::SelectNative : Action::SelectTouch);
	}
	void Arrive() noexcept { Step(Action::Arrive); }
	[[nodiscard]] bool ConfirmMotion() noexcept { return Step(Action::MoveDelivered); }
	[[nodiscard]] bool ConfirmSample() noexcept { return Step(Action::Sampled); }
	void Leave() noexcept { Step(Action::Leave); }
	[[nodiscard]] bool BeginPress(bool captured) noexcept { return Step(Action::Press, captured); }
	[[nodiscard]] bool ConfirmPress() noexcept { return Step(Action::Pressed); }
	[[nodiscard]] bool ConfirmWithdrawal() noexcept { return Step(Action::Withdrawn); }
	[[nodiscard]] bool BeginRelease(bool captured) noexcept { return Step(Action::Release, captured); }
	[[nodiscard]] bool ConfirmRelease(bool captured, uint64_t now) noexcept { return Step(Action::Released, captured, now); }
	ReleaseWait Progress(uint64_t now, uint32_t queuedTaps, uint64_t previousReply = 0) const noexcept {
		return Detail::ib_relay_progress(_storage, now, queuedTaps, previousReply);
	}
	void Observe(bool captured, uint64_t now, uint32_t queuedTaps = 0) noexcept {
		Step(Action::Observe, captured, now, queuedTaps);
	}
	void Disarm() noexcept { Step(Action::Disarm); }
	void Invalidate() noexcept { Step(Action::Invalidate); }
	void Reset() noexcept { Step(Action::Reset); }

private:
	bool Step(Action action, bool captured = false, uint64_t tick = 0, uint32_t queuedTaps = 0) noexcept {
		_view = Detail::ib_relay_step(_storage, uint32_t(action), captured, tick, queuedTaps);
		return _view.accepted != 0;
	}
	Detail::RelayStorage _storage;
	Detail::RelayView _view;
};
} // namespace Magpie::InputCore
