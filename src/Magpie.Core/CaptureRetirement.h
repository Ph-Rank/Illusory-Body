// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <Windows.h>
#include <roapi.h>
#include <winrt/base.h>
#include <atomic>
#include <memory>
#include <new>
#include <utility>

namespace Magpie::Graphics {

// The capture service can block Close() during source destruction. Never
// join that RPC from WM_DESTROY. Reserve a worker *before* starting capture.
// Only the agile session and its free-threaded pool transfer to the worker.
// No renderer, HWND, device context, event handlers or logger survive here.
template<class Session, class Pool>
class CaptureRetirement final {
public:
	using Handle = std::unique_ptr<CaptureRetirement>;

	static Handle Reserve() noexcept {
		unsigned count = _outstanding.load(std::memory_order_acquire);
		do {
			// Allow the next session to start while one is closing. A
			// stalled system service cannot accumulate unlimited workers.
			if (count >= 2) return nullptr;
		} while (!_outstanding.compare_exchange_weak(count, count + 1, std::memory_order_acq_rel));
		Handle slot(new(std::nothrow) CaptureRetirement);
		if (!slot) {
			_outstanding.fetch_sub(1, std::memory_order_release);
			return nullptr;
		}
		slot->_work = CreateThreadpoolWork(&_Retire, slot.get(), nullptr);
		if (!slot->_work) return nullptr;
		return slot;
	}

	static void Submit(Handle slot, Session&& session, Pool&& pool) noexcept {
		if (!session && !pool) return;
		slot->_session = std::move(session);
		slot->_pool = std::move(pool);
		SubmitThreadpoolWork(slot.release()->_work);
	}

	static unsigned Outstanding() noexcept { return _outstanding.load(std::memory_order_acquire); }
	static HRESULT TakeFailure() noexcept { return _failure.exchange(S_OK, std::memory_order_acq_rel); }

	~CaptureRetirement() noexcept {
		if (_work) CloseThreadpoolWork(_work);
		_outstanding.fetch_sub(1, std::memory_order_release);
	}
	CaptureRetirement(const CaptureRetirement&) = delete;
	CaptureRetirement& operator=(const CaptureRetirement&) = delete;

private:
	CaptureRetirement() = default;

	static void _Record(HRESULT value) noexcept {
		HRESULT empty = S_OK;
		_failure.compare_exchange_strong(empty, value, std::memory_order_relaxed);
	}

	template<class T>
	static void _Close(T& object) noexcept {
		if (!object) return;
		try { object.Close(); }
		catch (const winrt::hresult_error& e) { _Record(e.code()); }
		catch (...) { _Record(E_FAIL); }
		object = nullptr;
	}

	static void CALLBACK _Retire(PTP_CALLBACK_INSTANCE instance, void* context, PTP_WORK) noexcept {
		CallbackMayRunLong(instance);
		const auto result = RoInitialize(RO_INIT_MULTITHREADED);
		if (FAILED(result)) _Record(result);
		Handle slot(static_cast<CaptureRetirement*>(context));
		_Close(slot->_session);
		_Close(slot->_pool);
		if (SUCCEEDED(result)) RoUninitialize();
	}

	inline static std::atomic<unsigned> _outstanding{0};
	inline static std::atomic<HRESULT> _failure{S_OK};
	PTP_WORK _work = nullptr;
	Session _session{nullptr};
	Pool _pool{nullptr};
};

} // namespace Magpie::Graphics
