// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <atomic>
#include <cstdint>
#include <optional>
#include <windows.h>
#include <wil/resource.h>

namespace Magpie::Graphics {

// A renderer owns one worker. Startup and resize are serialized on the
// presentation thread. A detached startup succeeds with a null texture.
// The reply event is independent of the texture value and of the message pump.
class RenderThreadLink {
public:
	bool Initialize() noexcept {
		return _stop.try_create(wil::EventOptions::ManualReset, nullptr) &&
			_ready.try_create(wil::EventOptions::None, nullptr);
	}

	void Stop() noexcept {
		_stopping.store(true, std::memory_order_release);
		if (_stop) SetEvent(_stop.get());
	}
	bool Stopping() const noexcept { return _stopping.load(std::memory_order_acquire); }
	HANDLE StopEvent() const noexcept { return _stop.get(); }

	// Producer writes exactly one reply per operation. Only a successful
	// receive permits the caller to schedule the next operation.
	void Publish(std::optional<HANDLE> texture) noexcept {
		_result.store(texture.value_or(INVALID_HANDLE_VALUE), std::memory_order_release);
		if (!SetEvent(_ready.get())) Stop();
	}

	// Waiting on the worker as well makes an early exit observable even if
	// dispatcher creation or an enqueued operation failed before replying.
	[[nodiscard]] HRESULT Receive(HANDLE worker, DWORD timeout, HANDLE& texture) noexcept {
		texture = nullptr;
		const HANDLE events[]{_stop.get(), _ready.get(), worker};
		const DWORD wait = WaitForMultipleObjects(3, events, FALSE, timeout);
		if (wait == WAIT_OBJECT_0 + 1) {
			const HANDLE value = _result.load(std::memory_order_acquire);
			if (value == INVALID_HANDLE_VALUE) return E_FAIL;
			texture = value;
			return S_OK;
		}

		const HRESULT error = wait == WAIT_TIMEOUT ? HRESULT_FROM_WIN32(ERROR_TIMEOUT) :
			wait == WAIT_FAILED ? HRESULT_FROM_WIN32(GetLastError()) : E_ABORT;
		// Terminal. Never let a late reply from a timed-out resize open a
		// different texture on this or a subsequent renderer.
		Stop();
		return FAILED(error) ? error : E_UNEXPECTED;
	}

private:
	wil::unique_event_nothrow _stop, _ready;
	std::atomic<bool> _stopping = false;
	std::atomic<HANDLE> _result = INVALID_HANDLE_VALUE;
};

// An accepted screenshot or snapshot may enter on the presentation thread,
// suspend on GPU completion and resume on the backend. Close admission before
// draining so a late callback never observes a destroyed renderer.
class RenderJobs {
public:
	[[nodiscard]] bool Begin() noexcept {
		auto value = _state.load(std::memory_order_relaxed);
		while (value < Closed - 1) {
			if (_state.compare_exchange_weak(value, value + 1, std::memory_order_acq_rel)) return true;
		}
		return false;
	}
	void Finish() noexcept { _state.fetch_sub(1, std::memory_order_release); }
	void Close() noexcept { _state.fetch_or(Closed, std::memory_order_acq_rel); }
	bool Pending() const noexcept { return (_state.load(std::memory_order_acquire) & ~Closed) != 0; }
private:
	static constexpr uint32_t Closed = 1u << 31;
	std::atomic<uint32_t> _state = 0;
};

enum class FrameWake { Message, Deadline, External, Stop, Failure };

inline FrameWake WaitForFrame(HANDLE stopEvent, HANDLE externalRead, HANDLE timer, DWORD timeout) noexcept {
	HANDLE events[3]{stopEvent};
	DWORD count = 1;
	if (externalRead) events[count++] = externalRead;
	if (timer) events[count++] = timer;

	const DWORD result = MsgWaitForMultipleObjectsEx(count, events, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
	if (result == WAIT_OBJECT_0) return FrameWake::Stop;
	if (result == WAIT_OBJECT_0 + count) return FrameWake::Message;
	if (externalRead && result == WAIT_OBJECT_0 + 1) return FrameWake::External;
	if (result == WAIT_TIMEOUT || (timer && result == WAIT_OBJECT_0 + count - 1)) return FrameWake::Deadline;
	return FrameWake::Failure;
}
} // namespace Magpie::Graphics
