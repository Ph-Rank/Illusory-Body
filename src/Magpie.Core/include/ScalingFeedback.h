// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>
#include <windows.h>

namespace Magpie {

enum class ScalingError;

// Shared only by one queued start and its control thread. A layout restart
// can replace the output HWND without creating a new user request. The
// notification is a wake-up, not the data: a missed or duplicate PostMessage
// cannot drop a failure or revive an older attempt.
class ScalingFeedback {
public:
	struct Snapshot {
		HWND output = nullptr;
		bool presented = false;
		bool finished = false;
		ScalingError failure{};
	};
	using Notify = void (*)(uint64_t) noexcept;

	ScalingFeedback(uint64_t ticket, HWND source, DWORD process, DWORD thread, Notify notify) noexcept :
		_ticket(ticket), _source(source), _process(process), _thread(thread), _notify(notify) {}

	bool MatchesSource(HWND source) const noexcept {
		DWORD process = 0;
		return source == _source && _thread && _process &&
			GetWindowThreadProcessId(source, &process) == _thread && process == _process;
	}
	void Cancel() noexcept { _cancelled.store(true, std::memory_order_release); }
	bool Cancelled() const noexcept { return _cancelled.load(std::memory_order_acquire); }

	Snapshot Read() const noexcept {
		std::lock_guard lock(_mutex);
		return _state;
	}
	void Bind(HWND output) noexcept {
		std::lock_guard lock(_mutex);
		if (!_state.finished) _state.output = output;
	}
	// The first visible picture and the first detached consumer frame
	// represent the same lifecycle transition. An old HWND must not commit
	// a layout after the presentation window has been replaced.
	void Presented(HWND output) noexcept {
		if (output && IsWindowVisible(output)) MarkPresented(output);
	}
	void DetachedReady() noexcept { MarkPresented(nullptr); }
	void Failed(ScalingError failure) noexcept {
		{
			std::lock_guard lock(_mutex);
			if (_state.failure != ScalingError{}) return;
			_state.failure = failure;
		}
		NotifyChange();
	}
	void Finished() noexcept {
		{
			std::lock_guard lock(_mutex);
			if (_state.finished) return;
			_state.output = nullptr;
			_state.finished = true;
		}
		NotifyChange();
	}

private:
	void MarkPresented(HWND visibleOutput) noexcept {
		{
			std::lock_guard lock(_mutex);
			if (_state.finished || _state.presented || Cancelled() || _state.failure != ScalingError{} ||
				(visibleOutput && visibleOutput != _state.output)) return;
			_state.presented = true;
		}
		NotifyChange();
	}
	void NotifyChange() const noexcept {
		if (!Cancelled()) _notify(_ticket);
	}
	const uint64_t _ticket;
	const HWND _source;
	const DWORD _process, _thread;
	const Notify _notify;
	std::atomic<bool> _cancelled{false};
	mutable std::mutex _mutex;
	Snapshot _state;
};

} // namespace Magpie
