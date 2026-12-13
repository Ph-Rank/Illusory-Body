// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <d3d11_4.h>
#include <mutex>
#include <winrt/base.h>

namespace Magpie::Graphics {

// Two devices, each with its own immediate context. Only the device issuing
// copies can advance its fence. Flush submissions before making their values
// available to the other context. No command waits for a future CPU action.
class DisplayFences {
public:
	// Only the display thread touches the single-threaded frontend device.
	// The producer can use the legacy keyed texture if it finishes startup
	// first. No cross-thread device calls and no second startup rendezvous.
	bool Offer(ID3D11Device5* reader, LUID adapter) noexcept {
		if (!reader || _offered.load(std::memory_order_relaxed)) return false;
		Pair pair;
		winrt::handle ready, free;
		if (!_Export(reader, pair.ready, ready) || !_Export(reader, pair.free, free)) return false;
		_adapter = adapter;
		_reader = std::move(pair);
		_ready = std::move(ready);
		_free = std::move(free);
		_offered.store(true, std::memory_order_release);
		return true;
	}

	bool Connect(ID3D11Device5* writer, LUID adapter) noexcept {
		if (!writer || !_offered.load(std::memory_order_acquire) ||
			adapter.LowPart != _adapter.LowPart || adapter.HighPart != _adapter.HighPart) return false;
		if (_writer.ready) return true;
		Pair pair;
		if (FAILED(writer->OpenSharedFence(_ready.get(), IID_PPV_ARGS(pair.ready.put()))) ||
			FAILED(writer->OpenSharedFence(_free.get(), IID_PPV_ARGS(pair.free.put())))) return false;
		_writer = std::move(pair);
		// Both devices now retain references. These are NT handles, unlike
		// the texture's borrowed legacy DXGI handle.
		_ready.close();
		_free.close();
		return true;
	}

	// Startup and resize serialize texture replacement. Reuse the timelines
	// across sizes so an older in-flight signal can never satisfy a new wait.
	template<bool Writing, class Copy>
	HRESULT Transfer(ID3D11DeviceContext4* context, uint64_t& position, Copy copy) noexcept {
		if (!context || !_writer.ready) return E_UNEXPECTED;
		std::unique_lock lock(_submission, std::defer_lock);
		if (!lock.try_lock() && !lock.try_lock_for(std::chrono::milliseconds(1500)))
			return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
		if (FAILED(_fault)) return _fault;
		const auto& local = Writing ? _writer : _reader;
		auto* peer = Writing ? local.free.get() : local.ready.get();
		const uint64_t after = Writing ? _read : _written;
		if (after) {
			const uint64_t done = peer->GetCompletedValue();
			if (done == UINT64_MAX) return _fault = DXGI_ERROR_DEVICE_REMOVED;
			if (done < after) {
				_fault = context->Wait(peer, after);
				if (FAILED(_fault)) return _fault;
			}
		}
		auto* own = Writing ? local.ready.get() : local.free.get();
		auto& sequence = Writing ? _written : _read;
		if (sequence >= UINT64_MAX - 1) return _fault = E_UNEXPECTED;
		copy();
		_fault = context->Signal(own, sequence + 1);
		if (FAILED(_fault)) return _fault;
		context->Flush();
		++sequence;
		position = _written;
		return S_OK;
	}

private:
	using Fence = winrt::com_ptr<ID3D11Fence>;
	struct Pair { Fence ready, free; };
	static bool _Export(ID3D11Device5* device, Fence& fence, winrt::handle& handle) noexcept {
		return SUCCEEDED(device->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(fence.put()))) &&
			SUCCEEDED(fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, handle.put()));
	}

	Pair _reader, _writer;
	winrt::handle _ready, _free;
	LUID _adapter{};
	std::atomic<bool> _offered{};
	std::timed_mutex _submission;
	uint64_t _written{}, _read{};
	HRESULT _fault = S_OK;
};

} // namespace Magpie::Graphics
