// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <windows.h>
#include <dispatcherqueue.h>
#include <roapi.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.System.h>

namespace Magpie {

// One controller per worker. The queue may be shared, but initialization,
// draining and apartment teardown all belong to the thread that owns the pump.
class StaDispatcher final {
public:
	StaDispatcher() = default;
	StaDispatcher(const StaDispatcher&) = delete;
	StaDispatcher& operator=(const StaDispatcher&) = delete;

	~StaDispatcher() {
		(void)Shutdown();
		if (_initialized) RoUninitialize();
	}

	[[nodiscard]] HRESULT Start(winrt::Windows::System::DispatcherQueue& queue) noexcept {
		if (_initialized || queue) return E_UNEXPECTED;
		const HRESULT apartment = RoInitialize(RO_INIT_SINGLETHREADED);
		if (FAILED(apartment)) return apartment;
		_initialized = true;
		const DispatcherQueueOptions options{
			.dwSize = sizeof(DispatcherQueueOptions),
			.threadType = DQTYPE_THREAD_CURRENT
		};
		const HRESULT result = CreateDispatcherQueueController(options,
			reinterpret_cast<PDISPATCHERQUEUECONTROLLER*>(winrt::put_abi(_controller)));
		if (FAILED(result)) return result;
		try {
			queue = _controller.DispatcherQueue();
			return queue ? S_OK : E_UNEXPECTED;
		} catch (...) {
			return winrt::to_hresult();
		}
	}

	// The controller uses the current thread's message queue to complete
	// shutdown. Blocking on IAsyncAction::get here would deadlock the STA.
	[[nodiscard]] HRESULT Shutdown() noexcept {
		if (!_controller) return S_FALSE;
		auto controller = std::move(_controller);
		try {
			const auto closing = controller.ShutdownQueueAsync();
			while (closing.Status() == winrt::Windows::Foundation::AsyncStatus::Started) {
				MSG msg{};
				for (unsigned i = 0; i < 16 && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE); ++i) {
					TranslateMessage(&msg);
					DispatchMessageW(&msg);
				}
				if (closing.Status() != winrt::Windows::Foundation::AsyncStatus::Started) break;
				const auto wait = MsgWaitForMultipleObjectsEx(0, nullptr, 20, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
				if (wait == WAIT_FAILED) return HRESULT_FROM_WIN32(GetLastError());
			}
			closing.GetResults();
			return S_OK;
		} catch (...) {
			return winrt::to_hresult();
		}
	}

private:
	bool _initialized = false;
	winrt::Windows::System::DispatcherQueueController _controller{ nullptr };
};

} // namespace Magpie
