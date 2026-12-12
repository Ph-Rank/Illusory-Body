#pragma once
#include <dcomp.h>

namespace Magpie {

class DeviceResources;

class PresenterBase {
public:
	virtual ~PresenterBase() noexcept {}

	bool Initialize(HWND hwndAttach, const DeviceResources& deviceResources) noexcept;

	// The caller must complete or cancel every successful BeginFrame.
	// Only S_OK from EndFrame publishes the frame.
	virtual HRESULT BeginFrame(
		winrt::com_ptr<ID3D11Texture2D>& frameTex,
		winrt::com_ptr<ID3D11RenderTargetView>& frameRtv,
		POINT& drawOffset
	) noexcept = 0;

	virtual HRESULT EndFrame(bool waitForGpu = false) noexcept = 0;
	virtual void CancelFrame() noexcept {}

	virtual bool OnResize() noexcept = 0;

	virtual void OnEndResize(bool& shouldRedraw) noexcept {
		shouldRedraw = false;
	}

protected:
	virtual bool _Initialize(HWND hwndAttach) noexcept = 0;

	HRESULT _WaitForGpu() noexcept;

	static uint32_t _CalcBufferCount() noexcept;

	const DeviceResources* _deviceResources = nullptr;
	HWND _attachWindow = nullptr;

private:
	winrt::com_ptr<ID3D11Fence> _fence;
	uint64_t _fenceValue = 0;
	wil::unique_event_nothrow _fenceEvent;
};

}
