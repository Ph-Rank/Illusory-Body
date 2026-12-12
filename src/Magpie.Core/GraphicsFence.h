// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>
#include <d3d11_4.h>
#include <limits>

namespace Magpie::Graphics {

// WAIT_TIMEOUT is positive and would be misclassified by SUCCEEDED().
inline HRESULT WaitFailure(DWORD result) noexcept {
	if (result == WAIT_TIMEOUT) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
	if (result == WAIT_FAILED) {
		const DWORD error = GetLastError();
		if (error) return HRESULT_FROM_WIN32(error);
	}
	return E_UNEXPECTED;
}

inline HRESULT AwaitSignal(HANDLE event, DWORD timeout) noexcept {
	const DWORD result = WaitForSingleObject(event, timeout);
	return result == WAIT_OBJECT_0 ? S_OK : WaitFailure(result);
}

// A signal may race device loss. The notification alone is not proof that
// the submitted commands finished. Never reuse an event after a failed wait.
inline HRESULT CheckFence(uint64_t requested, uint64_t completed, ID3D11Device* device) noexcept {
	if (completed == (std::numeric_limits<uint64_t>::max)()) {
		const HRESULT reason = device->GetDeviceRemovedReason();
		return FAILED(reason) ? reason : DXGI_ERROR_DEVICE_REMOVED;
	}
	return completed >= requested ? S_OK : E_UNEXPECTED;
}

inline HRESULT CompleteGpuWork(ID3D11Device* device, ID3D11DeviceContext4* context,
	ID3D11Fence* fence, uint64_t& sequence, HANDLE event, DWORD timeout) noexcept {
	const uint64_t next = ++sequence;
	HRESULT hr = context->Signal(fence, next);
	if (FAILED(hr)) return hr;
	hr = fence->SetEventOnCompletion(next, event);
	if (FAILED(hr)) return hr;
	context->Flush();
	hr = AwaitSignal(event, timeout);
	if (FAILED(hr)) return hr;
	return CheckFence(next, fence->GetCompletedValue(), device);
}
} // namespace Magpie::Graphics
