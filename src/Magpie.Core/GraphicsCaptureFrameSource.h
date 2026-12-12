#pragma once
#include "CaptureRetirement.h"
#include "FrameSourceBase.h"
#include <ShlObj.h>
#include <Windows.Graphics.Capture.Interop.h>
#include <winrt/Windows.Graphics.Capture.h>

namespace Magpie {

// 使用 Window Runtime 的 Windows.Graphics.Capture API 抓取窗口
// 见 https://docs.microsoft.com/en-us/windows/uwp/audio-video-camera/screen-capture
class GraphicsCaptureFrameSource final : public FrameSourceBase {
public:
	virtual ~GraphicsCaptureFrameSource();

	bool Start() noexcept override;

	bool CanRotateOutput() const noexcept override {
		return !_linearInput && !_openingPictureShader;
	}

	FrameSourceWaitType WaitType() const noexcept override {
		return FrameSourceWaitType::WaitForMessage;
	}

	const char* Name() const noexcept override {
		return "Graphics Capture";
	}

	std::optional<POINT> BitmapGridCropOrigin() const noexcept override;

	void OnCursorVisibilityChanged(bool isVisible, bool onDestory) noexcept override;
	bool SetPlayerCursorCapture(bool include) noexcept override;

protected:
	bool _Initialize() noexcept override;

	FrameSourceState _Update() noexcept override;

private:
	bool _StartCapture() noexcept;

	void _StopCapture() noexcept;

	bool _CaptureWindow(IGraphicsCaptureItemInterop* interop) noexcept;

	bool _TryCreateGraphicsCaptureItem(IGraphicsCaptureItemInterop* interop) noexcept;
	bool _InitializeScRgbMapping(float referenceWhiteNits, bool keepHighlights) noexcept;
	bool _InitializeOpeningPicture() noexcept;
	void _CopyCapturedFrame(ID3D11Texture2D* texture) const noexcept;
	FrameSourceState _CheckOpeningPicture();
	void _SetOpeningCaptureRate(bool waiting) noexcept;

	D3D11_BOX _frameBox{};
	winrt::com_ptr<ID3D11Texture2D> _linearInput;
	winrt::com_ptr<ID3D11ShaderResourceView> _linearView;
	winrt::com_ptr<ID3D11UnorderedAccessView> _sdrView;
	winrt::com_ptr<ID3D11ComputeShader> _scRgbShader;
	winrt::com_ptr<ID3D11Buffer> _colorMappingConstants;
	winrt::com_ptr<ID3D11ComputeShader> _openingPictureShader;
	winrt::com_ptr<ID3D11Buffer> _openingCornerBounds;
	bool _reportedBlackOpening = false;
	bool _includeCursorAfterOpening = false;
	bool _canSetUpdateInterval = false;

	winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice _wrappedD3DDevice{ nullptr };
	winrt::Windows::Graphics::Capture::GraphicsCaptureItem _captureItem{ nullptr };
	std::optional<winrt::event_token> _itemClosed;
	std::optional<winrt::event_token> _frameArrived;
	using Retirement = Graphics::CaptureRetirement<winrt::Windows::Graphics::Capture::GraphicsCaptureSession,
		winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool>;
	Retirement::Handle _retirement;
	winrt::Windows::Graphics::Capture::GraphicsCaptureSession _captureSession{ nullptr };
	winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool _captureFramePool{ nullptr };

	winrt::com_ptr<ITaskbarList> _taskbarList;
	bool _isSrcStyleChanged = false;
	bool _reportedFrameExtentMismatch = false;
	bool _measureCaptureAge = false;
};

}
