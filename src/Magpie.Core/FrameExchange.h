// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <atomic>
#include <cstdint>
#include <d3d11_4.h>
#include <dxgi.h>

namespace Magpie::Graphics {

// One producer, one display thread. Reserving a turn is not a publication.
// Even a forced repaint must see a successful write on this texture.
class FrameExchange {
public:
	// The presentation thread is waiting for a new texture at startup or resize.
	void Restart() noexcept {
		_issued.store(0, std::memory_order_relaxed);
		_published.store(0, std::memory_order_release);
	}

	uint64_t Published() const noexcept {
		return _published.load(std::memory_order_acquire);
	}

	// Success identifies a completed turn in the same order as the DXGI keys.
	// A write can publish after a reader acquires it, so the reader's position
	// covers *all* writes before its turn. Later writes still require a redraw.
	template<class Copy>
	HRESULT Read(IDXGIKeyedMutex* mutex, uint64_t& position, Copy copy) noexcept {
		if (!Published()) return S_FALSE;
		return _Transfer(mutex, position, copy);
	}

	template<class Copy>
	HRESULT Write(ID3D11DeviceContext4* context, IDXGIKeyedMutex* mutex, Copy copy) noexcept {
		uint64_t position;
		const HRESULT hr = _Transfer(mutex, position, copy);
		if (hr != S_OK) return hr;
		context->Flush();
		_published.store(position, std::memory_order_release);
		return S_OK;
	}

private:
	template<class Copy>
	HRESULT _Transfer(IDXGIKeyedMutex* mutex, uint64_t& position, Copy copy) noexcept {
		if (!mutex) return E_NOINTERFACE;
		const auto key = _issued.fetch_add(1, std::memory_order_relaxed);
		HRESULT hr = mutex->AcquireSync(key, 1500);
		if (hr != S_OK) return hr;
		copy();
		hr = mutex->ReleaseSync(key + 1);
		if (hr == S_OK) position = key + 1;
		return hr;
	}

	std::atomic<uint64_t> _issued{};
	std::atomic<uint64_t> _published{};
};

} // namespace Magpie::Graphics
