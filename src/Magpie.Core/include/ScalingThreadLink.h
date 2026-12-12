// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <atomic>
#include <windows.h>
#include <wil/resource.h>

namespace Magpie {

enum class ScalingWake { Stop, Timer, Relay, Message, Timeout, Failure };

// All waits include the same independent termination event. In particular,
// Close is legal before the worker has created its Win32 message queue.
class ScalingThreadLink final {
public:
	[[nodiscard]] bool Initialize() noexcept {
		return _stop.try_create(wil::EventOptions::ManualReset, nullptr) &&
			_ready.try_create(wil::EventOptions::ManualReset, nullptr);
	}

	void Close() noexcept {
		_state.store(State::Closed, std::memory_order_release);
		if (_stop) SetEvent(_stop.get());
	}

	bool Closing() const noexcept {
		return _state.load(std::memory_order_acquire) == State::Closed;
	}

	[[nodiscard]] bool Publish() noexcept {
		auto expected = State::Pending;
		if (!_state.compare_exchange_strong(expected, State::Ready, std::memory_order_release)) return false;
		if (!SetEvent(_ready.get())) {
			Close();
			return false;
		}
		return true;
	}

	[[nodiscard]] bool Ready(HANDLE worker, DWORD timeout) const noexcept {
		const auto current = _state.load(std::memory_order_acquire);
		if (current != State::Pending) return current == State::Ready;
		const HANDLE waits[]{ _stop.get(), worker, _ready.get() };
		return WaitForMultipleObjects(3, waits, FALSE, timeout) == WAIT_OBJECT_0 + 2 &&
			_state.load(std::memory_order_acquire) == State::Ready;
	}

	[[nodiscard]] ScalingWake Wait(DWORD timeout, HANDLE timer = nullptr, HANDLE relay = nullptr) const noexcept {
		if (Closing()) return ScalingWake::Stop;
		HANDLE waits[3]{ _stop.get() };
		DWORD count = 1;
		if (timer) waits[count++] = timer;
		if (relay) waits[count++] = relay;
		const DWORD woke = MsgWaitForMultipleObjectsEx(count, waits, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
		if (woke == WAIT_OBJECT_0) return ScalingWake::Stop;
		if (timer && woke == WAIT_OBJECT_0 + 1) return ScalingWake::Timer;
		if (relay && woke == WAIT_OBJECT_0 + count - 1) return ScalingWake::Relay;
		if (woke == WAIT_OBJECT_0 + count) return ScalingWake::Message;
		if (woke == WAIT_TIMEOUT) return ScalingWake::Timeout;
		return ScalingWake::Failure;
	}

private:
	enum class State { Pending, Ready, Closed };
	std::atomic<State> _state = State::Pending;
	wil::unique_event_nothrow _stop, _ready;
};

// SetWindowLongPtr and other cross-thread calls may need the owner's pump
// during teardown. Never lose a quit request destined for the outer loop.
inline bool WaitForScalingThread(HANDLE worker) noexcept {
	bool quit = false;
	int code = 0;
	for (;;) {
		const auto result = MsgWaitForMultipleObjectsEx(1, &worker, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
		if (result != WAIT_OBJECT_0 + 1) {
			if (quit) PostQuitMessage(code);
			return result == WAIT_OBJECT_0;
		}
		MSG msg{};
		for (unsigned i = 0; i < 16 && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE); ++i) {
			if (msg.message == WM_QUIT) {
				quit = true;
				code = static_cast<int>(msg.wParam);
			} else {
				TranslateMessage(&msg);
				DispatchMessageW(&msg);
			}
		}
	}
}

} // namespace Magpie
