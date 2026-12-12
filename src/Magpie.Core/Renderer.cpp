#include "pch.h"
#include "GraphicsFence.h"
#include "Renderer.h"
#include "CommonSharedConstants.h"
#include "DesktopDuplicationFrameSource.h"
#include "DeviceResources.h"
#include "DirectXHelper.h"
#include "DwmSharedSurfaceFrameSource.h"
#include "EffectCompiler.h"
#include "EffectDrawer.h"
#include "EffectsProfiler.h"
#include "GDIFrameSource.h"
#include "GraphicsCaptureFrameSource.h"
#include "LocalizationService.h"
#include "Logger.h"
#include "OverlayDrawer.h"
#include "ScalingOptions.h"
#include "ScalingWindow.h"
#include "ScreenshotFilenameTemplateHelper.h"
#include "StrHelper.h"
#include "TextureHelper.h"
#include "Win32Helper.h"
#include "VnBitmapStage.h"
#include "VnAutoDialogue.h"
#include "VnAnimeModel.h"
#include "VnQuality.h"
#include "VnSamplingRestore.h"
#include "VnCaptureClock.h"
#include "VnHybridStage.h"
#include "VnIndirectState.h"
#include "VnPartialState.h"
#include "VnSharedTexture.h"
#ifdef MP_USE_COMPSWAPCHAIN
#include "CompSwapchainPresenter.h"
#else
#include "AdaptivePresenter.h"
#endif
#include <d3dkmthk.h>
#include <future>
#include "StaDispatcher.h"

namespace Magpie {

enum class TakeScreenshotResult {
	Success,
	InvalidDirectory,
	InvalidFilenameTemplate,
	InternalError
};

static constexpr DWORD SharedTextureWaitMilliseconds = 1500;
static constexpr DWORD RenderFenceWaitMilliseconds = 5000;
// Limit only control operations, never the interval between captured frames.
static constexpr DWORD BackendStartupWaitMilliseconds = 60000;
static constexpr DWORD BackendResizeWaitMilliseconds = 15000;

void Renderer::CaptureFenceAge::Record(int64_t capture, int64_t fence) noexcept {
	if (capture > 0 && capture == latestQpc) {
		return;
	}
	if (capture <= 0 || fence <= 0) {
		++missing;
		++invalid;
		return;
	}
	if (capture < latestQpc) {
		++reordered;
		++invalid;
		return;
	}
	latestQpc = capture;
	if (capture > fence + 2) {
		++future;
		++invalid;
		maximumLead = std::max(maximumLead, uint64_t(capture - fence) / 10);
		return;
	}
	const uint64_t age = uint64_t(std::max(fence - capture, int64_t(0))) / 10;
	if (!samples++) {
		first = age;
	}
	total += age;
	maximum = std::max(maximum, age);
	static constexpr std::array<uint64_t, 8> upperMicroseconds{ 2500, 5000, 8333, 16667, 25000, 33333, 50000, 100000 };
	++histogram[size_t(std::ranges::lower_bound(upperMicroseconds, age) - upperMicroseconds.begin())];
}

void Renderer::CaptureFenceAge::Log(std::string_view from) const noexcept {
	if (!samples && !invalid) {
		return;
	}
	Logger::Get().Info(fmt::format("VN WGC {}-to-fence: samples={} invalid={} missing={} reordered={} future={} max_lead_us={} "
		"first_us={} avg_us={} max_us={} bins={},{},{},{},{},{},{},{},{}", from,
		samples, invalid, missing, reordered, future, maximumLead, first, samples ? total / samples : 0, maximum,
		histogram[0], histogram[1], histogram[2], histogram[3], histogram[4], histogram[5], histogram[6], histogram[7], histogram[8]));
}

Renderer::Renderer() noexcept : _runId(ScalingWindow::RunId()) {}

Renderer::~Renderer() noexcept {
	_hKeyboardHook.reset();

	if (_backendThread.joinable()) {
		// Works even if startup has not yet created a Win32 message queue.
		_backendLink.Stop();
		_backendThread.join();
	}
}

static void LogAdapter(IDXGIAdapter4* adapter, std::string_view role) noexcept {
	DXGI_ADAPTER_DESC1 desc{};
	if (FAILED(adapter->GetDesc1(&desc))) return;

	Logger::Get().Info(fmt::format("当前图形适配器 ({}): \n\tVendorId: {:#x}\n\tDeviceId: {:#x}\n\tDescription: {}",
		role, desc.VendorId, desc.DeviceId, StrHelper::UTF16ToUTF8(desc.Description)));
}

static void SetGpuPriority() noexcept {
	// 来自 https://github.com/obsproject/obs-studio/blob/16cb051a57bb357fe866252c1360ce2c38e2deec/libobs-d3d11/d3d11-subsystem.cpp#L429
	// 不使用 REALTIME 优先级，它会造成系统不稳定，而且可能会导致源窗口卡顿。
	// OBS 还调用了 SetGPUThreadPriority，但这个接口似乎无用。
	NTSTATUS status = D3DKMTSetProcessSchedulingPriorityClass(
		GetCurrentProcess(), D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH);
	if (status != STATUS_SUCCESS) {
		Logger::Get().NTError("D3DKMTSetProcessSchedulingPriorityClass 失败", status);
	}
}

ScalingError Renderer::Initialize(HWND hwndAttach, OverlayOptions& overlayOptions) noexcept {
	const SrcTracker& source = ScalingWindow::Get().SrcTracker();
	_captureSource = source.Handle();
	GetWindowThreadProcessId(_captureSource, &_captureProcess);
	_captureBounds = source.NormalizedCaptureBounds();
	const auto& options = ScalingWindow::Get().Options();
	const bool detached = bool(options.detachedOutput);
	if (options.sharedViewportOutput && detached) {
		const RECT& cropped = source.SrcRect();
		RECT client{};
		if (options.captureMethod == CaptureMethod::GraphicsCapture && !options.captureSecondaryWindows &&
			!options.resolveSourceViewport && _captureProcess && Win32Helper::GetClientScreenRect(_captureSource, client) &&
			cropped.left >= client.left && cropped.top >= client.top &&
			cropped.right <= client.right && cropped.bottom <= client.bottom) {
			_externalSourceViewport = VnSharedViewportInfo{
				.source = _captureSource, .sourcePid = _captureProcess,
				.client = Win32Helper::GetSizeOfRect(client),
				.captured = { cropped.left - client.left, cropped.top - client.top,
					cropped.right - client.left, cropped.bottom - client.top },
			};
		} else {
			Logger::Get().Warn("The selected capture has no top-level WGC coordinate publication");
		}
	}
	Logger::Get().Info(detached ? "Starting detached capture and effects" : "Starting renderer frontend and backend");
	if (!_backendLink.Initialize()) {
		Logger::Get().Win32Error("Create renderer synchronization events");
		return ScalingError::ScalingFailedGeneral;
	}
	try {
		_backendThread = std::thread(&Renderer::_BackendThreadProc, this);
	} catch (const std::exception& ex) {
		Logger::Get().Error(fmt::format("Start renderer backend: {}", ex.what()));
		return ScalingError::ScalingFailedGeneral;
	}

	const auto waitForStartup = [this](HANDLE& texture) {
		const auto status = _backendLink.Receive(_backendThread.native_handle(), BackendStartupWaitMilliseconds, texture);
		if (SUCCEEDED(status)) return ScalingError::NoError;
		Logger::Get().ComError("Wait for renderer startup", status);
		return status == E_FAIL && _backendInitError != ScalingError::NoError ?
			_backendInitError : ScalingError::ScalingFailedGeneral;
	};
	HANDLE sharedTextureHandle{};
	if (detached) return waitForStartup(sharedTextureHandle);

	if (!_frontendResources.Initialize(true)) {
		Logger::Get().Error("初始化前端资源失败");
		return ScalingError::ScalingFailedGeneral;
	}

	LogAdapter(_frontendResources.GetGraphicsAdapter(), "presentation");

	// 每次创建 D3D 设备后尝试提高 GPU 优先级，OBS 也是这么做的
	SetGpuPriority();

#ifdef MP_USE_COMPSWAPCHAIN
	_presenter = std::make_unique<CompSwapchainPresenter>();
	if (!_presenter->Initialize(hwndAttach, _frontendResources)) {
		Logger::Get().Error("初始化 CompSwapchainPresenter 失败");
#else
	_presenter = std::make_unique<AdaptivePresenter>();
	if (!_presenter->Initialize(hwndAttach, _frontendResources)) {
		Logger::Get().Error("初始化 AdaptivePresenter 失败");
#endif
		return ScalingError::ScalingFailedGeneral;
	}

	Logger::Get().Info("Presenter initialized; waiting for backend texture");
	if (const auto result = waitForStartup(sharedTextureHandle); result != ScalingError::NoError) return result;
	if (!sharedTextureHandle) return ScalingError::ScalingFailedGeneral;

	// 获取共享纹理
	HRESULT hr = _frontendResources.GetD3DDevice()->OpenSharedResource(
		sharedTextureHandle, IID_PPV_ARGS(_frontendSharedTexture.put()));
	if (FAILED(hr)) {
		Logger::Get().ComError("OpenSharedResource 失败", hr);
		return ScalingError::ScalingFailedGeneral;
	}

	_frontendSharedTextureMutex = _frontendSharedTexture.try_as<IDXGIKeyedMutex>();
	if (!_frontendSharedTextureMutex) {
		Logger::Get().Error("The frontend shared texture has no keyed mutex");
		return ScalingError::ScalingFailedGeneral;
	}

	_UpdateDestRect();

	Logger::Get().Info(fmt::format("目标矩形: {},{},{},{} ({}x{})",
		_destRect.left, _destRect.top, _destRect.right, _destRect.bottom,
		_destRect.right - _destRect.left, _destRect.bottom - _destRect.top));

	// The player has a native auto-hiding toolbar. Windows supplies the local
	// pointer and WGC supplies the pointer in a companion picture.
	if (options.isolatedCapture) return ScalingError::NoError;

	if (!_cursorDrawer.Initialize(_frontendResources)) {
		Logger::Get().ComError("初始化 CursorDrawer 失败", hr);
		return ScalingError::ScalingFailedGeneral;
	}

	Logger::Get().Info("Initializing renderer overlay resources");
	if (!_overlayDrawer.Initialize(_frontendResources, overlayOptions)) {
		Logger::Get().Error("初始化 OverlayDrawer 失败");
		return ScalingError::ScalingFailedGeneral;
	}

	if (!options.Is3DGameMode()) {
		_overlayDrawer.ToolbarState(options.IsWindowedMode() ?
			options.windowedInitialToolbarState : options.fullscreenInitialToolbarState);
	}

	_hKeyboardHook.reset(SetWindowsHookEx(WH_KEYBOARD_LL, _LowLevelKeyboardHook, NULL, 0));
	if (!_hKeyboardHook) {
		Logger::Get().Win32Warn("SetWindowsHookEx 失败");
	}

	return ScalingError::NoError;
}

bool Renderer::SetPlayerCursorCapture(bool include) noexcept {
	// The capture session and frame pool belong to the backend dispatcher.
	auto change = std::make_shared<std::promise<bool>>();
	auto result = change->get_future();
	if (!_backendThreadDispatcher.TryEnqueue([this, change, include] {
		change->set_value(_frameSource && _frameSource->SetPlayerCursorCapture(include));
	})) return false;
	return result.wait_for(250ms) == std::future_status::ready && result.get();
}

void Renderer::OnCursorVisibilityChanged(bool isVisible, bool onDestory) {
	_backendThreadDispatcher.TryEnqueue([this, isVisible, onDestory]() {
		if (_frameSource) {
			_frameSource->OnCursorVisibilityChanged(isVisible, onDestory);
		}
	});
}

void Renderer::MessageHandler(UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
	if (ScalingWindow::Get().Options().isolatedCapture || !_overlayDrawer.AnyVisibleWindow()) {
		return;
	}

	_overlayDrawer.MessageHandler(msg, wParam, lParam);

	// 有些鼠标操作需要渲染 ImGui 多次，见 https://github.com/ocornut/imgui/issues/2268
	if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MOUSEWHEEL ||
		msg == WM_MOUSEHWHEEL || msg == WM_LBUTTONUP || msg == WM_RBUTTONUP) {
		_FrontendRender();
	}
}

void Renderer::MeasurePlayerProcessing(bool enabled) noexcept {
	_measurePlayerProcessing.store(enabled, std::memory_order_relaxed);
	if (!enabled) _playerProcessingUs.store(0, std::memory_order_relaxed);
}

void Renderer::StartProfile() noexcept {
	_backendThreadDispatcher.TryEnqueue([this] {
		uint32_t passCount = 0;
		for (const EffectDesc* desc : _activeEffectDescs) {
			passCount += (uint32_t)desc->passes.size();
		}
		_effectsProfiler.Start(_backendResources.GetD3DDevice(), passCount);
	});
}

void Renderer::StopProfile() noexcept {
	_backendThreadDispatcher.TryEnqueue([this] {
		_effectsProfiler.Stop();
	});
}

winrt::fire_and_forget Renderer::TakeScreenshot(
	uint32_t effectIdx,
	uint32_t passIdx,
	uint32_t outputIdx
) noexcept {
	const bool player = ScalingWindow::Get().Options().playerView != VnPlayerView::None;
	// Reserve before switching threads. Closing the player immediately
	// after a click must not abandon an already accepted screenshot.
	if (!_jobs.Begin()) co_return;
	auto finished = wil::scope_exit([this] { _jobs.Finish(); });
	if (!(co_await _backendThreadDispatcher)) co_return;

	// Resolve the final output on the rendering thread, where the effect
	// chain can be resized or reconfigured without racing the toolbar.
	if (effectIdx == std::numeric_limits<uint32_t>::max() && !_effectDrawers.empty()) {
		effectIdx = uint32_t(_effectDrawers.size() - 1);
	}
	std::wstring screenshotFileName;
	auto result = TakeScreenshotResult::InternalError;
	if (effectIdx < _effectDrawers.size()) {
		result = TakeScreenshotResult(co_await _TakeScreenshotImpl(effectIdx, passIdx, outputIdx, screenshotFileName));
	}

	if (player) {
		const bool saved = result == TakeScreenshotResult::Success;
		if (saved) Logger::Get().Info(fmt::format("Player screenshot saved: {}", StrHelper::UTF16ToUTF8(screenshotFileName)));
		else Logger::Get().Error(fmt::format("Player screenshot failed: {}", int(result)));
		ScalingWindow::Dispatcher().TryEnqueue([run = _runId, saved] {
			if (run == ScalingWindow::RunId()) ScalingWindow::Get().OnPlayerScreenshotFinished(saved);
		});
		co_return;
	}

	LocalizationService& ls = LocalizationService::Get();

	if (result == TakeScreenshotResult::Success) {
		winrt::hstring successMsg = ls.GetLocalizedString(L"Message_ScreenshotSaved");
		ScalingWindow::Get().ShowToast(
			fmt::format(fmt::runtime(std::wstring_view(successMsg)), screenshotFileName));
	} else {
		Logger::Get().Error("_TakeScreenshotImpl 失败");

		const wchar_t* errorMsgs[] = {
			L"Message_ScreenshotFailed_InvalidDirectory",
			L"Message_ScreenshotFailed_InvalidFilenameTemplate",
			L"Message_ScreenshotFailed_InternalError"
		};
		ScalingWindow::Get().ShowToast(
			ls.GetLocalizedString(L"Message_ScreenshotFailed_Title"),
			ls.GetLocalizedString(errorMsgs[(size_t)result - 1])
		);
	}
}

void Renderer::CaptureSourceSnapshot(CaptureSnapshotCallback callback) noexcept {
	if (!_jobs.Begin()) {
		callback(nullptr);
		return;
	}
	if (!_backendThreadDispatcher.TryEnqueue([this, callback]() {
		_ReadSourceSnapshot(callback);
	})) {
		_jobs.Finish();
		callback(nullptr);
	}
}

void Renderer::ToggleComparison(ComparisonViewCallback callback) noexcept {
	if (!_jobs.Begin()) {
		callback(ComparisonView::Unavailable);
		return;
	}
	if (!_backendThreadDispatcher.TryEnqueue([this, callback]() {
		const auto done = wil::scope_exit([this] { _jobs.Finish(); });
		if (_renderFailed.load() || _backendLink.Stopping()) {
			callback(ComparisonView::Unavailable);
			return;
		}
		auto* output = _effectDrawers.back().GetOutputTexture();
		if (_comparisonDrawer) {
			_comparisonDrawer.reset();
		} else if (!_SetComparisonExtent(output)) {
			callback(ComparisonView::Unavailable);
			return;
		}
		if (_gateDetachedEffectsOnConsumer && _detachedSlotOccupied) {
			_detachedRequest = DetachedRequest::Forced;
		} else {
			_BackendRender(output, true);
		}
		if (_renderFailed.load()) {
			callback(ComparisonView::Unavailable);
			return;
		}
		PostMessageW(ScalingWindow::Get().Handle(), CommonSharedConstants::WM_FRONTEND_RENDER, 0, 0);
		callback(_comparisonDrawer ? ComparisonView::Bilinear : ComparisonView::Enhanced);
	})) {
		_jobs.Finish();
		callback(ComparisonView::Unavailable);
	}
}

winrt::fire_and_forget Renderer::_ReadSourceSnapshot(CaptureSnapshotCallback callback) noexcept {
	std::unique_ptr<CaptureSnapshot> snapshot;
	auto complete = wil::scope_exit([&] {
		callback(std::move(snapshot));
		_jobs.Finish();
	});

	ID3D11Texture2D* source = _frameSource ? _frameSource->GetOutput() : nullptr;
	if (!source) {
		co_return;
	}

	ID3D11Device5* device = _backendResources.GetD3DDevice();
	ID3D11DeviceContext4* context = _backendResources.GetD3DDC();
	D3D11_TEXTURE2D_DESC desc{};
	source->GetDesc(&desc);
	const bool rgba = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
	if ((!rgba && desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) ||
		uint64_t(desc.Width) * desc.Height > 16u * 1024u * 1024u) {
		co_return;
	}

	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	desc.MiscFlags = 0;

	winrt::com_ptr<ID3D11Texture2D> staging;
	winrt::com_ptr<ID3D11Fence> fence;
	wil::unique_event_nothrow finished;
	if (FAILED(device->CreateTexture2D(&desc, nullptr, staging.put())) ||
		FAILED(device->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) ||
		!finished.try_create(wil::EventOptions::None, nullptr)) {
		co_return;
	}

	context->CopyResource(staging.get(), source);
	if (FAILED(context->Signal(fence.get(), 1)) ||
		FAILED(fence->SetEventOnCompletion(1, finished.get()))) {
		co_return;
	}
	context->Flush();
	const bool ready = co_await winrt::resume_on_signal(finished.get(), std::chrono::seconds(2));
	if (!(co_await _backendThreadDispatcher) || !ready || FAILED(Graphics::CheckFence(1, fence->GetCompletedValue(), device))) {
		co_return;
	}

	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (FAILED(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped))) {
		co_return;
	}
	auto unmap = wil::scope_exit([&] { context->Unmap(staging.get(), 0); });

	try {
		snapshot = std::make_unique<CaptureSnapshot>();
		snapshot->source = _captureSource;
		snapshot->process = _captureProcess;
		snapshot->captureBounds = _captureBounds;
		snapshot->width = desc.Width;
		snapshot->height = desc.Height;
		snapshot->bgra.resize(size_t(desc.Width) * desc.Height);
	} catch (const std::bad_alloc&) {
		snapshot.reset();
		co_return;
	}

	for (uint32_t y = 0; y < desc.Height; ++y) {
		const auto* row = static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch;
		auto* output = snapshot->bgra.data() + size_t(y) * desc.Width;
		std::memcpy(output, row, size_t(desc.Width) * 4);
		if (rgba) {
			for (uint32_t x = 0; x < desc.Width; ++x) {
				const uint32_t pixel = output[x];
				output[x] = (pixel & 0xff00ff00u) | ((pixel & 0xffu) << 16) | ((pixel >> 16) & 0xffu);
			}
		}
	}
}

bool Renderer::_FrontendRender(bool waitForGpu) noexcept {
	if (_renderFailed.load()) {
		return false;
	}
	winrt::com_ptr<ID3D11Texture2D> frameTex;
	winrt::com_ptr<ID3D11RenderTargetView> frameRtv;
	POINT drawOffset;
	HRESULT hr = _presenter->BeginFrame(frameTex, frameRtv, drawOffset);
	if (hr != S_OK) {
		_StopOnRenderFailure("Begin display frame", hr);
		return false;
	}

	ID3D11DeviceContext4* d3dDC = _frontendResources.GetD3DDC();
	d3dDC->ClearState();

	// 所有渲染都使用三角形带拓扑
	d3dDC->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);

	const RECT& rendererRect = ScalingWindow::Get().RendererRect();
	if (_destRect != rendererRect) {
		// 存在黑边时应以黑色填充背景。使用交换链呈现时需要这个操作，因为我们指定了 
		// DXGI_SWAP_EFFECT_FLIP_DISCARD，同时也是为了和 RTSS 兼容。使用 DirectComposition
		// 呈现时也需要这个操作，因为必须渲染所有像素。
		// 
		// 当渲染到 IDCompositionSurface 上时这个调用并不符合标准，文档说不应该在更新矩形外绘
		// 制。不过 Chromium 也是这么做的，而且声称这个操作只会影响更新矩形中的像素。见
		// https://github.com/chromium/chromium/blob/3653c48c3dc9ca9004f241a79238a1b3e0d0c633/gpu/command_buffer/service/shared_image/dcomp_surface_image_backing.cc#L63
		static constexpr FLOAT BLACK[4] = { 0.0f,0.0f,0.0f,1.0f };
		d3dDC->ClearRenderTargetView(frameRtv.get(), BLACK);
	}

	const uint64_t submissionKey = ++_sharedTextureMutexKey;
	hr = _frontendSharedTextureMutex->AcquireSync(submissionKey - 1, SharedTextureWaitMilliseconds);
	if (hr != S_OK) {
		_presenter->CancelFrame();
		_StopOnRenderFailure("AcquireSync (frontend)", hr);
		return false;
	}

	{
		D3D11_TEXTURE2D_DESC desc;
		frameTex->GetDesc(&desc);
		if ((LONG)desc.Width == _destRect.right - _destRect.left
			&& (LONG)desc.Height == _destRect.bottom - _destRect.top) {
			d3dDC->CopyResource(frameTex.get(), _frontendSharedTexture.get());
		} else {
			d3dDC->CopySubresourceRegion(
				frameTex.get(),
				0,
				drawOffset.x + _destRect.left - rendererRect.left,
				drawOffset.y + _destRect.top - rendererRect.top,
				0,
				_frontendSharedTexture.get(),
				0,
				nullptr
			);
		}
	}

	hr = _frontendSharedTextureMutex->ReleaseSync(submissionKey);
	if (hr != S_OK) {
		_presenter->CancelFrame();
		_StopOnRenderFailure("ReleaseSync (frontend)", hr);
		return false;
	}

	if (!ScalingWindow::Get().Options().isolatedCapture) {
		ID3D11RenderTargetView* target = frameRtv.get();
		d3dDC->OMSetRenderTargets(1, &target, nullptr);
		_overlayDrawer.Draw(2, _stepTimer.GetFPS(), _effectsProfiler.GetTimings(), drawOffset);
		_cursorDrawer.Draw(frameTex.get(), drawOffset);
	}

	hr = _presenter->EndFrame(waitForGpu);
	if (hr != S_OK) {
		if (FAILED(hr)) _StopOnRenderFailure("Submit display frame", hr);
		// Occlusion is a status, not a published first frame. Keep a static
		// image eligible for redraw even if no additional capture arrives.
		return false;
	}
	_lastPresentedKey = submissionKey;
	return true;
}

bool Renderer::Render(bool force, bool waitForGpu) noexcept {
	if (_renderFailed.load()) return false;
	if (!_presenter) {
		return _detachedFrameReady.load(std::memory_order_acquire);
	}
	if (!force && _lastPresentedKey == _sharedTextureMutexKey.load(std::memory_order_relaxed)) {
		if (_lastPresentedKey == 0) {
			// 第一帧尚未完成
			return false;
		}

		if (ScalingWindow::Get().Options().isolatedCapture ||
			(!_cursorDrawer.NeedRedraw() && !_overlayDrawer.NeedRedraw(_stepTimer.GetFPS()))) {
			return false;
		}
	}

	return _FrontendRender(waitForGpu);
}

bool Renderer::OnResize() noexcept {
	if (_renderFailed.load()) {
		return false;
	}
	if (!_presenter->OnResize()) {
		_StopOnRenderFailure("Resize the presenter", E_FAIL);
		return false;
	}

	if (!_backendThreadDispatcher.TryEnqueue([this]() {
		std::optional<HANDLE> reply;
		const auto complete = wil::scope_exit([&] { _backendLink.Publish(reply); });
		if (_backendLink.Stopping() || _renderFailed.load()) return;
		ID3D11Texture2D* outputTexture = _ResizeEffects();
		if (!outputTexture) {
			_StopOnRenderFailure("Resize the effect chain", E_FAIL);
			return;
		}

		HANDLE sharedHandle = _CreateSharedTexture(outputTexture);
		if (!sharedHandle) {
			_StopOnRenderFailure("Create the resized shared texture", E_FAIL);
			return;
		}

		_sharedTextureMutexKey.store(0, std::memory_order_relaxed);
		// Publish the replacement after the first redraw, including when
		// a static source will not deliver another frame.
		_BackendRender(outputTexture, true);
		if (!_renderFailed.load()) reply = sharedHandle;
	})) {
		_StopOnRenderFailure("Queue a renderer resize", E_FAIL);
		return false;
	}

	HANDLE sharedTextureHandle{};
	const auto status = _backendLink.Receive(_backendThread.native_handle(), BackendResizeWaitMilliseconds, sharedTextureHandle);
	if (FAILED(status) || !sharedTextureHandle) {
		_StopOnRenderFailure("Wait for resized texture", FAILED(status) ? status : E_UNEXPECTED);
		return false;
	}

	// 获取共享纹理
	HRESULT hr = _frontendResources.GetD3DDevice()->OpenSharedResource(
		sharedTextureHandle, IID_PPV_ARGS(_frontendSharedTexture.put()));
	if (FAILED(hr)) {
		_StopOnRenderFailure("Open the resized shared texture", hr);
		return false;
	}

	_frontendSharedTextureMutex = _frontendSharedTexture.try_as<IDXGIKeyedMutex>();
	if (!_frontendSharedTextureMutex) {
		_StopOnRenderFailure("Open the resized shared texture keyed mutex", E_NOINTERFACE);
		return false;
	}
	// 必须重置 _lastPresentedKey，确保不会和 _sharedTextureMutexKey 刚巧相同导致接下来的渲染被跳过
	_lastPresentedKey = 0;

	_UpdateDestRect();
	return true;
}

void Renderer::OnEndResize() noexcept {
	bool shouldRedraw = false;
	_presenter->OnEndResize(shouldRedraw);

	if (shouldRedraw) {
		_FrontendRender();
	}
}

void Renderer::OnMove() noexcept {
	_UpdateDestRect();
}

void Renderer::SwitchToolbarState() noexcept {
	const ScalingWindow& scalingWindow = ScalingWindow::Get();
	LocalizationService& ls = LocalizationService::Get();

	if (scalingWindow.Options().Is3DGameMode()) {
		scalingWindow.ShowToast(ls.GetLocalizedString(L"Message_ToolbarIn3DGameMode"));
		return;
	}

	const ToolbarState newState = ToolbarState(
		((uint32_t)_overlayDrawer.ToolbarState() + 1) % (uint32_t)ToolbarState::COUNT);
	_overlayDrawer.ToolbarState(newState);

	// 显示状态切换消息
	const wchar_t* stateResName = nullptr;
	if (newState == ToolbarState::Off) {
		stateResName = L"Profile_Toolbar_InitialState_Off/Content";
	} else if (newState == ToolbarState::AlwaysShow) {
		stateResName = L"Profile_Toolbar_InitialState_AlwaysShow/Content";
	} else {
		stateResName = L"Profile_Toolbar_InitialState_AutoHide/Content";
	}

	winrt::hstring newStateMsg = ls.GetLocalizedString(L"Message_ToolbarNewState");
	scalingWindow.ShowToast(fmt::format(
		fmt::runtime(std::wstring_view(newStateMsg)),
		std::wstring_view(ls.GetLocalizedString(stateResName))
	));

	// 立即渲染一帧
	_FrontendRender();
}

const RECT& Renderer::SrcRect() const noexcept {
	return ScalingWindow::Get().SrcTracker().SrcRect();
}

bool Renderer::_InitFrameSource() noexcept {
	const auto& options = ScalingWindow::Get().Options();
	switch (options.captureMethod) {
	case CaptureMethod::GraphicsCapture:
		_frameSource = std::make_unique<GraphicsCaptureFrameSource>();
		break;
	case CaptureMethod::DesktopDuplication:
		_frameSource = std::make_unique<DesktopDuplicationFrameSource>();
		break;
	case CaptureMethod::GDI:
		_frameSource = std::make_unique<GDIFrameSource>();
		break;
	case CaptureMethod::DwmSharedSurface:
		_frameSource = std::make_unique<DwmSharedSurfaceFrameSource>();
		break;
	default:
		Logger::Get().Error("未知的捕获模式");
		return false;
	}

	Logger::Get().Info(StrHelper::Concat("当前捕获模式: ", _frameSource->Name()));

	const FrameDetection detection{
		options.Is3DGameMode() ? DuplicateFrameDetectionMode::Never : options.duplicateFrameDetectionMode,
		options.IsStatisticsForDynamicDetectionEnabled(), options.isolatedCapture
	};
	if (!_frameSource->Initialize(_backendResources, _backendDescriptorStore, detection)) {
		Logger::Get().Error("初始化 FrameSource 失败");
		_backendInitError = ScalingError::CaptureFailed;
		return false;
	}

	// 由于 DPI 缩放，捕获尺寸和边界矩形尺寸不一定相同
	D3D11_TEXTURE2D_DESC desc;
	_frameSource->GetOutput()->GetDesc(&desc);
	Logger::Get().Info(fmt::format("捕获尺寸: {}x{}", desc.Width, desc.Height));

	return true;
}

static std::optional<EffectDesc> CompileEffect(
	const EffectOption& effectOption,
	bool noFP16,
	bool forceInlineParams = false,
	EffectCompilerFlags vnDispatch = EffectCompilerFlags::None,
	std::string_view* verifiedVnSource = nullptr
) noexcept {
	// 指定效果名
	EffectDesc result{ .name = effectOption.name };

	EffectCompilerFlags compileFlag = EffectCompilerFlags::None;
	const ScalingOptions& scalingOptions = ScalingWindow::Get().Options();
	if (scalingOptions.IsEffectCacheDisabled()) {
		compileFlag |= EffectCompilerFlags::NoCache;
	}
	if (scalingOptions.IsSaveEffectSources()) {
		compileFlag |= EffectCompilerFlags::SaveSources;
	}
	if (scalingOptions.IsWarningsAreErrors()) {
		compileFlag |= EffectCompilerFlags::WarningsAreErrors;
	}
	if (scalingOptions.IsInlineParams() || forceInlineParams) {
		compileFlag |= EffectCompilerFlags::InlineParams;
	}
	if (noFP16) {
		compileFlag |= EffectCompilerFlags::NoFP16;
	}

	bool success = true;
	uint32_t duration = Measure([&]() {
		if (verifiedVnSource && !EffectCompiler::Compile(result,
			compileFlag | vnDispatch, &effectOption.parameters, verifiedVnSource)) {
			return;
		}
		result = EffectDesc{ .name = effectOption.name };
		success = !EffectCompiler::Compile(result, compileFlag, &effectOption.parameters);
	});

	if (success) {
		Logger::Get().Info(fmt::format("编译 {}.hlsl 用时 {} 毫秒",
			effectOption.name, duration / 1000.0f));
		return result;
	} else {
		Logger::Get().Error(StrHelper::Concat("编译 ",
			effectOption.name, ".hlsl 失败"));
		return std::nullopt;
	}
}

ID3D11Texture2D* Renderer::_PreparePlaySource() noexcept {
	_playSource.reset();
	const auto& options = ScalingWindow::Get().Options();
	auto* source = _frameSource->GetOutput();
	if (!options.gameFit) {
		if (!_enhancedEffects.empty() && options.autoProtectDialogue) {
			if (_samplingRestore && _samplingRestore->Matches(source)) return _samplingRestore->Output();
			auto restore = std::make_unique<VnSamplingRestore>();
			if (restore->Initialize(_backendResources.GetD3DDC(), source) == S_OK) {
				_samplingRestore = std::move(restore);
				return _samplingRestore->Output();
			}
		}
		_samplingRestore.reset();
		return source;
	}
	_samplingRestore.reset();
	D3D11_TEXTURE2D_DESC capture{};
	source->GetDesc(&capture);
	const auto [original, fitted] = *options.gameFit;
	// WGC can already supply logical-resolution pixels for a DPI-virtualized
	// game. Only reduce a verified full-client physical capture of our own fit.
	if ((capture.Format != DXGI_FORMAT_R8G8B8A8_UNORM && capture.Format != DXGI_FORMAT_B8G8R8A8_UNORM) ||
		LONG(capture.Width) != fitted.cx || LONG(capture.Height) != fitted.cy ||
		original.cx < 64 || original.cy < 64 || original.cx * 3 > fitted.cx * 2 || original.cy * 3 > fitted.cy * 2 ||
		std::abs(int64_t(original.cx) * fitted.cy - int64_t(original.cy) * fitted.cx) > 2 * std::max(original.cx, original.cy))
		return source;
	const EffectOption resize{.name = "Bicubic", .scalingType = ScalingType::Absolute,
		.scale = {float(original.cx), float(original.cy)}};
	const auto desc = CompileEffect(resize, !_backendResources.IsFP16Supported() || options.IsFP16Disabled());
	auto drawer = std::make_unique<EffectDrawer>();
	ID3D11Texture2D* working = source;
	if (!desc || !drawer->Initialize(*desc, resize, _backendResources, _backendDescriptorStore, &working)) return source;
	_playSource = std::move(drawer);
	Logger::Get().Info(fmt::format("Game fit working image: {}x{} from {}x{}", original.cx, original.cy, fitted.cx, fitted.cy));
	return working;
}

bool Renderer::_RefreshSamplingRestore() noexcept {
	if (!_samplingRestore || _waitingForCapturedFrame || _comparisonDrawer || !_samplingRestore->Poll()) return false;
	// The initial graph reads the capture directly. A confirmed grid
	// changes the working image exactly once, even on an idle WGC wake.
	if (_effectDrawers.empty() || !_samplingRestore->Matches(_effectDrawers.front().GetTexture(0)) ||
		!_effectDrawers.front().RebindSource(_samplingRestore->Output())) {
		_samplingRestore.reset();
		Logger::Get().Warn("Could not bind the recovered input; keeping the captured surface");
		return false;
	}
	_vnPartial.reset();
	if (_vnHybridStage) _vnHybridStage->Invalidate();
	_InitializeVnRegionState();
	const SIZE recovered = _samplingRestore->RecoveredSize();
	Logger::Get().Info(fmt::format("Capture matches a bilinear {}x{} source grid; recovering fine detail",
		recovered.cx, recovered.cy));
	return true;
}

static VnQuality::Anime4KQuality EnhancedAnime4KQuality(const ScalingOptions& options, const DeviceResources& resources,
	ID3D11Texture2D* source, SIZE target) noexcept {
	if (!options.IsPlayerProjection() || !options.fitFramedEffectOutput ||
		options.effects.size() != 1 || options.effects.front().name != "Anime4K\\Anime4K_Upscale_Denoise_L") {
		return VnQuality::Anime4KQuality::Standard;
	}
	return VnQuality::HardwareQuality(resources, source, target, options.IsFP16Disabled(), options.graphicsPreference);
}

const std::vector<EffectOption>& Renderer::_Effects() const noexcept {
	const auto& options = ScalingWindow::Get().Options();
	if (_useWarpEffects) return options.warpEffects;
	return _enhancedEffects.empty() ? options.effects : _enhancedEffects;
}

ID3D11Texture2D* Renderer::_BuildEffects() noexcept {
	const ScalingOptions& options = ScalingWindow::Get().Options();
	const bool noFP16 = !_backendResources.IsFP16Supported() || options.IsFP16Disabled();

	const auto& effects = _Effects();
	assert(!effects.empty());
	const uint32_t effectCount = (uint32_t)effects.size();
	const bool bitmap = options.bitmapDialogueRegion && effectCount == 2 && effects[1].name == "Bicubic";
	EffectCompilerFlags vnDispatch = EffectCompilerFlags::None;
	_verifiedVnSourceDigests = {};
	if (options.IsVnIndirectEnabled() && effectCount == 1 && FindVnAnimeModel(effects[0].name) &&
		!options.bitmapDialogueRegion && !options.hybridDialogueRegion && !_backendResources.IsWarp()) {
		vnDispatch = EffectCompilerFlags::VnIndirectDispatch;
	} else if (!bitmap && effectCount == 2 && effects[1].name == "Bicubic") {
		const bool dialogue = effects[0].name == "VisualNovel\\CuNNy-4x16-NVL-Dialogue";
		const bool stock = effects[0].name == "CuNNy2\\CuNNy-4x16-NVL";
		if (options.IsVnIndirectEnabled() && (dialogue || stock)) {
			vnDispatch = EffectCompilerFlags::VnIndirectDispatch;
		} else if (options.IsVnDirtyRegionsEnabled() && dialogue) {
			vnDispatch = EffectCompilerFlags::VnDispatchOrigin;
		}
	}

	// 并行编译所有效果
	_effectDescs.resize(effects.size());
	bool anyFailure = false;
	wil::srwlock writeLock;
	
	int duration = Measure([&]() {
		Win32Helper::RunParallel([&](uint32_t id) {
			std::optional<EffectDesc> desc;
			if (bitmap && id == effectCount - 1) {
				desc = CompileEffect(effects[id], noFP16, false,
					EffectCompilerFlags::VerifyVnBitmapFit, &_verifiedVnBitmapFit);
				if (!desc) {
					_verifiedVnBitmapFit = {};
					Logger::Get().Warn("Bitmap dialogue requires the verified Bicubic shader; retaining ordinary fitting");
					desc = CompileEffect(effects[id], noFP16);
				}
			} else {
				desc = CompileEffect(effects[id], noFP16, false, vnDispatch,
					vnDispatch == EffectCompilerFlags::None ? nullptr : &_verifiedVnSourceDigests[id]);
			}

			auto lk = writeLock.lock_exclusive();
			if (desc) {
				_effectDescs[id] = std::move(*desc);
			} else {
				anyFailure = true;
			}
		}, effectCount);
	});

	if (anyFailure) {
		return nullptr;
	}

	if (effectCount > 1) {
		Logger::Get().Info(fmt::format("编译着色器总计用时 {} 毫秒", duration / 1000.0f));
	}

	_effectDrawers.resize(effectCount);

	ID3D11Texture2D* inOutTexture = _PreparePlaySource();
	auto fitOptions = _VnIntegerFit(effects.back());
	if (!fitOptions) fitOptions = _VnCuNNyFit(inOutTexture);
	for (uint32_t i = 0; i < effectCount; ++i) {
		if (!_effectDrawers[i].Initialize(
			_effectDescs[i],
			fitOptions && i == effectCount - 1 ? *fitOptions : effects[i],
			_backendResources,
			_backendDescriptorStore,
			&inOutTexture
		)) {
			Logger::Get().Error(fmt::format("初始化效果#{} ({}) 失败", i, effects[i].name));
			return nullptr;
		}

		// 释放 CSO 内存，不再需要它们
		for (EffectPassDesc& passDesc : _effectDescs[i].passes) {
			passDesc.cso = nullptr;
		}
	}
	
	if (!_FitOutput(&inOutTexture)) {
		return nullptr;
	}

	_UpdateActiveEffectDescs();
	_InitializeVnRegionState();
	_ConfigureVnBitmapStage(inOutTexture);
	_ConfigureVnHybridStage();
	// 初始化所有效果共用的动态常量缓冲区
	for (const EffectDesc& effectDesc : _effectDescs) {
		if (effectDesc.flags & EffectFlags::UseDynamic) {
			D3D11_BUFFER_DESC bd{
				.ByteWidth = 16,	// 只用 4 个字节
				.Usage = D3D11_USAGE_DYNAMIC,
				.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
				.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE
			};

			HRESULT hr = _backendResources.GetD3DDevice()->CreateBuffer(&bd, nullptr, _dynamicCB.put());
			if (FAILED(hr)) {
				Logger::Get().ComError("CreateBuffer 失败", hr);
				return nullptr;
			}

			break;
		}
	}

	return _ConfigureAutoDialogue(inOutTexture);
}

std::optional<EffectOption> Renderer::_VnIntegerFit(const EffectOption& ordinaryFit) const noexcept {
	const auto& window = ScalingWindow::Get();
	if (_verifiedVnBitmapFit.empty() || window.Options().IsWindowedMode() || window.Options().IsAlignedInput()
		|| window.Options().bitmapDialogueGridPhase) {
		return std::nullopt;
	}
	D3D11_TEXTURE2D_DESC original{};
	_frameSource->GetOutput()->GetDesc(&original);
	const SIZE available = Win32Helper::GetSizeOfRect(window.RendererRect());
	const LONG multiple = std::min({ available.cx / LONG(original.Width), available.cy / LONG(original.Height), 3L });
	if (multiple < 2) {
		return std::nullopt;
	}
	const SIZE integerSize{ LONG(original.Width) * multiple, LONG(original.Height) * multiple };
	if (window.Options().playerView == VnPlayerView::Fullscreen &&
		integerSize.cx < available.cx && integerSize.cy < available.cy) {
		return std::nullopt;
	}
	EffectOption fit = ordinaryFit;
	fit.scalingType = ScalingType::Absolute;
	fit.scale = { float(integerSize.cx), float(integerSize.cy) };
	return fit;
}

std::optional<EffectOption> Renderer::_VnCuNNyFit(ID3D11Texture2D* input) const noexcept {
	const auto& window = ScalingWindow::Get();
	const auto& options = window.Options();
	const auto& effects = _Effects();
	if (!options.autoProtectDialogue || options.bitmapDialogueRegion) return std::nullopt;
	return VnQuality::CuNNyFit(effects, input, Win32Helper::GetSizeOfRect(window.RendererRect()));
}

void Renderer::_ConfigureVnBitmapStage(ID3D11Texture2D* output) noexcept {
	const auto& options = ScalingWindow::Get().Options();
	const auto& region = options.bitmapDialogueRegion;
	if (!region || _verifiedVnBitmapFit.empty() || _effectDrawers.size() != 2) {
		return;
	}
	auto stage = std::make_unique<VnBitmapStage>();
	const VnBitmapRegion bitmapRegion{ (*region)[0], (*region)[1], (*region)[2], (*region)[3] };
	HRESULT result;
	if (options.bitmapDialogueGridPhase) {
		const auto crop = _frameSource->BitmapGridCropOrigin();
		if (!crop) {
			Logger::Get().Info("Bitmap dialogue grid capture origin unavailable; using ordinary fitted imagery");
			return;
		}
		const POINT phase = *options.bitmapDialogueGridPhase;
		result = stage->InitializeEffective2x(_backendResources.GetD3DDC(), _frameSource->GetOutput(), output,
			_verifiedVnBitmapFit, bitmapRegion, {UINT(phase.x), UINT(phase.y), UINT(crop->x), UINT(crop->y)});
	} else {
		result = stage->Initialize(_backendResources.GetD3DDC(), _frameSource->GetOutput(), output,
			_verifiedVnBitmapFit, bitmapRegion);
	}
	if (result == S_OK) {
		_vnBitmapStage = std::move(stage);
		Logger::Get().Info(options.bitmapDialogueGridPhase
			? "Bitmap dialogue grid ready at exact 3:2 fit; checking two-color cells per frame"
			: "Bitmap dialogue active at exact integer geometry");
	} else if (result == S_FALSE) {
		Logger::Get().Info("Bitmap dialogue geometry or format unsupported; using ordinary fitted imagery");
	} else {
		Logger::Get().ComError("Initialize bitmap dialogue protection", result);
	}
}

void Renderer::_UpdateActiveEffectDescs() noexcept {
	const uint32_t effectCount = (uint32_t)_effectDescs.size();
	const uint32_t drawerCount = (uint32_t)_effectDrawers.size();

	_activeEffectDescs.resize(drawerCount);

	for (uint32_t i = 0; i < effectCount; ++i) {
		_activeEffectDescs[i] = &_effectDescs[i];
	}

	if (drawerCount > effectCount) {
		assert(drawerCount == effectCount + 1 && _outputFitDesc);
		_activeEffectDescs[effectCount] = _outputFitDesc;
	}
}

bool Renderer::_FitOutput(ID3D11Texture2D** inOutTexture) noexcept {
	const auto& window = ScalingWindow::Get();
	const auto& options = window.Options();
	const SIZE target = Win32Helper::GetSizeOfRect(window.RendererRect());

	D3D11_TEXTURE2D_DESC texture{};
	(*inOutTexture)->GetDesc(&texture);
	const SIZE source{LONG(texture.Width), LONG(texture.Height)};
	const bool windowFit = options.IsWindowedMode() || (options.fitFramedEffectOutput && options.IsFramedPlayerWindow());
	const bool exceedsTarget = source.cx > target.cx || source.cy > target.cy;
	const bool fullscreenFit = options.playerView == VnPlayerView::Fullscreen &&
		source.cx < target.cx && source.cy < target.cy;
	if (source == target || (!windowFit && !exceedsTarget && !fullscreenFit)) {
		_effectDrawers.resize(_effectDescs.size());
		_outputFitDesc = nullptr;
		return true;
	}

	const auto scalingType = options.IsWindowedMode() ? ScalingType::Fill : ScalingType::Fit;
	const auto plan = VnQuality::PlanOutputFit(source, target, !_enhancedEffects.empty());
	if (plan.detail) {
		const EffectOption fit{ .name = "VisualNovel\\VnOutputFit", .scalingType = scalingType };
		if (_ApplyOutputFit(_detailFit, fit, inOutTexture)) return true;
		Logger::Get().Warn("VN output fitting unavailable; using the standard filter");
	}

	if (plan.lanczos) {
		const EffectOption fit{ .name = "Lanczos", .scalingType = scalingType };
		if (_ApplyOutputFit(_lanczosFit, fit, inOutTexture)) return true;
		Logger::Get().Warn("Lanczos output fitting unavailable; using Bicubic");
	}

	return _ApplyOutputFit(_bicubicFit, VnQuality::BicubicFit(scalingType), inOutTexture);
}

bool Renderer::_ApplyOutputFit(OutputFitCache& variants, const EffectOption& option, ID3D11Texture2D** inOutTexture) noexcept {
	const bool anime = _effectDescs.size() == 1 && !_verifiedVnSourceDigests[0].empty() &&
		FindVnAnimeModel(_effectDescs.front().name);
	const bool indirect = anime && (option.name == VnDirtyGraph::OutputFitName || option.name == "Bicubic");
	auto& cache = indirect ? variants.regional : variants.full;
	if (cache.name.empty()) {
		auto desc = CompileEffect(option, true, !option.parameters.empty(),
			indirect ? EffectCompilerFlags::VnIndirectDispatch : EffectCompilerFlags::None,
			indirect ? &variants.digest : nullptr);
		if (!desc) return false;
		cache = std::move(*desc);
	}

	ID3D11Texture2D* texture = *inOutTexture;
	const bool reuse = _outputFitDesc == &cache;
	if (!reuse) _effectDrawers.resize(_effectDescs.size());
	const bool ready = reuse
		? _effectDrawers.back().ResizeTextures(cache, option, _backendResources, &texture)
		: _effectDrawers.emplace_back().Initialize(cache, option, _backendResources, _backendDescriptorStore, &texture);
	if (!ready) {
		_effectDrawers.resize(_effectDescs.size());
		_outputFitDesc = nullptr;
		return false;
	}

	if (!reuse) Logger::Get().Info(fmt::format("Output fitting: {}", option.name));
	if (anime) _verifiedVnSourceDigests[1] = indirect ? variants.digest : std::string_view{};
	_outputFitDesc = &cache;
	*inOutTexture = texture;
	return true;
}

ID3D11Texture2D* Renderer::_ConfigureAutoDialogue(ID3D11Texture2D* output) noexcept {
	_autoDialogue.reset();
	const auto& options = ScalingWindow::Get().Options();
	if (!options.autoProtectDialogue) return output;
	const auto& effects = _Effects();
	if (effects.size() == 1 && effects[0].name == "Lanczos") {
		D3D11_TEXTURE2D_DESC src{}, dst{};
		_frameSource->GetOutput()->GetDesc(&src);
		output->GetDesc(&dst);
		if (src.Width == dst.Width && src.Height == dst.Height) return output;
	}
	auto stage = std::make_unique<VnAutoDialogue>();
	const HRESULT hr = stage->Initialize(_backendResources.GetD3DDC(), _frameSource->GetOutput(), output,
		_playSource ? _playSource->GetOutputTexture() : nullptr, _vnIndirect && _vnIndirect->PlansDialogue());
	if (hr == S_OK) {
		_autoDialogue = std::move(stage);
		Logger::Get().Info("Automatic dialogue protection active");
	} else if (FAILED(hr)) {
		Logger::Get().ComWarn("Automatic dialogue protection unavailable for this texture", hr);
	}
	// Retaining a smaller working image requires a compositor that can
	// restore detail redrawn by the game at its new window size.
	if (!_autoDialogue && _playSource) {
		stage.reset();
		return _ResizeEffects(true);
	}
	return output;
}

void Renderer::_ConfigureVnHybridStage() noexcept {
	const auto& options = ScalingWindow::Get().Options();
	const auto& effects = _Effects();
	if (!options.hybridDialogueRegion || options.bitmapDialogueRegion || effects.size() != 2 ||
		effects[0].name != "RAVU\\RAVU_Lite_AR_R3" || effects[1].name != "Bicubic") {
		return;
	}
	ID3D11Texture2D* source = _frameSource->GetOutput();
	ID3D11Texture2D* art = _effectDrawers.front().GetOutputTexture();
	if (_vnHybridStage && _vnHybridStage->Matches(source, art)) {
		return;
	}
	_vnHybridStage.reset();
	const bool noFP16 = !_backendResources.IsFP16Supported() || options.IsFP16Disabled();
	const EffectOption detail{ .name = "CuNNy2\\CuNNy-4x16-NVL" };
	std::string_view digest;
	std::optional<EffectDesc> desc;
	if (options.IsVnIndirectEnabled()) {
		desc = CompileEffect(detail, noFP16, false, EffectCompilerFlags::VnIndirectDispatch, &digest);
		if (!desc) {
			Logger::Get().Warn("Could not compile GPU-owned hybrid dialogue; trying the full crop");
		}
	}
	if (!desc) {
		desc = CompileEffect(detail, noFP16, false, EffectCompilerFlags::VerifyVnStockCuNNy, &digest);
	}
	if (!desc || digest != VnDirtyGraph::StockCuNNySourceSha256) {
		Logger::Get().Warn("Hybrid dialogue requires a verified stock CuNNy source; retaining RAVU and Bicubic");
		return;
	}
	auto stage = std::make_unique<VnHybridStage>();
	if (!stage->Initialize(_backendResources, source, art, *desc, digest, *options.hybridDialogueRegion)) {
		Logger::Get().Warn("Hybrid dialogue could not use this source region; retaining RAVU and Bicubic");
		return;
	}
	_vnHybridStage = std::move(stage);
}

ID3D11Texture2D* Renderer::_ResizeEffects(bool useOriginalCapture) noexcept {
	_vnPartial.reset();
	_vnBitmapStage.reset();
	const ScalingOptions& options = ScalingWindow::Get().Options();
	const auto& effects = _Effects();
	assert(!effects.empty());
	const uint32_t effectCount = (uint32_t)effects.size();

	if (useOriginalCapture) _playSource.reset();
	ID3D11Texture2D* inOutTexture = useOriginalCapture ? _frameSource->GetOutput() : _PreparePlaySource();
	auto fitOptions = _VnIntegerFit(effects.back());
	if (!fitOptions) fitOptions = _VnCuNNyFit(inOutTexture);
	for (uint32_t i = 0; i < effectCount; ++i) {
		if (!_effectDrawers[i].ResizeTextures(
			_effectDescs[i],
			fitOptions && i == effectCount - 1 ? *fitOptions : effects[i],
			_backendResources,
			&inOutTexture
		)) {
			Logger::Get().Error(fmt::format("更改效果#{} ({}) 尺寸失败", i, effects[i].name));
			return nullptr;
		}
	}

	const EffectDesc* previousFit = _outputFitDesc;
	if (!_FitOutput(&inOutTexture)) {
		return nullptr;
	}

	if (_outputFitDesc != previousFit) {
		_UpdateActiveEffectDescs();
		if (!options.isolatedCapture) _overlayDrawer.UpdateAfterActiveEffectsChanged();

		if (_effectsProfiler.IsProfiling()) {
			uint32_t passCount = 0;
			for (const EffectDesc* desc : _activeEffectDescs) {
				passCount += (uint32_t)desc->passes.size();
			}
			_effectsProfiler.SetPassCount(_backendResources.GetD3DDevice(), passCount);
		}
	}

	_InitializeVnRegionState();
	_ConfigureVnBitmapStage(inOutTexture);
	_ConfigureVnHybridStage();
	if (_comparisonDrawer && !_SetComparisonExtent(inOutTexture)) {
		_comparisonDrawer.reset();
		Logger::Get().Warn("Bilinear comparison unavailable after resize");
	}
	return _ConfigureAutoDialogue(inOutTexture);
}

bool Renderer::_SetComparisonExtent(ID3D11Texture2D* output) noexcept {
	D3D11_TEXTURE2D_DESC size{};
	output->GetDesc(&size);
	const EffectOption option{
		.name = "Bilinear",
		.scalingType = ScalingType::Absolute,
		.scale = { float(size.Width), float(size.Height) }
	};
	if (!_comparisonDesc) {
		_comparisonDesc = CompileEffect(option, true);
		if (!_comparisonDesc) {
			return false;
		}
	}

	ID3D11Texture2D* source = _frameSource->GetOutput();
	if (_comparisonDrawer) {
		return _comparisonDrawer->ResizeTextures(*_comparisonDesc, option, _backendResources,
			&source);
	}
	auto drawer = std::make_unique<EffectDrawer>();
	if (!drawer->Initialize(*_comparisonDesc, option, _backendResources, _backendDescriptorStore, &source)) {
		return false;
	}
	_comparisonDrawer = std::move(drawer);
	return true;
}

void Renderer::_UpdateDestRect() noexcept {
	D3D11_TEXTURE2D_DESC desc{};
	_frontendSharedTexture->GetDesc(&desc);
	const auto& window = ScalingWindow::Get();
	_destRect = AlignOutput(window.RendererRect(), {LONG(desc.Width), LONG(desc.Height)}, window.Options().outputAlignment);
}

HANDLE Renderer::_CreateSharedTexture(ID3D11Texture2D* effectsOutput) noexcept {
	D3D11_TEXTURE2D_DESC desc;
	effectsOutput->GetDesc(&desc);
	SIZE textureSize = { (LONG)desc.Width, (LONG)desc.Height };

	// 创建共享纹理
	_backendSharedTexture = DirectXHelper::CreateTexture2D(
		_backendResources.GetD3DDevice(),
		DXGI_FORMAT_R8G8B8A8_UNORM,
		textureSize.cx,
		textureSize.cy,
		D3D11_BIND_SHADER_RESOURCE,
		D3D11_USAGE_DEFAULT,
		D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX
	);
	if (!_backendSharedTexture) {
		Logger::Get().Error("创建 Texture2D 失败");
		return NULL;
	}

	_backendSharedTextureMutex = _backendSharedTexture.try_as<IDXGIKeyedMutex>();

	winrt::com_ptr<IDXGIResource> sharedDxgiRes = _backendSharedTexture.try_as<IDXGIResource>();

	HANDLE sharedHandle = NULL;
	HRESULT hr = sharedDxgiRes->GetSharedHandle(&sharedHandle);
	if (FAILED(hr)) {
		Logger::Get().ComError("GetSharedHandle 失败", hr);
		return NULL;
	}

	return sharedHandle;
}

void Renderer::_BackendThreadProc() noexcept {
#ifdef _DEBUG
	SetThreadDescription(GetCurrentThread(), L"Magpie-缩放后端线程");
#endif

	StaDispatcher dispatcher;
	if (const HRESULT hr = dispatcher.Start(_backendThreadDispatcher); FAILED(hr)) {
		Logger::Get().ComError("Initialize the renderer dispatcher", hr);
		_backendLink.Publish(std::nullopt);
		return;
	}
	if (_backendLink.Stopping()) return;
	if (ScalingWindow::Get().Options().IsVnMeasureEnabled()) {
		_vnTimings.emplace();
	}

	const auto previewHandle = _InitBackend();
	_backendLink.Publish(previewHandle);
	if (!previewHandle) {
		_frameSource.reset();
		return;
	}
	Logger::Get().Info("Backend texture and capture are ready");

	auto se = wil::scope_exit([this, &dispatcher] {
		_jobs.Close();
		// Service accepted coroutines. A rejected dispatcher switch can also
		// finish on a pool thread, so do not depend on one last window message.
		while (_jobs.Pending()) {
			MsgWaitForMultipleObjectsEx(0, nullptr, 25, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
			MSG msg;
			while (_jobs.Pending() && PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
				DispatchMessage(&msg);
			}
		}

		// Queued resize and capture calls still borrow the frame source.
		// Retire the dispatcher on this STA before releasing those resources.
		if (const HRESULT hr = dispatcher.Shutdown(); FAILED(hr)) {
			Logger::Get().ComError("Shut down renderer dispatcher", hr);
		}

		// 不能在前端线程释放
		_comparisonDrawer.reset();
		_vnPartial.reset();
		_vnIndirect.reset();
		_vnBitmapStage.reset();
		_vnHybridStage.reset();
		_autoDialogue.reset();
		_playSource.reset();
		_samplingRestore.reset();
		if (const auto& manifest = ScalingWindow::Get().Options().sharedTextureOutput) {
			manifest->Clear();
			_externalPendingOutput = nullptr;
			_externalTexture.reset();
		}
		if (const auto& viewport = ScalingWindow::Get().Options().sharedViewportOutput) {
			viewport->Clear();
		}
		if (_vnTimings) {
			const auto& stats = *_vnTimings;
			const auto us = [](auto duration) {
				return std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
			};
			Logger::Get().Info(fmt::format(
				"VN backend metrics: updates={} captured={} attempts={} forced={} full={} partial={} indirect={} unchanged={} "
				"published={} failures={} comparison_us={} full_render_wait_us={} partial_render_wait_us={} indirect_render_wait_us={} "
				"bilinear={} bilinear_render_wait_us={} external_copied={} external_busy={} external_retries={} "
				"external_failed={} external_submit_us={} detached_deferred={}",
				stats.sourceUpdates, stats.newFrames, stats.attempts, stats.forced, stats.full, stats.partial, stats.indirect,
				stats.unchanged, stats.published, stats.failures, us(stats.comparison), us(stats.fullFence),
				us(stats.partialFence), us(stats.indirectFence), stats.bilinear, us(stats.bilinearFence),
				stats.externalCopied, stats.externalBusy, stats.externalRetries, stats.externalFailed,
				us(stats.externalPublish), stats.detachedDeferred));
			stats.compositedFenceAge.Log("compositor");
			stats.dequeuedFenceAge.Log("dequeued");
		}
		_frameSource.reset();
	});

	StepTimerStatus stepTimerStatus = StepTimerStatus::WaitingForNewFrame;
	const bool waitMsgForNewFrame =
		_frameSource->WaitType() == FrameSourceWaitType::WaitForMessage;
	_gateDetachedEffectsOnConsumer = waitMsgForNewFrame && bool(ScalingWindow::Get().Options().detachedOutput);
	const uint32_t firstTimeout = ScalingWindow::Get().Options().firstCaptureTimeoutMs;
	// Only the first picture has a deadline. An opening black frame proves
	// that capture is live and may legitimately wait for user input.
	ULONGLONG firstDeadline = waitMsgForNewFrame && firstTimeout ? GetTickCount64() + firstTimeout : 0;

	MSG msg;
	while (!_backendLink.Stopping()) {
		const auto now = GetTickCount64();
		const DWORD firstWait = !firstDeadline ? INFINITE :
			now >= firstDeadline ? 0 : DWORD(firstDeadline - now);
		bool fpsUpdated = false;
		const bool needReadNotification = _detachedSlotOccupied || bool(_externalPendingOutput);
		HANDLE readEvent = needReadNotification && _externalTexture ? _externalTexture->ConsumedEvent() : nullptr;
		stepTimerStatus = _stepTimer.WaitForNextFrame(
			waitMsgForNewFrame && stepTimerStatus != StepTimerStatus::WaitingForFPSLimiter &&
				stepTimerStatus != StepTimerStatus::ExternalFrameRead,
			fpsUpdated, _backendLink.StopEvent(), readEvent, firstWait
		);
		if (stepTimerStatus == StepTimerStatus::Stop) return;
		if (stepTimerStatus == StepTimerStatus::WaitFailed) {
			_StopOnRenderFailure("Wait for the next frame", HRESULT_FROM_WIN32(GetLastError()));
			return;
		}

		while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
			if (msg.message == WM_QUIT) {
				return;
			}
			if (_backendLink.Stopping()) return;
			DispatchMessage(&msg);
		}

		if (stepTimerStatus == StepTimerStatus::ExternalFrameRead) {
			_detachedSlotOccupied = false;
			if (_detachedRequest != DetachedRequest::None) {
				// A newer captured input will supersede an already shaded output.
				_externalPendingOutput = nullptr;
			}
			if (_externalPendingOutput && !_renderFailed.load()) {
				if (_vnTimings) {
					++_vnTimings->externalRetries;
				}
				_PublishExternalTexture(_externalPendingOutput.get());
			}
			continue;
		}

		if (stepTimerStatus == StepTimerStatus::WaitingForFPSLimiter) {
			// 新帧消息可能已被处理，之后的 WaitForNextFrame 不要等待消息，直到状态变化
			continue;
		}

		FrameSourceState frameState = _UpdateCapture();
		if (frameState == FrameSourceState::NewFrame) {
			_waitingForCapturedFrame = false;
			firstDeadline = 0;
		} else if (frameState == FrameSourceState::BlackOpening) {
			// The capture channel is live. A dark prologue may wait for input.
			firstDeadline = 0;
		} else if (frameState == FrameSourceState::Waiting && firstDeadline && GetTickCount64() >= firstDeadline) {
			Logger::Get().Error("Timed out waiting for the first captured frame");
			frameState = FrameSourceState::Error;
		}
		if (_vnTimings) {
			++_vnTimings->sourceUpdates;
			_vnTimings->newFrames += frameState == FrameSourceState::NewFrame;
		}
		if (_gateDetachedEffectsOnConsumer && _detachedSlotOccupied && frameState == FrameSourceState::NewFrame) {
			if (_detachedRequest == DetachedRequest::None) {
				_detachedRequest = DetachedRequest::Source;
			}
			if (_vnTimings) {
				++_vnTimings->detachedDeferred;
			}
			continue;
		}
		const bool drawDeferred = !_detachedSlotOccupied && _detachedRequest != DetachedRequest::None;
		// A visual novel can hold one frame indefinitely. Apply a finished
		// analysis on the idle wake even if WGC supplies no new pixels.
		const bool samplingReady = frameState == FrameSourceState::Waiting &&
			!_detachedSlotOccupied && _RefreshSamplingRestore();
		switch (frameState) {
		case FrameSourceState::BlackOpening:
			break;
		case FrameSourceState::Waiting:
			if (stepTimerStatus != StepTimerStatus::ForceNewFrame && !drawDeferred && !samplingReady) {
				if (fpsUpdated) {
					// FPS 变化则要求前端重新渲染以更新叠加层，调整大小时这个操作十分必要
					PostMessage(ScalingWindow::Get().Handle(),
						CommonSharedConstants::WM_FRONTEND_RENDER, 0, 0);
				}
				break;
			}

			// 强制帧
			[[fallthrough]];
		case FrameSourceState::NewFrame: {
			const bool forced = stepTimerStatus == StepTimerStatus::ForceNewFrame
				|| _detachedRequest == DetachedRequest::Forced || samplingReady;
			_detachedRequest = DetachedRequest::None;
			_BackendRender(_effectDrawers.back().GetOutputTexture(), forced);
			// 通知前端执行渲染
			PostMessage(ScalingWindow::Get().Handle(),
				CommonSharedConstants::WM_FRONTEND_RENDER, 0, 0);
			break;
		}
		case FrameSourceState::Error:
			// 捕获出错，退出缩放
			_renderFailed.store(true);
			_QueueScalingFailure(ScalingError::CaptureFailed);
			return;
		}
	}
}

std::optional<HANDLE> Renderer::_InitBackend() noexcept {
	if (!_backendResources.Initialize(false)) {
		return std::nullopt;
	}
	LogAdapter(_backendResources.GetGraphicsAdapter(), "capture and effects");
	_useWarpEffects = !ScalingWindow::Get().Options().warpEffects.empty() && _backendResources.IsWarp();
	if (_useWarpEffects) Logger::Get().Info("WARP software rendering selected the lightweight upscaling chain");
	
	ID3D11Device5* d3dDevice = _backendResources.GetD3DDevice();
	_backendDescriptorStore.Initialize(d3dDevice);

	_waitingForCapturedFrame = ScalingWindow::Get().Options().playerView != VnPlayerView::None;
	if (!_InitFrameSource()) {
		return std::nullopt;
	}

	{
		std::optional<float> maxFrameRate;
		if (_frameSource->WaitType() == FrameSourceWaitType::NoWait) {
			// 某些捕获方式不会限制捕获帧率，因此将捕获帧率限制为屏幕刷新率
			const ScalingWindow& window = ScalingWindow::Get();
			const HWND timingWindow = window.Options().HasPreferredOutputDisplay() ? window.Handle() : window.SrcTracker().Handle();
			if (HMONITOR hMon = MonitorFromWindow(timingWindow, MONITOR_DEFAULTTONEAREST)) {
				MONITORINFOEX mi{ { sizeof(MONITORINFOEX) } };
				GetMonitorInfo(hMon, &mi);

				DEVMODE dm{ .dmSize = sizeof(DEVMODE) };
				EnumDisplaySettings(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm);

				if (dm.dmDisplayFrequency > 0) {
					Logger::Get().Info(fmt::format("屏幕刷新率: {}", dm.dmDisplayFrequency));
					maxFrameRate = float(dm.dmDisplayFrequency);
				}
			}
		}

		const ScalingOptions& options = ScalingWindow::Get().Options();
		if (options.maxFrameRate) {
			if (!maxFrameRate || *options.maxFrameRate < *maxFrameRate) {
				maxFrameRate = options.maxFrameRate;
			}
		}
		
		// 测试着色器性能时最小帧率应设为无限大，但由于 /fp:fast 下无限大不可靠，因此改为使用 max()，
		// 和无限大效果相同。
		const float minFrameRate = options.detachedOutput ? 0.0f :
			options.IsBenchmarkMode() ? std::numeric_limits<float>::max() : options.minFrameRate;
		_stepTimer.Initialize(minFrameRate, maxFrameRate, options.isolatedCapture && !options.IsBenchmarkMode());
	}

	const ScalingWindow& window = ScalingWindow::Get();
	HANDLE sharedHandle = nullptr;
	const auto buildGraph = [&]() {
		auto* output = _BuildEffects();
		if (!output) return false;
		if (window.Options().detachedOutput) return true;
		sharedHandle = _CreateSharedTexture(output);
		return sharedHandle != nullptr;
	};

	bool graphReady = false;
	if (!_useWarpEffects) {
		const auto quality = EnhancedAnime4KQuality(window.Options(), _backendResources,
			_frameSource->GetOutput(), Win32Helper::GetSizeOfRect(window.RendererRect()));
		for (const auto& [tier, model] : VnQuality::EnhancedModels) {
			if (tier > quality) continue;
			_enhancedEffects = window.Options().effects;
			_enhancedEffects.front().name = model;
			if (buildGraph()) {
				Logger::Get().Info(fmt::format("Anime4K hardware quality: {}", model));
				graphReady = true;
				break;
			}
			Logger::Get().Warn(fmt::format("Anime4K graph {} could not start; trying a lighter model", model));
			_backendSharedTextureMutex = nullptr;
			_backendSharedTexture = nullptr;
			_autoDialogue.reset();
			_samplingRestore.reset();
			_effectDrawers.clear();
			_outputFitDesc = nullptr;
		}
	}
	if (!graphReady) {
		_enhancedEffects.clear();
		if (!buildGraph()) return std::nullopt;
	}

	HRESULT hr = d3dDevice->CreateFence(
		_fenceValue, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&_d3dFence));
	if (FAILED(hr)) {
		// GH#979
		// 这个错误会在某些很旧的显卡上出现，似乎是驱动的 bug。文档中提到 ID3D11Device5::CreateFence 
		// 和 ID3D12Device::CreateFence 等价，但支持 DX12 的显卡也有失败的可能，如 GH#1013
		Logger::Get().ComError("CreateFence 失败", hr);
		_backendInitError = ScalingError::CreateFenceFailed;
		return std::nullopt;
	}

	if (!_fenceEvent.try_create(wil::EventOptions::None, nullptr)) {
		Logger::Get().Win32Error("CreateEvent 失败");
		return std::nullopt;
	}

	// 最后启动捕获以尽可能推迟显示黄色边框 (Win10) 或禁用圆角 (Win11)
	if (!_frameSource->Start()) {
		Logger::Get().Error("启动捕获失败");
		_backendInitError = ScalingError::CaptureFailed;
		return std::nullopt;
	}

	return sharedHandle;
}

void Renderer::_InitializeVnRegionState() noexcept {
	auto previous = std::move(_vnIndirect);
	// Rotating puts both surfaces in the descriptor cache. A resize can
	// replace the planner, leaving its inactive slot otherwise pinned.
	if (previous) _backendDescriptorStore.RemoveCache(previous->HistoryTexture());
	if (_verifiedVnSourceDigests[0].empty()) return;
	if (_effectDescs.size() == 1 && FindVnAnimeModel(_effectDescs.front().name) &&
		!_effectDrawers.empty() && _effectDrawers.size() <= 2) {
		auto state = previous ? std::move(previous) : std::make_unique<VnIndirectState>();
		const auto& options = ScalingWindow::Get().Options();
		const auto* input = _effectDrawers.front().GetTexture(0);
		const bool samePixels = input == _frameSource->GetOutput();
		const bool planDialogue = samePixels && !_playSource && options.autoProtectDialogue &&
			!options.hybridDialogueRegion && !options.bitmapDialogueRegion;
		if (state->InitializeAnime4K(_backendResources.GetD3DDC(), _effectDrawers,
			_verifiedVnSourceDigests[0], _verifiedVnSourceDigests[1], planDialogue)) {
			_vnIndirect = std::move(state);
			Logger::Get().Info(fmt::format("Enabled {} GPU region passes for Anime4K", _vnIndirect->PassCount()));
		} else {
			Logger::Get().Info("Anime4K region planning unavailable for this input; drawing full frames");
		}
		return;
	}
	if (_verifiedVnSourceDigests[1].empty() || _effectDrawers.size() != 2) return;

	const auto size = [](ID3D11Texture2D* texture) -> VnDirtySize {
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		return { int32_t(desc.Width), int32_t(desc.Height) };
	};
	// If a game-fit stage restores the authored resolution, the input to
	// CuNNy is that working surface. The CPU planner runs before restoration
	// and is valid only for a direct capture. GPU plans run afterwards.
	auto* source = _effectDrawers.front().GetTexture(0);
	const bool directCapture = source == _frameSource->GetOutput();
	const VnDirtyGraph graph{
		.cunnySourceSha256 = _verifiedVnSourceDigests[0],
		.bicubicSourceSha256 = _verifiedVnSourceDigests[1],
		.magpieFxVersion = 4,
		.dispatchOriginABI = VnDirtyGraph::DispatchOriginABI,
		.source = size(source),
		.cunnyOutput = size(_effectDrawers[0].GetOutputTexture()),
		.finalOutput = size(_effectDrawers[1].GetOutputTexture()),
		.indirectDispatchABI = VnDirtyGraph::IndirectDispatchABI,
	};
	ID3D11DeviceContext4* context = _backendResources.GetD3DDC();
	if (_effectDrawers[0].SupportsVnIndirect() && _effectDrawers[1].SupportsVnIndirect()) {
		auto state = previous ? std::move(previous) : std::make_unique<VnIndirectState>();
		const auto& options = ScalingWindow::Get().Options();
		const bool planDialogue = directCapture && options.autoProtectDialogue && !options.hybridDialogueRegion && !options.bitmapDialogueRegion;
		if (state->Initialize(context, source, graph, planDialogue)) {
			_vnIndirect = std::move(state);
			Logger::Get().Info(_vnIndirect->PlansDialogue() ? "Enabled GPU region updates for artwork and automatic text protection" :
				"Enabled GPU region updates for artwork");
		} else {
			Logger::Get().Info("VN GPU-owned regions unavailable for this graph; drawing full frames");
		}
	} else if (directCapture && _effectDrawers[0].SupportsVnRegions() && _effectDrawers[1].SupportsVnRegions()) {
		auto state = std::make_unique<VnPartialState>();
		if (state->Initialize(context, source, graph, ++_vnGeneration)) {
			_vnPartial = std::move(state);
			Logger::Get().Info("Enabled validated experimental VN dirty-region graph");
		}
	}
}

ID3D11Texture2D* Renderer::_RetainableCapture() const noexcept {
	if (!_frameSource->CanRotateOutput() || _playSource || _comparisonDrawer || _vnPartial ||
		_vnBitmapStage || _vnHybridStage || _effectDrawers.empty()) return nullptr;
	auto* capture = _frameSource->GetOutput();
	if (_samplingRestore && !_samplingRestore->CanRotate(capture)) return nullptr;
	return capture == _effectDrawers.front().GetTexture(0) ? capture : nullptr;
}

FrameSourceState Renderer::_UpdateCapture() noexcept {
	auto* spare = _vnIndirect ? _vnIndirect->SpareCapture() : nullptr;
	if (!spare) return _frameSource->Update();
	if (!_RetainableCapture()) {
		// A comparison view or a new graph may pin the current texture.
		_vnIndirect->Invalidate();
		return _frameSource->Update();
	}

	const auto state = _frameSource->UpdateInto(spare);
	if (state == FrameSourceState::NewFrame && !_vnIndirect->AcceptCapture(spare,
		{_effectDrawers.front(), _autoDialogue.get(), _samplingRestore.get()})) {
		Logger::Get().Error("Failed to bind the captured frame to all readers");
		return FrameSourceState::Error;
	}
	return state;
}

void Renderer::_BackendRender(ID3D11Texture2D* effectsOutput, bool forced) noexcept {
	if (_renderFailed.load() || _waitingForCapturedFrame) {
		return;
	}
	using Clock = std::chrono::steady_clock;
	const bool comparingBilinear = bool(_comparisonDrawer);
	// Change the source before either planner can reuse the prior frame.
	if (_RefreshSamplingRestore()) forced = true;
	const bool planOnCpu = !comparingBilinear && bool(_vnPartial);
	const auto beginCompare = _vnTimings && planOnCpu ? Clock::now() : Clock::time_point{};
	auto plan = planOnCpu ? _vnPartial->Plan(!forced && !_effectsProfiler.IsProfiling()) : VnDirtyPlan{};
	if (_vnTimings) {
		++_vnTimings->attempts;
		_vnTimings->forced += forced;
		if (planOnCpu) {
			_vnTimings->comparison += Clock::now() - beginCompare;
		}
	}
	if (plan.kind == VnDirtyPlanKind::Empty) {
		_vnPartial->Commit(plan.kind);
		if (_vnTimings) {
			++_vnTimings->unchanged;
		}
		return;
	}

	bool completed = false;
	auto invalidate = wil::scope_exit([&] {
		if (!completed) {
			if (_vnPartial) {
				_vnPartial->Invalidate();
			}
			if (_vnIndirect) {
				_vnIndirect->Invalidate();
			}
			if (_vnHybridStage) {
				_vnHybridStage->Invalidate();
			}
			if (_vnTimings) {
				++_vnTimings->failures;
			}
		}
	});
	const bool measurePlayer = _measurePlayerProcessing.load(std::memory_order_relaxed);
	const auto beginRender = (_vnTimings || measurePlayer) ? Clock::now() : Clock::time_point{};
	_stepTimer.PrepareForRender();

	ID3D11DeviceContext4* d3dDC = _backendResources.GetD3DDC();
	d3dDC->ClearState();

	if (ID3D11Buffer* t = _dynamicCB.get()) {
		_UpdateDynamicConstants();
		d3dDC->CSSetConstantBuffers(1, 1, &t);
	}

	bool drewIndirect = false;
	if (comparingBilinear) {
		EffectsProfiler disabledProfiler;
		_comparisonDrawer->Draw(disabledProfiler);
		effectsOutput = _comparisonDrawer->GetOutputTexture();
	} else {
		_effectsProfiler.OnBeginEffects(d3dDC);
		if (_samplingRestore) _samplingRestore->Draw();
		if (_playSource) {
			EffectsProfiler disabledProfiler;
			_playSource->Draw(disabledProfiler);
		}
		if (_vnIndirect && !forced && !_effectsProfiler.IsProfiling() && _vnIndirect->Plan()) {
			drewIndirect = _vnIndirect->DrawArtwork(_effectDrawers);
		}
		if (plan.kind == VnDirtyPlanKind::Partial) {
			for (size_t i = 0; i < plan.patchCount; ++i) {
				const auto& patch = plan.patches[i];
				if (!_effectDrawers[0].DrawRegion(patch.cunny) ||
					!_effectDrawers[1].DrawRegion(std::span(&patch.bicubic, 1))) {
					plan.kind = VnDirtyPlanKind::Full;
					break;
				}
			}
		}
		if (plan.kind == VnDirtyPlanKind::Full && !drewIndirect) {
			const EffectDrawer* art = _effectDrawers.data();
			for (const EffectDrawer& effectDrawer : _effectDrawers) {
				effectDrawer.Draw(_effectsProfiler);
				if (&effectDrawer == art && _vnHybridStage) {
					_vnHybridStage->Draw(forced || _effectsProfiler.IsProfiling());
				}
			}
			if (_vnBitmapStage) {
				_vnBitmapStage->DrawAfterFullFit();
			}
		}
		_effectsProfiler.OnEndEffects(d3dDC);
		if (_autoDialogue) {
			// Grid detection can activate after initialization. A recovered
			// network surface no longer describes every original text pixel.
			const bool recovering = _samplingRestore && _samplingRestore->RecoveredSize().cx;
			effectsOutput = _autoDialogue->Draw(drewIndirect && !recovering ? _vnIndirect.get() : nullptr);
		}
	}

	HRESULT hr = Graphics::CompleteGpuWork(_backendResources.GetD3DDevice(), d3dDC,
		_d3dFence.get(), _fenceValue, _fenceEvent.get(), RenderFenceWaitMilliseconds);
	if (FAILED(hr)) {
		_StopOnRenderFailure("Complete effects on GPU", hr);
		return;
	}
	if (measurePlayer) {
		const auto us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - beginRender).count();
		_playerProcessingUs.store(uint32_t(us), std::memory_order_relaxed);
	}
	if (_vnTimings) {
		if (!forced && !comparingBilinear && ScalingWindow::Get().Options().captureMethod == CaptureMethod::GraphicsCapture) {
			const auto fence = VnQpc100nsNow();
			const auto capture = _frameSource->LatestCaptureTimestamps();
			_vnTimings->compositedFenceAge.Record(capture.compositor, fence);
			_vnTimings->dequeuedFenceAge.Record(capture.dequeued, fence);
		}
		const auto elapsed = Clock::now() - beginRender;
		if (comparingBilinear) {
			++_vnTimings->bilinear;
			_vnTimings->bilinearFence += elapsed;
		} else if (drewIndirect) {
			++_vnTimings->indirect;
			_vnTimings->indirectFence += elapsed;
		} else if (plan.kind == VnDirtyPlanKind::Full) {
			++_vnTimings->full;
			_vnTimings->fullFence += elapsed;
		} else {
			++_vnTimings->partial;
			_vnTimings->partialFence += elapsed;
		}
	}

	// 查询效果的渲染时间
	if (!comparingBilinear) {
		_effectsProfiler.QueryTimings(d3dDC);
	}

	if (_backendSharedTextureMutex) {
		// 渲染完成后再更新 _sharedTextureMutexKey，否则前端必须等待，降低光标流畅度
		const uint64_t key = ++_sharedTextureMutexKey;
		hr = _backendSharedTextureMutex->AcquireSync(key - 1, SharedTextureWaitMilliseconds);
		if (hr != S_OK) {
			_StopOnRenderFailure("AcquireSync (backend)", hr);
			return;
		}
		d3dDC->CopyResource(_backendSharedTexture.get(), effectsOutput);
		hr = _backendSharedTextureMutex->ReleaseSync(key);
		if (hr != S_OK) {
			_StopOnRenderFailure("ReleaseSync (backend)", hr);
			return;
		}
	}

	if (planOnCpu) {
		_vnPartial->Commit(plan.kind);
	}
	if (_vnIndirect && !comparingBilinear) {
		_vnIndirect->Commit(_RetainableCapture());
	}
	completed = true;
	if (_vnTimings) {
		++_vnTimings->published;
	}

	if (_backendSharedTextureMutex) {
		// https://learn.microsoft.com/en-us/windows/win32/api/d3d11/nf-d3d11-id3d11device-opensharedresource
		d3dDC->Flush();
	}
	_PublishExternalTexture(effectsOutput);
}

void Renderer::_PublishExternalTexture(ID3D11Texture2D* output) noexcept {
	const auto& options = ScalingWindow::Get().Options();
	const auto& manifest = options.sharedTextureOutput;
	if (!manifest || _externalTextureUnavailable) {
		return;
	}
	using Clock = std::chrono::steady_clock;
	const auto begin = _vnTimings ? Clock::now() : Clock::time_point{};
	const auto recordTime = wil::scope_exit([&] {
		if (_vnTimings) {
			_vnTimings->externalPublish += Clock::now() - begin;
		}
	});
	const auto stop = [&](std::string_view step, HRESULT failure) {
		Logger::Get().ComError(step, failure);
		manifest->Clear();
		if (options.sharedViewportOutput) {
			options.sharedViewportOutput->Clear();
		}
		_externalPendingOutput = nullptr;
		_externalTexture.reset();
		_externalTextureUnavailable = true;
		if (_vnTimings) {
			++_vnTimings->externalFailed;
		}
		if (options.detachedOutput) {
			_StopOnRenderFailure("Detached texture output", failure);
		}
	};

	try {
		D3D11_TEXTURE2D_DESC desc{};
		output->GetDesc(&desc);
		if (!_externalTexture) {
			_externalTexture = std::make_unique<VnSharedTextureProducer>();
		}
		const auto& info = _externalTexture->Info();
		if (desc.Width != info.width || desc.Height != info.height || desc.Format != info.format) {
			_externalTextureDescribed = false;
			if (options.sharedViewportOutput) {
				options.sharedViewportOutput->Clear();
			}
			const HRESULT created = _externalTexture->Create(_backendResources.GetD3DDevice(), desc.Width,
				desc.Height, desc.Format);
			if (FAILED(created)) {
				stop("Create the optional external texture", created);
				return;
			}
		}

		const auto state = _externalTexture->Publish(_backendResources.GetD3DDC(), output);
		if (state == VnTextureTransfer::Failed) {
			stop("Copy an external texture frame", E_FAIL);
			return;
		}
		if (_vnTimings) {
			_vnTimings->externalCopied += state == VnTextureTransfer::Copied;
			_vnTimings->externalBusy += state == VnTextureTransfer::NoFrame;
		}
		_detachedSlotOccupied = _gateDetachedEffectsOnConsumer;
		if (state == VnTextureTransfer::NoFrame) {
			// The preview keeps publishing. Retain only the last completed output
			// so a slow or late consumer can still get it once the queue clears.
			if (_externalPendingOutput.get() != output) {
				_externalPendingOutput.copy_from(output);
			}
			return;
		}
		_externalPendingOutput = nullptr;
		if (!_externalTextureDescribed) {
			const HRESULT written = manifest->Write(_externalTexture->Info());
			if (FAILED(written)) {
				stop("Write the external texture manifest", written);
				return;
			}
			if (options.sharedViewportOutput && _externalSourceViewport) {
				const HRESULT geometry = options.sharedViewportOutput->Write(info, *_externalSourceViewport);
				if (FAILED(geometry)) {
					options.sharedViewportOutput->Clear();
					Logger::Get().ComError("Write the optional source viewport", geometry);
				}
			}
			_externalTextureDescribed = true;
			_detachedFrameReady.store(true, std::memory_order_release);
			Logger::Get().Info("The optional external texture is available");
		}
	} catch (const std::exception&) {
		stop("Publish the optional external texture", E_FAIL);
	}
}

void Renderer::_StopOnRenderFailure(std::string_view operation, HRESULT result) noexcept {
	if (_renderFailed.exchange(true)) {
		return;
	}
	// A missed key cannot be replayed safely. Tear down the device views after
	// the current frontend render or resize callback returns.
	Logger::Get().Error(fmt::format("{} failed (0x{:08X})", operation, uint32_t(result)));
	_QueueScalingFailure(ScalingError::ScalingFailedGeneral);
}

void Renderer::_QueueScalingFailure(ScalingError error) noexcept {
	// The backend may finish reporting an error after this renderer's window has closed.
	ScalingWindow::Dispatcher().TryEnqueue([run = _runId, error] {
		auto& window = ScalingWindow::Get();
		if (window.Handle() && run == ScalingWindow::RunId()) {
			window.ShowError(error);
			window.Stop();
		}
	});
}

bool Renderer::_UpdateDynamicConstants() const noexcept {
	// cbuffer __CB2 : register(b1) { uint __frameCount; };

	ID3D11DeviceContext4* d3dDC = _backendResources.GetD3DDC();

	D3D11_MAPPED_SUBRESOURCE ms;
	HRESULT hr = d3dDC->Map(_dynamicCB.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &ms);
	if (SUCCEEDED(hr)) {
		// 避免使用 *(uint32_t*)ms.pData，见
		// https://learn.microsoft.com/en-us/windows/win32/api/d3d11/nf-d3d11-id3d11devicecontext-map
		const uint32_t frameCount = _stepTimer.GetFrameCount();
		std::memcpy(ms.pData, &frameCount, 4);
		d3dDC->Unmap(_dynamicCB.get(), 0);
	} else {
		Logger::Get().ComError("Map 失败", hr);
		return false;
	}

	return true;
}

static void AppendSuffixToScreenshotFilename(std::wstring& screenshotFileName) noexcept {
	const ScalingOptions& options = ScalingWindow::Get().Options();

	uint32_t suffixNum = 1;

	WIN32_FIND_DATA findData{};
	wil::unique_hfind hFind(FindFirstFileEx(
		StrHelper::Concat(options.screenshotsDir.native(), L"\\", screenshotFileName, L"*").c_str(),
		FindExInfoBasic, &findData, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH));
	if (hFind) {
		do {
			std::wstring_view fileName(findData.cFileName);

			// 不考虑扩展名
			if (size_t dotPos = fileName.find_last_of(L'.'); dotPos != std::wstring_view::npos) {
				fileName.remove_suffix(fileName.size() - dotPos);
			}

			// 文件名重复时格式为 "{baseFileName} ({suffixNum})"

			// 原始文件名视为 1
			if (fileName.size() == screenshotFileName.size()) {
				assert(fileName == screenshotFileName);
				suffixNum = std::max(suffixNum, 2u);
				continue;
			}

			// 后缀至少 4 个字符
			if (fileName.size() < screenshotFileName.size() + 4) {
				continue;
			}

			fileName.remove_prefix(screenshotFileName.size());

			if (!fileName.starts_with(L" (") || !fileName.ends_with(L')')) {
				continue;
			}

			uint32_t curSuffixNum;
			std::string curSuffixNumStr = StrHelper::UTF16ToUTF8(
				std::wstring_view(fileName.data() + 2, fileName.size() - 3));
			const char* end = curSuffixNumStr.data() + curSuffixNumStr.size();

			std::from_chars_result result = std::from_chars(
				curSuffixNumStr.data(), end, curSuffixNum);
			if (result.ec != std::errc{} || result.ptr != end || curSuffixNum < 2) {
				continue;
			}

			suffixNum = std::max(suffixNum, curSuffixNum + 1);
		} while (FindNextFile(hFind.get(), &findData));
	}

	if (suffixNum > 1) {
		screenshotFileName += L" (";
		screenshotFileName += StrHelper::ToWString(suffixNum);
		screenshotFileName += L')';
	}
}

// screenshotFileName 的生命周期比协程更长
[[gsl::suppress("26811")]]
winrt::IAsyncOperation<int> Renderer::_TakeScreenshotImpl(
	uint32_t effectIdx,
	uint32_t passIdx,
	uint32_t outputIdx,
	std::wstring& screenshotFileName
) noexcept {
	// 截图流程:
	// 1. 后端线程发出渲染和复制纹理的 GPU 指令
	// 2. 转到线程池等待 GPU 完成
	// 3. 转到后端线程复制纹理数据到内存
	// 4. 转到线程池写入图片

	ID3D11Device5* d3dDevice = _backendResources.GetD3DDevice();
	ID3D11DeviceContext4* d3dDC = _backendResources.GetD3DDC();
	ID3D11Texture2D* sourceTex;
	EffectIntermediateTextureFormat format;
	// 效果输出保存为 png，中间结果保存为 dds
	const wchar_t* imgFormat;

	if (passIdx == std::numeric_limits<uint32_t>::max()) {
		const bool finalComparison = _comparisonDrawer && effectIdx + 1 == _effectDrawers.size();
		sourceTex = finalComparison ? _comparisonDrawer->GetOutputTexture() : _effectDrawers[effectIdx].GetOutputTexture();
		if (!finalComparison && _autoDialogue && effectIdx + 1 == _effectDrawers.size()) sourceTex = _autoDialogue->Output();
		format = finalComparison ? _comparisonDesc->textures[1].format : _activeEffectDescs[effectIdx]->textures[1].format;
		imgFormat = L"png";
	} else {
		const std::vector<EffectPassDesc>& passes = _activeEffectDescs[effectIdx]->passes;
		const uint32_t passCount = (uint32_t)passes.size();

		const SmallVector<uint32_t>& outputs = passes[passIdx].outputs;
		// 只有一个输出时才允许不提供 outputIdx
		assert(outputIdx != std::numeric_limits<uint32_t>::max() || outputs.size() == 1);
		const uint32_t targetOutput =
			outputIdx == std::numeric_limits<uint32_t>::max() ? outputs[0] : outputs[outputIdx];

		sourceTex = _effectDrawers[effectIdx].GetTexture(targetOutput);
		format = _activeEffectDescs[effectIdx]->textures[targetOutput].format;
		imgFormat = targetOutput == 1 ? L"png" : L"dds";

		// Regional draws retain final outputs, but their intermediate scratch textures
		// can contain different pass generations in different tiles.
		bool rebuild = (_vnPartial || _vnIndirect) && targetOutput != 1;
		for (uint32_t i = passIdx + 1; !rebuild && i + 1 < passCount; ++i) {
			const auto& currentOutputs = passes[i].outputs;
			rebuild = std::ranges::find(currentOutputs, targetOutput) != currentOutputs.end();
		}
		if (rebuild) {
			d3dDC->ClearState();
			if (ID3D11Buffer* t = _dynamicCB.get()) {
				d3dDC->CSSetConstantBuffers(1, 1, &t);
			}
			_effectDrawers[effectIdx].DrawForExport(*_activeEffectDescs[effectIdx], passIdx);
		}
	}

	// 创建 staging 纹理
	D3D11_TEXTURE2D_DESC desc;
	sourceTex->GetDesc(&desc);
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	desc.MiscFlags = 0;

	winrt::com_ptr<ID3D11Texture2D> stagingTex;
	HRESULT hr = d3dDevice->CreateTexture2D(&desc, nullptr, stagingTex.put());
	if (FAILED(hr)) {
		Logger::Get().ComError("CreateTexture2D 失败", hr);
		co_return (int)TakeScreenshotResult::InternalError;
	}

	d3dDC->CopyResource(stagingTex.get(), sourceTex);
	
	// 为避免混乱，使用独立的栅栏
	winrt::com_ptr<ID3D11Fence> localFence;
	wil::unique_event_nothrow localFenceEvent;

	hr = d3dDevice->CreateFence(
		0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&localFence));
	if (FAILED(hr)) {
		Logger::Get().ComError("CreateFence 失败", hr);
		co_return (int)TakeScreenshotResult::InternalError;
	}

	if (!localFenceEvent.try_create(wil::EventOptions::None, nullptr)) {
		Logger::Get().Win32Error("CreateEvent 失败");
		co_return (int)TakeScreenshotResult::InternalError;
	}

	hr = d3dDC->Signal(localFence.get(), 1);
	if (FAILED(hr)) {
		Logger::Get().ComError("Signal 失败", hr);
		co_return (int)TakeScreenshotResult::InternalError;
	}

	hr = localFence->SetEventOnCompletion(1, localFenceEvent.get());
	if (FAILED(hr)) {
		Logger::Get().ComError("SetEventOnCompletion 失败", hr);
		co_return (int)TakeScreenshotResult::InternalError;
	}

	d3dDC->Flush();

	// 转到后台等待 GPU 以防止卡顿
	co_await winrt::resume_background();
	const DWORD waited = WaitForSingleObject(localFenceEvent.get(), RenderFenceWaitMilliseconds);
	if (!(co_await _backendThreadDispatcher) || waited != WAIT_OBJECT_0 || FAILED(Graphics::CheckFence(1, localFence->GetCompletedValue(), d3dDevice))) {
		Logger::Get().Error("The screenshot GPU copy did not complete");
		co_return (int)TakeScreenshotResult::InternalError;
	}

	// 读取纹理数据到内存
	D3D11_MAPPED_SUBRESOURCE mapped;
	hr = d3dDC->Map(stagingTex.get(), 0, D3D11_MAP_READ, 0, &mapped);
	if (FAILED(hr)) {
		Logger::Get().ComError("Map 失败", hr);
		co_return (int)TakeScreenshotResult::InternalError;
	}

	std::vector<uint8_t> pixelData(size_t(mapped.RowPitch) * desc.Height);
	std::memcpy(pixelData.data(), mapped.pData, pixelData.size());

	d3dDC->Unmap(stagingTex.get(), 0);

	co_await winrt::resume_background();

	// 确保截图保存目录存在
	const ScalingOptions& options = ScalingWindow::Get().Options();

	if (options.screenshotsDir.empty()) {
		co_return (int)TakeScreenshotResult::InvalidDirectory;
	}

	if (!Win32Helper::CreateDir(options.screenshotsDir.c_str(), true)) {
		Logger::Get().Error("CreateDir 失败");
		co_return (int)TakeScreenshotResult::InvalidDirectory;
	}

	// 解析文件名模板
	{
		std::string fileNameUtf8;
		if (!ScreenshotFilenameTemplateHelper::Apply(
			options.screenshotFilenameTemplate,
			ScalingWindow::Get().SrcTracker().Handle(),
			fileNameUtf8
		)) {
			Logger::Get().Error("ScreenshotFilenameTemplateHelper::Apply 失败");
			co_return (int)TakeScreenshotResult::InvalidFilenameTemplate;
		}

		screenshotFileName = StrHelper::UTF8ToUTF16(fileNameUtf8);
	}

	// 加锁以保证后缀的唯一性
	static wil::srwlock lock;
	{
		auto lk = lock.lock_exclusive();

		AppendSuffixToScreenshotFilename(screenshotFileName);

		screenshotFileName += L'.';
		screenshotFileName += imgFormat;

		std::filesystem::path screenshotPath = options.screenshotsDir / screenshotFileName;

		if (!TextureHelper::SaveTexture(screenshotPath.c_str(), desc.Width, desc.Height,
			format, pixelData, mapped.RowPitch)) {
			Logger::Get().Error("TextureHelper::SaveTexture 失败");
			co_return (int)TakeScreenshotResult::InternalError;
		}
	}

	co_return (int)TakeScreenshotResult::Success;
}

winrt::fire_and_forget Renderer::_HideCaptureCursor(uint32_t runId) noexcept {
	if (ScalingWindow::RunId() != runId || !ScalingWindow::Get().Handle()) co_return;
	const auto dispatcher = ScalingWindow::Dispatcher();
	{
		auto& renderer = ScalingWindow::Get().Renderer();
		renderer._cursorDrawer.IsCursorVisible(false);
		renderer._FrontendRender();
	}
	co_await 200ms;
	if (!(co_await dispatcher) || ScalingWindow::RunId() != runId || !ScalingWindow::Get().Handle()) co_return;
	auto& renderer = ScalingWindow::Get().Renderer();
	if (!renderer._cursorDrawer.IsCursorVisible()) {
		renderer._cursorDrawer.IsCursorVisible(true);
		renderer._FrontendRender();
	}
}

// 监听 PrintScreen 实现截屏时隐藏光标
LRESULT CALLBACK Renderer::_LowLevelKeyboardHook(int nCode, WPARAM wParam, LPARAM lParam) {
	if (nCode != HC_ACTION || wParam != WM_KEYDOWN) {
		return CallNextHookEx(NULL, nCode, wParam, lParam);
	}

	KBDLLHOOKSTRUCT* info = (KBDLLHOOKSTRUCT*)lParam;
	if (info->vkCode == VK_SNAPSHOT) {
		// 为了缩短钩子处理时间，异步执行所有逻辑
		ScalingWindow::Dispatcher().TryEnqueue([runId = ScalingWindow::RunId()] {
			_HideCaptureCursor(runId);
		});
	}

	return CallNextHookEx(NULL, nCode, wParam, lParam);
}

}
