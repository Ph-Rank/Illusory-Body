// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>
#include <cstdint>

namespace Vn {
namespace Detail {
enum class PlaybackPhase : uint32_t { Idle, Starting, TryingFastAdapter, TryingGdi, Playing };
enum class PlaybackAction : uint32_t { Ignore, Queue, Activate, RetryOnDisplay, RetryWithGdi, Fail, Retire };
struct PlaybackRun {
	uint64_t generation;
	PlaybackPhase phase;
	PlaybackAction action;
};
static_assert(sizeof(PlaybackRun) == 16 && alignof(PlaybackRun) == 8);
static_assert(offsetof(PlaybackRun, phase) == 8 && offsetof(PlaybackRun, action) == 12);
extern "C" {
	PlaybackRun ib_run_init() noexcept;
	PlaybackRun ib_run_transition(uint64_t generation, uint32_t phase, uint64_t observed,
		uint32_t code, uint32_t capabilities) noexcept;
}
} // namespace Detail

// Only the control thread mutates a run. Worker notifications carry the ticket
// they were issued, even after the same source has been selected again.
class PlaybackSession {
	using Phase = Detail::PlaybackPhase;
	enum class Event : uint32_t { Begin = 1, Presented, Failed, Stop };
public:
	using Action = Detail::PlaybackAction;

	PlaybackSession() noexcept : _run(Detail::ib_run_init()) {}
	PlaybackSession(const PlaybackSession&) = delete;
	PlaybackSession& operator=(const PlaybackSession&) = delete;

	bool Active() const noexcept { return _run.phase != Phase::Idle; }
	bool Playing() const noexcept { return _run.phase == Phase::Playing; }
	bool Starting() const noexcept { return Active() && !Playing(); }
	uint64_t Ticket() const noexcept { return _run.generation; }
	bool Matches(uint64_t ticket) const noexcept { return Active() && Ticket() == ticket; }

	[[nodiscard]] bool Begin(bool preferFast) noexcept {
		return Step(Ticket(), Event::Begin, preferFast) == Action::Queue;
	}
	[[nodiscard]] bool Presented(uint64_t ticket) noexcept {
		return Step(ticket, Event::Presented) == Action::Activate;
	}
	[[nodiscard]] Action Failed(uint64_t ticket, bool changeAdapter, bool changeCapture) noexcept {
		return Step(ticket, Event::Failed, uint32_t(changeAdapter) | uint32_t(changeCapture) << 1);
	}
	void Stop() noexcept { Step(Ticket(), Event::Stop); }

private:
	Action Step(uint64_t ticket, Event event, uint32_t capabilities = 0) noexcept {
		_run = Detail::ib_run_transition(_run.generation, uint32_t(_run.phase),
			ticket, uint32_t(event), capabilities);
		return _run.action;
	}
	Detail::PlaybackRun _run;
};
} // namespace Vn
