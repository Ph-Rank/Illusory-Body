// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "VnRelaySession.h"
#include "VnInputCore.h"
#include <windows.h>

namespace Magpie::InputCore {

// Nonblocking hint about a native target that may be busy in its button-up
// handler. Sent messages can overtake queued input: never treat the reply
// as delivery proof. Rust bounds the wait even for an unresponsive pump.
// The callback executes on the sender thread. It carries no session pointer
// and can arrive after a cancellation, a new release or a player restart.
class ReleaseProgress {
public:
	void Arm(HWND target, DWORD queue) noexcept {
		_target = target;
		_queue = queue;
		_ticket = 0;
		_observing = false;
	}

	// Only a previous probe on the same input queue can postpone this
	// release. A reply to our own probe never imposes another delay.
	uint64_t PreviousReply() const noexcept {
		return _target && !_ticket && reply.queue == _queue ? reply.completed : 0;
	}

	bool Pending(ReleaseWait wait) noexcept {
		if (wait == ReleaseWait::LetQueueRun) {
			_observing = false;
			return _target != nullptr;
		}
		_observing = Check(wait);
		_watched = reply.sequence;
		return _observing;
	}

	// The STA drains callbacks before it decides whether to sleep. Give the
	// waiting gesture a single turn then, outside the callback and any
	// foreign window procedure. The existing deadline remains the fallback.
	bool TakeReply() noexcept {
		if (!_observing || (reply.target && _watched == reply.sequence)) return false;
		_observing = false;
		return true;
	}

private:
	bool Check(ReleaseWait wait) noexcept {
		if (!_target || wait == ReleaseWait::Skip) return false;
		const bool waitCurrent = wait == ReleaseWait::Current;
		if (_ticket) return waitCurrent && reply.target == _target && reply.sequence == _ticket;
		if (_queue == GetCurrentThreadId() || GetWindowThreadProcessId(_target, nullptr) != _queue)
			return false;
		// Limit outstanding notifications, including those whose wait expired.
		if (reply.target && GetWindowThreadProcessId(reply.target, nullptr) == reply.queue)
			return reply.queue == _queue;
		_ticket = ++reply.sequence;
		reply.target = _target;
		reply.queue = _queue;
		reply.completed = 0;
		if (!SendMessageCallbackW(_target, WM_NULL, 0, 0, Completed, _ticket)) {
			reply.target = nullptr;
			return false;
		}
		return waitCurrent && reply.target != nullptr;
	}

	struct Reply {
		HWND target;
		DWORD queue;
		ULONG_PTR sequence;
		uint64_t completed;
	};
	static inline thread_local Reply reply{};
	static void CALLBACK Completed(HWND target, UINT, ULONG_PTR ticket, LRESULT) noexcept {
		if (ticket == reply.sequence && target == reply.target) {
			reply.completed = MonotonicMillis();
			reply.target = nullptr;
		}
	}

	HWND _target{};
	DWORD _queue{};
	ULONG_PTR _ticket{};
	ULONG_PTR _watched{};
	bool _observing = false;
};

} // namespace Magpie::InputCore
