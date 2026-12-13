#pragma once
#include "CaptureSnapshot.h"
#include "BackendDescriptorStore.h"
#include "CursorDrawer.h"
#include "DeviceResources.h"
#include "EffectDrawer.h"
#include "EffectsProfiler.h"
#include "OverlayDrawer.h"
#include "PresenterBase.h"
#include "ScalingRuntime.h"
#include "StepTimer.h"
#include "DisplayBlit.h"
#include "FrameExchange.h"
#include "CompositionQueue.h"
#include "RenderThreadLink.h"
#include "VnSharedViewport.h"

namespace Magpie {

class FrameSourceBase;
enum class FrameSourceState;
class VnPartialState;
class VnIndirectState;
class VnSharedTextureProducer;
class VnBitmapStage;
class VnAutoDialogue;
class VnSamplingRestore;
class VnHybridStage;

class Renderer {
public:
	Renderer() noexcept;
	~Renderer() noexcept;

	Renderer(const Renderer&) = delete;
	Renderer(Renderer&&) = delete;

	ScalingError Initialize(HWND hwndAttach, OverlayOptions& overlayOptions) noexcept;

	bool Render(bool force = false, bool waitForGpu = false) noexcept;

	bool OnResize() noexcept;

	void OnEndResize() noexcept;

	void OnMove() noexcept;

	void SwitchToolbarState() noexcept;

	const RECT& SrcRect() const noexcept;

	// 屏幕坐标而不是窗口局部坐标
	const RECT& DestRect() const noexcept {
		return _destRect;
	}

	const FrameSourceBase& FrameSource() const noexcept {
		return *_frameSource;
	}

	void OnCursorVisibilityChanged(bool isVisible, bool onDestory);
	bool SetPlayerCursorCapture(bool include) noexcept;

	void MessageHandler(UINT msg, WPARAM wParam, LPARAM lParam) noexcept;

	const std::vector<const EffectDesc*>& ActiveEffectDescs() const noexcept {
		return _activeEffectDescs;
	}

	uint32_t PlayerFps() const noexcept { return _stepTimer.GetFPS(); }
	uint32_t PlayerProcessingUs() const noexcept { return _playerProcessingUs.load(std::memory_order_relaxed); }
	void MeasurePlayerProcessing(bool enabled) noexcept;
	void StartProfile() noexcept;

	void StopProfile() noexcept;

	bool IsCursorOnOverlayCaptionArea() const noexcept {
		return _overlayDrawer.IsCursorOnCaptionArea();
	}

	void CaptureSourceSnapshot(CaptureSnapshotCallback callback) noexcept;
	void ToggleComparison(ComparisonViewCallback callback) noexcept;

	winrt::fire_and_forget TakeScreenshot(
		uint32_t effectIdx = std::numeric_limits<uint32_t>::max(),
		uint32_t passIdx = std::numeric_limits<uint32_t>::max(),
		uint32_t outputIdx = std::numeric_limits<uint32_t>::max()
	) noexcept;

private:
	bool _FrontendRender(bool waitForGpu = false) noexcept;

	bool _PresentFrame(const Graphics::CompositionRequest& request, bool overlay, bool waitForGpu) noexcept;

	void _BackendThreadProc() noexcept;

	std::optional<HANDLE> _InitBackend() noexcept;

	bool _InitFrameSource() noexcept;

	const std::vector<EffectOption>& _Effects() const noexcept;
	ID3D11Texture2D* _BuildEffects() noexcept;

	void _UpdateActiveEffectDescs() noexcept;

	bool _FitOutput(ID3D11Texture2D** inOutTexture) noexcept;
	struct OutputFitCache {
		EffectDesc full;
		EffectDesc regional;
		std::string_view digest;
	};
	bool _ApplyOutputFit(OutputFitCache& variants, const EffectOption& option, ID3D11Texture2D** inOutTexture) noexcept;

	ID3D11Texture2D* _ResizeEffects(bool useOriginalCapture = false) noexcept;
	bool _SetComparisonExtent(ID3D11Texture2D* output) noexcept;

	HRESULT _OpenDisplay(HANDLE sharedTexture) noexcept;

	HANDLE _CreateSharedTexture(ID3D11Texture2D* effectsOutput) noexcept;

	void _InitializeVnRegionState() noexcept;
	ID3D11Texture2D* _RetainableCapture() const noexcept;
	FrameSourceState _UpdateCapture() noexcept;
	std::optional<EffectOption> _VnIntegerFit(const EffectOption& ordinaryFit) const noexcept;
	std::optional<EffectOption> _VnCuNNyFit(ID3D11Texture2D* input) const noexcept;
	void _ConfigureVnBitmapStage(ID3D11Texture2D* output) noexcept;
	ID3D11Texture2D* _ConfigureAutoDialogue(ID3D11Texture2D* output) noexcept;
	ID3D11Texture2D* _PreparePlaySource() noexcept;
	bool _RefreshSamplingRestore() noexcept;
	void _ConfigureVnHybridStage() noexcept;
	void _BackendRender(ID3D11Texture2D* effectsOutput, bool forced) noexcept;
	void _PublishExternalTexture(ID3D11Texture2D* output) noexcept;
	void _StopOnRenderFailure(std::string_view operation, HRESULT result) noexcept;
	void _QueueScalingFailure(ScalingError error) noexcept;

	bool _UpdateDynamicConstants() const noexcept;

	// 返回 TakeScreenshotResult，但 IAsyncOperation 只支持 WinRT 类型
	winrt::fire_and_forget _ReadSourceSnapshot(CaptureSnapshotCallback callback) noexcept;
	const uint32_t _runId;
	HWND _captureSource = nullptr;
	DWORD _captureProcess = 0;
	std::array<float, 4> _captureBounds{ 0, 0, 1, 1 };
	winrt::IAsyncOperation<int> _TakeScreenshotImpl(
		uint32_t effectIdx,
		uint32_t passIdx,
		uint32_t outputIdx,
		std::wstring& screenshotFileName
	) noexcept;

	static winrt::fire_and_forget _HideCaptureCursor(uint32_t runId) noexcept;
	static LRESULT CALLBACK _LowLevelKeyboardHook(int nCode, WPARAM wParam, LPARAM lParam);

	// 只能由前台线程访问
	DeviceResources _frontendResources;
	Graphics::Letterbox _letterbox;
	std::unique_ptr<PresenterBase> _presenter;
	
	CursorDrawer _cursorDrawer;
	OverlayDrawer _overlayDrawer;

	winrt::com_ptr<ID3D11Texture2D> _frontendSharedTexture;
	winrt::com_ptr<IDXGIKeyedMutex> _frontendSharedTextureMutex;
	Graphics::CompositionQueue _composition;
	std::atomic<uint64_t> _lastPresentation{};
	SIZE _displaySize{};
	RECT _destRect{};
	
	std::thread _backendThread;

	wil::unique_hhook _hKeyboardHook;
	
	// 只能由后台线程访问
	DeviceResources _backendResources;
	Magpie::BackendDescriptorStore _backendDescriptorStore;
	std::unique_ptr<FrameSourceBase> _frameSource;
	bool _waitingForCapturedFrame = false;
	bool _useWarpEffects = false;
	std::vector<EffectOption> _enhancedEffects;
	std::vector<EffectDrawer> _effectDrawers;
	// Cached descriptors belong to this renderer and its compilation options.
	OutputFitCache _bicubicFit, _lanczosFit, _detailFit;
	const EffectDesc* _outputFitDesc = nullptr;
	std::unique_ptr<EffectDrawer> _comparisonDrawer;
	std::optional<EffectDesc> _comparisonDesc;
	std::unique_ptr<VnPartialState> _vnPartial;
	std::unique_ptr<VnIndirectState> _vnIndirect;
	std::unique_ptr<VnBitmapStage> _vnBitmapStage;
	std::unique_ptr<VnAutoDialogue> _autoDialogue;
	std::unique_ptr<EffectDrawer> _playSource;
	std::unique_ptr<VnSamplingRestore> _samplingRestore;
	std::unique_ptr<VnHybridStage> _vnHybridStage;
	std::unique_ptr<VnSharedTextureProducer> _externalTexture;
	std::optional<VnSharedViewportInfo> _externalSourceViewport;
	winrt::com_ptr<ID3D11Texture2D> _externalPendingOutput;
	enum class DetachedRequest { None, Source, Forced };
	DetachedRequest _detachedRequest = DetachedRequest::None;
	bool _gateDetachedEffectsOnConsumer = false;
	bool _detachedSlotOccupied = false;
	bool _externalTextureUnavailable = false;
	bool _externalTextureDescribed = false;
	std::array<std::string_view, 2> _verifiedVnSourceDigests{};
	std::string_view _verifiedVnBitmapFit;
	uint64_t _vnGeneration = 0;
	struct CaptureFenceAge {
		void Record(int64_t capture, int64_t fence) noexcept;
		void Log(std::string_view from) const noexcept;

		std::array<uint64_t, 9> histogram{};
		int64_t latestQpc = 0;
		uint64_t samples = 0;
		uint64_t invalid = 0;
		uint64_t missing = 0;
		uint64_t reordered = 0;
		uint64_t future = 0;
		uint64_t maximumLead = 0;
		uint64_t first = 0;
		uint64_t total = 0;
		uint64_t maximum = 0;
	};

	struct VnBackendTimings {
		CaptureFenceAge compositedFenceAge;
		CaptureFenceAge dequeuedFenceAge;
		std::chrono::steady_clock::duration comparison{};
		std::chrono::steady_clock::duration fullFence{};
		std::chrono::steady_clock::duration partialFence{};
		std::chrono::steady_clock::duration indirectFence{};
		std::chrono::steady_clock::duration bilinearFence{};
		std::chrono::steady_clock::duration externalPublish{};
		uint64_t sourceUpdates = 0;
		uint64_t newFrames = 0;
		uint64_t forced = 0;
		uint64_t attempts = 0;
		uint64_t full = 0;
		uint64_t partial = 0;
		uint64_t indirect = 0;
		uint64_t bilinear = 0;
		uint64_t externalCopied = 0;
		uint64_t externalBusy = 0;
		uint64_t externalRetries = 0;
		uint64_t externalFailed = 0;
		uint64_t detachedDeferred = 0;
		uint64_t unchanged = 0;
		uint64_t published = 0;
		uint64_t failures = 0;
	};
	std::optional<VnBackendTimings> _vnTimings;

	StepTimer _stepTimer;
	EffectsProfiler _effectsProfiler;

	winrt::com_ptr<ID3D11Fence> _d3dFence;
	uint64_t _fenceValue = 0;
	wil::unique_event_nothrow _fenceEvent;

	winrt::com_ptr<ID3D11Texture2D> _backendSharedTexture;
	winrt::com_ptr<IDXGIKeyedMutex> _backendSharedTextureMutex;

	winrt::com_ptr<ID3D11Buffer> _dynamicCB;

	// 用于防止截图时退出
	Graphics::RenderJobs _jobs;

	// 可由所有线程访问
	Graphics::FrameExchange _displayFrames;
	std::atomic<bool> _renderFailed = false;
	std::atomic<bool> _measurePlayerProcessing = false;
	std::atomic<uint32_t> _playerProcessingUs = 0;

	Graphics::RenderThreadLink _backendLink;
	std::atomic<bool> _detachedFrameReady = false;
	// Published with the initial backend reply.
	winrt::Windows::System::DispatcherQueue _backendThreadDispatcher{ nullptr };
	ScalingError _backendInitError = ScalingError::NoError;
	std::vector<EffectDesc> _effectDescs;
	// 包含追加的 Bicubic
	std::vector<const EffectDesc*> _activeEffectDescs;
};

}
