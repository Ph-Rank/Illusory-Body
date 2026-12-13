// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <Windows.h>
#include <objbase.h>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>

namespace Magpie::Graphics {

// Screen coordinates are owned by the window thread and may change on
// every mouse sample. A submission sees one consistent pair of rectangles.
struct CompositionRequest {
	RECT canvas;
	RECT content;
	uint64_t publication;
};

// Single producer. One frame in flight, at most one newer request waiting.
// No render, driver call, COM teardown or thread join holds the handoff lock.
class CompositionQueue {
public:
	~CompositionQueue() noexcept { Stop(); }

	template<class Present>
	bool Start(Present present) noexcept {
		static_assert(std::is_nothrow_invocable_v<const Present&, const CompositionRequest&>);
		if (Enabled()) return false;
		_stopping = false;
		_started = false;
		try {
			_worker = std::thread([this, present] {
				const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
				{
					std::lock_guard lock(_mutex);
					_started = true;
					_stopping = FAILED(hr);
				}
				_changed.notify_one();
				if (FAILED(hr)) return;

				std::unique_lock lock(_mutex);
				for (;;) {
					_changed.wait(lock, [this] { return _stopping || _next; });
					if (_stopping) break;
					const auto request = *_next;
					_next.reset();
					_busy = true;
					lock.unlock();
					present(request);
					lock.lock();
					_busy = false;
					if (!_next) _changed.notify_one();
				}
				lock.unlock();
				CoUninitialize();
			});
		} catch (...) {
			return false;
		}
		std::unique_lock lock(_mutex);
		_changed.wait(lock, [this] { return _started; });
		if (!_stopping) return true;
		lock.unlock();
		_worker.join();
		return false;
	}

	bool Enabled() const noexcept { return _worker.joinable(); }

	bool Submit(CompositionRequest request) noexcept {
		if (!Enabled()) return false;
		std::lock_guard lock(_mutex);
		const bool wake = !_next && !_busy;
		_next = request;
		if (wake) _changed.notify_one();
		return true;
	}

	// Called by the producer before touching the context, changing the
	// surface or resetting publication numbers. New requests cannot race it.
	void Drain() noexcept {
		if (!Enabled()) return;
		std::unique_lock lock(_mutex);
		_changed.wait(lock, [this] { return !_busy && !_next; });
	}

	void Stop() noexcept {
		if (!Enabled()) return;
		{
			std::lock_guard lock(_mutex);
			_stopping = true;
			_next.reset();
		}
		_changed.notify_one();
		_worker.join();
	}

private:
	std::mutex _mutex;
	std::condition_variable _changed;
	std::thread _worker;
	std::optional<CompositionRequest> _next;
	bool _started{};
	bool _busy{};
	bool _stopping{};
};

} // namespace Magpie::Graphics
