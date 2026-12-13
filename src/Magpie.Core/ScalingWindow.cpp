#include "pch.h"
#include "ScalingWindow.h"
#include "CommonSharedConstants.h"
#include "CursorManager.h"
#include "ExclModeHelper.h"
#include "Logger.h"
#include "Renderer.h"
#include "VnPlayerGeometry.h"
#include "VnPointerRelay.h"
#include "Win32Helper.h"
#include "WindowHelper.h"
#include <dwmapi.h>
#include <ShellScalingApi.h>
#include <timeapi.h>

namespace Magpie {

static UINT WM_MAGPIE_SCALINGCHANGED;
static constexpr wchar_t DetachedWindowClass[] = L"VN_Upscaler_DetachedCapture";
static constexpr UINT_PTR PlayerDragTimer = 0x633;
static constexpr UINT_PTR TouchActionTimer = 0x634;

// 窗口模式缩放时缩放窗口应遮挡源窗口和它的阴影，在四周留出 50 x DPI 缩放的空间
static constexpr int WINDOWED_MODE_MIN_SPACE_AROUND = 2 * 50;

static bool IsTopmostWindow(HWND hWnd) noexcept {
	return GetWindowExStyle(hWnd) & WS_EX_TOPMOST;
}

ScalingWindow::ScalingWindow() noexcept {}

ScalingWindow::~ScalingWindow() noexcept {
	Destroy();
}

static void LogRects(const RECT& srcRect, const RECT& rendererRect, const RECT& windowRect) noexcept {
	Logger::Get().Info(fmt::format("源矩形: {},{},{},{} ({}x{})",
		srcRect.left, srcRect.top, srcRect.right, srcRect.bottom,
		srcRect.right - srcRect.left, srcRect.bottom - srcRect.top));

	Logger::Get().Info(fmt::format("渲染矩形: {},{},{},{} ({}x{})",
		rendererRect.left, rendererRect.top, rendererRect.right, rendererRect.bottom,
		rendererRect.right - rendererRect.left, rendererRect.bottom - rendererRect.top));

	Logger::Get().Info(fmt::format("缩放窗口矩形: {},{},{},{} ({}x{})",
		windowRect.left, windowRect.top, windowRect.right, windowRect.bottom,
		windowRect.right - windowRect.left, windowRect.bottom - windowRect.top));
}

ScalingError ScalingWindow::_StartImpl(HWND hwndSrc) noexcept {
	Logger::Get().Info(fmt::format("缩放开始\n\t程序版本: {}\n\tOS 版本: {}\n\t管理员: {}",
#ifdef MP_VERSION_STRING
		STRINGIFY(MP_VERSION_STRING),
#elif defined(MP_COMMIT_ID)
		"dev (" STRINGIFY(MP_COMMIT_ID) ")",
#else
		"dev",
#endif
		Win32Helper::GetOSVersion().ToString<char>(),
		Win32Helper::IsProcessElevated() ? "是" : "否"
	));

#if _DEBUG
	OutputDebugString(fmt::format(L"可执行文件路径: {}\n窗口类: {}\n",
		Win32Helper::GetWindowExePath(hwndSrc), Win32Helper::GetWindowClassName(hwndSrc)).c_str());
#endif

	_runtimeError = ScalingError::NoError;
	_isFirstFrame = true;
	_isResizingOrMoving = false;
	_isPreparingForResizing = false;
	_isMovingDueToSrcMoved = false;
	_shouldWaitForGpu = false;
	_areResizeHelperWindowsVisible = false;
	_isSrcRepositioning = false;
	_alignedStopPending = false;
	_projectionPress = 0;
	_pictureTouch.Clear();
	_directFullscreenInput = false;

	if (_options.IsWindowedMode()) {
		if (_options.Is3DGameMode()) {
			return ScalingError::Windowed3DGameMode;
		} else if (_options.captureMethod == CaptureMethod::DesktopDuplication) {
			return ScalingError::WindowedDesktopDuplication;
		}
	}

	if (FindWindow(CommonSharedConstants::SCALING_WINDOW_CLASS_NAME, nullptr)) {
		Logger::Get().Error("已存在缩放窗口");
		return ScalingError::ScalingFailedGeneral;
	}

	bool isSrcInvisibleOrMinimized = false;
	if (ScalingError error = _srcTracker.Set(hwndSrc, _options, isSrcInvisibleOrMinimized);
		error != ScalingError::NoError
	) {
		Logger::Get().Error("初始化 SrcTracker 失败");
		return error;
	}

	if (isSrcInvisibleOrMinimized || (_srcTracker.IsMoving() && !_options.IsWindowedMode())) {
		// 等待源窗口状态改变
		_isSrcRepositioning = true;
		return ScalingError::NoError;
	}

	if (_srcTracker.IsZoomed()) {
		if (_options.IsWindowedMode()) {
			Logger::Get().Info("已最大化的窗口不支持窗口模式缩放");
			return ScalingError::BannedInWindowedMode;
		} else if (!_options.IsAllowScalingMaximized()) {
			Logger::Get().Info("源窗口已最大化");
			return ScalingError::Maximized;
		}
	}

	[[maybe_unused]] static Ignore _ = []() {
		WM_MAGPIE_SCALINGCHANGED =
			RegisterWindowMessage(CommonSharedConstants::WM_MAGPIE_SCALINGCHANGED);

		WNDCLASSEXW wcex = {
			.cbSize = sizeof(wcex),
			.style = CS_DBLCLKS,
			.lpfnWndProc = _WndProc,
			.hInstance = wil::GetModuleInstanceHandle(),
			.hCursor = LoadCursor(nullptr, IDC_ARROW),
			.lpszClassName = CommonSharedConstants::SCALING_WINDOW_CLASS_NAME
		};
		RegisterClassEx(&wcex);

		wcex.lpszClassName = DetachedWindowClass;
		RegisterClassEx(&wcex);

		wcex.lpfnWndProc = _RendererWndProc;
		wcex.lpszClassName = CommonSharedConstants::RENDERER_CHILD_WINDOW_CLASS_NAME;
		RegisterClassEx(&wcex);

		return Ignore();
	}();

	if (const auto& output = _options.detachedOutput) {
		if (!_options.sharedTextureOutput || output->cx < 64 || output->cy < 64 ||
			output->cx > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || output->cy > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
			return ScalingError::ScalingFailedGeneral;
		}
		_windowRect = _rendererRect = { 0, 0, output->cx, output->cy };
		CreateWindowExW(0, DetachedWindowClass, nullptr, 0, 0, 0, 0, 0,
			HWND_MESSAGE, nullptr, wil::GetModuleInstanceHandle(), this);
		if (!Handle()) {
			Logger::Get().Win32Error("Could not create the detached output message window");
			return ScalingError::ScalingFailedGeneral;
		}
		_hwndRenderer = Handle();
		_renderer = std::make_unique<class Renderer>();
		LogRects(_srcTracker.SrcRect(), _rendererRect, _windowRect);
		return _renderer->Initialize(nullptr, _options.overlayOptions);
	}

	const SrcWindowKind srcWindowKind = _srcTracker.WindowKind();
	const bool isWin11 = Win32Helper::GetOSVersion().IsWin11();
	// 不存在非客户区，渲染无需创建在子窗口里
	const bool isAllClient = !isWin11 &&
		(srcWindowKind == SrcWindowKind::NoBorder || srcWindowKind == SrcWindowKind::NoNativeFrame);
	if (_options.IsWindowedMode()) {
		const RECT& srcWindowRect = _srcTracker.WindowRect();

		const POINT windowCenter{
			(srcWindowRect.left + srcWindowRect.right) / 2,
			(srcWindowRect.top + srcWindowRect.bottom) / 2
		};
		HMONITOR hMon = MonitorFromPoint(windowCenter, MONITOR_DEFAULTTONEAREST);

		if (isAllClient) {
			_topBorderThicknessInClient = 0;
			_nonTopBorderThicknessInClient = 0;
		} else {
			GetDpiForMonitor(hMon, MDT_EFFECTIVE_DPI, &_currentDpi, &_currentDpi);

			if (isWin11 && srcWindowKind == SrcWindowKind::NoNativeFrame) {
				// NoNativeFrame 在 Win11 中和 NoTitleBar 一样处理并禁用边框，优点是只需一个辅助窗口
				_topBorderThicknessInClient = 0;
			} else {
				_topBorderThicknessInClient = Win32Helper::GetNativeWindowBorderThickness(_currentDpi);
			}

			if (_srcTracker.WindowKind() == SrcWindowKind::NoBorder) {
				// Win11 中为客户区内的边框预留空间
				assert(isWin11);
				_nonTopBorderThicknessInClient = _topBorderThicknessInClient;
			} else {
				_nonTopBorderThicknessInClient = 0;
			}
		}

		const SIZE srcSize = Win32Helper::GetSizeOfRect(_srcTracker.SrcRect());
		// 填入渲染矩形尺寸
		int windowWidth = 0;
		int windowHeight = 0;
		if (_lastWindowedRendererWidth == 0) {
			if (_options.initialWindowedScaleFactor < 1.0f) {
				// 根据屏幕的工作区尺寸计算
				MONITORINFO mi{ .cbSize = sizeof(mi) };
				if (GetMonitorInfo(hMon, &mi)) {
					const SIZE monitorSize = Win32Helper::GetSizeOfRect(mi.rcWork);
					const float srcAspectRatio = (float)srcSize.cy / srcSize.cx;

					// 放大到显示器的 3/4，且最少放大 1/3 倍
					if ((float)monitorSize.cy / monitorSize.cx > srcAspectRatio) {
						windowWidth = std::max(monitorSize.cx * 3 / 4, srcSize.cx * 4 / 3);
					} else {
						windowHeight = std::max(monitorSize.cy * 3 / 4, srcSize.cy * 4 / 3);
					}
				} else {
					Logger::Get().Win32Error("GetMonitorInfo 失败");
					windowWidth = srcSize.cx;
				}
			} else {
				windowWidth = (LONG)std::lround(srcSize.cx * _options.initialWindowedScaleFactor);
			}
		} else {
			// 恢复上次窗口模式缩放尺寸
			windowWidth = _lastWindowedRendererWidth;
		}

		if (!_CalcWindowedScalingWindowSize(windowWidth, windowHeight, true)) {
			Logger::Get().Error("_CalcWindowedScalingWindowSize 失败");
			return ScalingError::InvalidSourceWindow;
		}

		// 让缩放窗口中心点和源窗口中心点相同
		_windowRect.left = srcWindowRect.left -
			(windowWidth - (srcWindowRect.right - srcWindowRect.left)) / 2;
		_windowRect.top = srcWindowRect.top -
			(windowHeight - (srcWindowRect.bottom - srcWindowRect.top)) / 2;
		_windowRect.right = _windowRect.left + windowWidth;
		_windowRect.bottom = _windowRect.top + windowHeight;

		if (_options.IsStreamingInput()) {
			MONITORINFO monitor{ .cbSize = sizeof(monitor) };
			if (GetMonitorInfoW(hMon, &monitor)) {
				const RECT& work = monitor.rcWork;
				const LONG left = std::clamp(_windowRect.left, work.left, std::max(work.left, work.right - windowWidth));
				const LONG top = std::clamp(_windowRect.top, work.top, std::max(work.top, work.bottom - windowHeight));
				OffsetRect(&_windowRect, left - _windowRect.left, top - _windowRect.top);
			}
		}

		if (Win32Helper::IsWindowHung(_srcTracker.Handle(), _options.sourceStartupTimeoutMs)) {
			Logger::Get().Error("源窗口已挂起");
			return ScalingError::InvalidSourceWindow;
		}

		CreateWindowEx(
			WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP,
			CommonSharedConstants::SCALING_WINDOW_CLASS_NAME,
			_options.IsStreamingInput() ? L"VN Upscaler" : nullptr,
			WS_OVERLAPPED | WS_CAPTION | WS_THICKFRAME,
			_windowRect.left,
			_windowRect.top,
			_windowRect.right - _windowRect.left,
			_windowRect.bottom - _windowRect.top,
			_options.isolatedCapture ? nullptr : hwndSrc,
			NULL,
			wil::GetModuleInstanceHandle(),
			this
		);

		if (!Handle()) {
			Logger::Get().Error("创建缩放窗口失败");
			return ScalingError::ScalingFailedGeneral;
		}

		if (isAllClient) {
			_rendererRect = _windowRect;
			_hwndRenderer = Handle();
		} else {
			_rendererRect = _CalcWindowedRendererRect();

			// 由于边框的存在，渲染应使用子窗口。WS_EX_LAYERED | WS_EX_TRANSPARENT 使鼠标
			// 穿透子窗口，参见 https://learn.microsoft.com/en-us/windows/win32/winmsg/window-features#layered-windows
			_hwndRenderer = CreateWindowEx(
				WS_EX_NOREDIRECTIONBITMAP | WS_EX_NOPARENTNOTIFY |
					(_options.IsStreamingInput() ? 0 : WS_EX_LAYERED | WS_EX_TRANSPARENT),
				CommonSharedConstants::RENDERER_CHILD_WINDOW_CLASS_NAME,
				nullptr,
				WS_CHILD | WS_VISIBLE,
				_nonTopBorderThicknessInClient,
				_topBorderThicknessInClient,
				_rendererRect.right - _rendererRect.left,
				_rendererRect.bottom - _rendererRect.top,
				Handle(),
				NULL,
				wil::GetModuleInstanceHandle(),
				nullptr
			);
			if (!_hwndRenderer) {
				Logger::Get().Win32Error("Could not create the renderer child window");
				return ScalingError::ScalingFailedGeneral;
			}
		}
	} else {
		uint32_t monitorCount;
		ScalingError error = _CalcFullscreenRendererRect(monitorCount);
		if (error != ScalingError::NoError) {
			Logger::Get().Error("_CalcFullscreenRendererRect 失败");
			return error;
		}

		_topBorderThicknessInClient = 0;
		_nonTopBorderThicknessInClient = 0;
		_windowRect = _rendererRect;

		if (Win32Helper::IsWindowHung(_srcTracker.Handle(), _options.sourceStartupTimeoutMs)) {
			Logger::Get().Error("源窗口已挂起");
			return ScalingError::InvalidSourceWindow;
		}

		const bool framedPlayer = _options.IsFramedPlayerWindow();
		const DWORD exStyle = WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP |
			(framedPlayer ? WS_EX_TOOLWINDOW : WS_EX_LAYERED) | (_options.IsAlignedInput() ? WS_EX_TRANSPARENT : 0) |
			(_options.isolatedCapture && _options.IsGameOverlay() ? WS_EX_TOPMOST : 0);
		const DWORD style = framedPlayer ? WS_CAPTION | WS_THICKFRAME : WS_POPUP | (monitorCount == 1 ? WS_MAXIMIZE : 0);
		CreateWindowEx(
			exStyle,
			CommonSharedConstants::SCALING_WINDOW_CLASS_NAME,
			(_options.IsStreamingInput() || _options.IsGameOverlay()) ? L"VN Upscaler" : nullptr,
			style,
			_windowRect.left,
			_windowRect.top,
			_windowRect.right - _windowRect.left,
			_windowRect.bottom - _windowRect.top,
			_options.isolatedCapture ? nullptr : hwndSrc,
			NULL,
			wil::GetModuleInstanceHandle(),
			this
		);

		if (!Handle()) {
			Logger::Get().Win32Error("创建缩放窗口失败");
			return ScalingError::ScalingFailedGeneral;
		}

		_hwndRenderer = Handle();
		if (framedPlayer) {
			SetWindowPos(Handle(), nullptr, 0, 0, 0, 0,
				SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOMOVE | SWP_NOSIZE);
		}
	}

	LogRects(_srcTracker.SrcRect(), _rendererRect, _windowRect);

	if (!_options.IsAllowScalingMaximized()) {
		// 检查源窗口是否是无边框全屏窗口
		if (srcWindowKind == SrcWindowKind::NoNativeFrame && _srcTracker.WindowRect() == _rendererRect) {
			Logger::Get().Info("源窗口已全屏");
			return ScalingError::Maximized;
		}
	}

	_renderer = std::make_unique<class Renderer>();
	ScalingError error = _renderer->Initialize(_hwndRenderer, _options.overlayOptions);
	if (error != ScalingError::NoError) {
		Logger::Get().Error("初始化 Renderer 失败");
		return error;
	}

	_cursorManager = std::make_unique<class CursorManager>();

	if (_options.IsTouchSupportEnabled()) {
		// 应在 Renderer 初始化后调用。推迟到缩放窗口显示后再显示
		_UpdateTouchHoleWindows(true);
	}

	return ScalingError::NoError;
}

void ScalingWindow::Start(HWND hwndSrc, ScalingOptions&& options) noexcept {
	assert(!Handle());

	// 缩放结束后失效
	_options = std::move(options);
	_StartWithCurrentOptions(hwndSrc);
}

void ScalingWindow::_StartWithCurrentOptions(HWND hwndSrc) noexcept {
	// A failing window creation can run WM_DESTROY and release _options.
	// Keep the exact attempt and its callback alive across that reentrancy.
	const auto feedback = _options.feedback;
	const auto showError = _options.showError;
	if (feedback && feedback->Cancelled()) {
		Stop();
		return;
	}
	_options.Prepare();
	const auto error = feedback && !feedback->MatchesSource(hwndSrc) ?
		ScalingError::InvalidSourceWindow : _StartImpl(hwndSrc);
	if (error != ScalingError::NoError) {
		if (feedback) feedback->Failed(error);
		showError(hwndSrc, error);
		// 清理
		Stop();
	}
}

void ScalingWindow::Stop() noexcept {
	// The projected picture must still exist when completing a pending cursor return.
	if (Handle() && _options.IsGameOverlay()) _SetGameOverlayVisible(false);
	else _projectedInput.Cancel();
	Destroy();
	// 为了简化逻辑和确保可靠清理，这里始终调用 CleanAfterSrcRepositioned
	CleanAfterSrcRepositioned();
}

void ScalingWindow::ToggleScaling(bool isWindowedMode) noexcept {
	assert(Handle());

	if (_options.playerView != VnPlayerView::None) {
		const auto requested = isWindowedMode ? VnPlayerView::Window : VnPlayerView::Fullscreen;
		if (requested == _options.playerView) Stop();
		else if (_srcTracker.IsFocused()) _ChangePlayerView(requested);
		return;
	}
	if (_options.IsWindowedMode() == isWindowedMode || !_srcTracker.IsFocused()) {
		Stop();
		return;
	}

	// 源窗口在前台时按快捷键可以切换全屏/窗口模式缩放
	_isSrcRepositioning = true;
	if (_options.IsWindowedMode()) {
		_lastWindowedRendererWidth = _rendererRect.right - _rendererRect.left;
	}
	Destroy();
	_options.IsWindowedMode(isWindowedMode);
	RestartAfterSrcRepositioned();
}

void ScalingWindow::_ChangePlayerView(VnPlayerView view) noexcept {
	if (_isFirstFrame || _alignedStopPending || !_options.isolatedCapture || view == _options.playerView) return;
	_projectedInput.Cancel();
	if (!_options.IsPlayerPointerView()) _lastPlayerProjection = _options.playerView;
	_options.followSourceFullscreen = false;
	_useCompanionWhenItFits = view == VnPlayerView::Native;
	// Both framed views use the same non-activating window style and WGC source.
	// Keep the device, frame pool, current game frame and source lifetime intact.
	std::optional<RECT> bounds;
	VnPlayerView framed = view;
	if (_options.playerView == VnPlayerView::Window && view == VnPlayerView::Native) {
		bounds = _FindCompanionRect();
		framed = VnPlayerView::Companion;
	} else if (_options.playerView == VnPlayerView::Companion && view == VnPlayerView::Window) {
		RECT reading{};
		if (_CalcPlayerProjectionRect(false, framed, reading) == ScalingError::NoError) bounds = reading;
	}
	if (bounds && _renderer->SetPlayerCursorCapture(framed == VnPlayerView::Companion)) {
		_SetGameOverlayVisible(false);
		_EndPlayerDrag();
		_pictureTouch.Clear();
		_projectionPress = 0;
		_playerToolbarPinned = _playerToolbar.IsPinned();
		_playerToolbar.Hide();
		_options.playerView = framed;
		const RECT& at = *bounds;
		if (SetWindowPos(Handle(), nullptr, at.left, at.top, at.right - at.left, at.bottom - at.top,
			SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOCOPYBITS)) {
			if (!_alignedStopPending) {
				SetPropW(Handle(), L"VN.PlayerView", reinterpret_cast<HANDLE>(uintptr_t(framed)));
				_AttachPlayerInput();
				_renderer->MeasurePlayerProcessing(false);
				_playerToolbar.Attach(Handle(), framed, _options.playerAppearance, _playerToolbarPinned,
					(GetWindowStyle(_srcTracker.Handle()) & WS_MINIMIZEBOX) != 0);
				_SetGameOverlayVisible(_CanShowGameOverlay());
			}
			return;
		}
	}
	// Fullscreen and native-input views require different Win32 styles. Change
	// the shared rendering flags only after the running backend has stopped.
	_playerViewAfterRestart = view;
	_DelayedStop(false, true);
}

void ScalingWindow::SwitchToolbarState() noexcept {
	if (_renderer && !_options.isolatedCapture && !_options.IsStreamingInput() && !_options.IsAlignedInput()) {
		_renderer->SwitchToolbarState();
	}
}

void ScalingWindow::SetPlayerAppearance(VnPlayerAppearance appearance) noexcept {
	if (_options.playerView == VnPlayerView::None) return;
	_options.playerAppearance = appearance;
	_playerToolbar.SetAppearance(appearance);
}

void ScalingWindow::TakeScreenshot() noexcept {
	if (_renderer && !_isFirstFrame) _renderer->TakeScreenshot();
}

void ScalingWindow::CaptureSourceSnapshot(CaptureSnapshotCallback callback) noexcept {
	if (!_renderer || _isFirstFrame) {
		callback(nullptr);
		return;
	}
	_renderer->CaptureSourceSnapshot(std::move(callback));
}

void ScalingWindow::ToggleComparison(ComparisonViewCallback callback) noexcept {
	if (!_renderer || _isFirstFrame) {
		callback(ComparisonView::Unavailable);
		return;
	}
	_renderer->ToggleComparison(std::move(callback));
}

void ScalingWindow::Render() noexcept {
	if (_alignedStopPending) {
		return;
	}
	bool isSrcRepositioning = false;
	bool srcFocusedChanged = false;
	if (!_UpdateSrcState(isSrcRepositioning, srcFocusedChanged)) {
		Logger::Get().Info("源窗口状态改变");
		_DelayedStop(false, isSrcRepositioning);
		return;
	}

	if (_options.IsGameOverlay()) {
		const bool visible = _CanShowGameOverlay();
		if (_options.isolatedCapture && srcFocusedChanged) {
			Logger::Get().Info(fmt::format("Game focus changed: focused={}, viewport={}, enabled={}",
				_srcTracker.IsFocused(), _srcTracker.ViewportInputReady(), bool(IsWindowEnabled(_srcTracker.Handle()))));
		}
		if (!visible && srcFocusedChanged && _options.IsStreamingInput()) {
			_streamingInput.Cancel(_hwndRenderer);
		}
		if (!_isFirstFrame) {
			_SetGameOverlayVisible(visible);
			if (!visible) return;
		} else if (!visible && !_options.isolatedCapture) {
			return;
		}
	}

	if (_options.detachedOutput) {
		if (_isFirstFrame && _renderer->Render()) {
			_isFirstFrame = false;
			if (_options.feedback) _options.feedback->DetachedReady();
		}
		return;
	}

	if (srcFocusedChanged) {
		if (_options.IsStreamingInput() && !_srcTracker.IsFocused()) {
			_streamingInput.Cancel(_hwndRenderer);
		}
		_UpdateFocusStateAsync();
	}

	// 虽然可以在第一帧渲染完成后再隐藏系统光标，但某些设备上显示窗口时光标状态会变成忙，
	// 提前隐藏光标可以提高观感。缩放窗口显示后再隐藏光标还可能造成光标闪烁两次，第一次是
	// 创建 D3D 设备后（可能是 OS bug），第二次是我们隐藏系统光标。
	_cursorManager->Update();

	if (_renderer->Render(false, _shouldWaitForGpu || _isFirstFrame) && _isFirstFrame) {
		_isFirstFrame = false;
		// 第一帧渲染完成后显示缩放窗口
		_Show();
	}
}

void ScalingWindow::RestartAfterSrcRepositioned() noexcept {
	if (!_srcTracker.MatchesWindowThread()) {
		CleanAfterSrcRepositioned();
		return;
	}
	if (auto view = std::exchange(_playerViewAfterRestart, std::nullopt)) {
		_options.playerView = *view;
		_options.IsAlignedInput(*view == VnPlayerView::Native);
	}
	_StartWithCurrentOptions(_srcTracker.Handle());
}

void ScalingWindow::CleanAfterSrcRepositioned() noexcept {
	if (_options.feedback) _options.feedback->Finished();
	if (_options.save) {
		_options = {};
	}
	_lastWindowedRendererWidth = 0;
	_lastPlayerProjection = VnPlayerView::Window;
	_playerViewAfterRestart.reset();
	_useCompanionWhenItFits = false;
	_playerToolbarPinned = false;
	_playerWindowPlacement.reset();
	_isSrcRepositioning = false;
}

bool ScalingWindow::_RouteStreamingInput(HWND hwndPreview, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
	if (!_options.IsStreamingInput() || !_renderer || _isFirstFrame) {
		return false;
	}

	if (msg == WM_CANCELMODE) {
		_streamingInput.Cancel(hwndPreview);
		return false;
	}

	if (msg == WM_CAPTURECHANGED) {
		_streamingInput.CancelIfDragging(hwndPreview);
		return false;
	}

	if (hwndPreview != _hwndRenderer && msg != WM_MOUSEWHEEL && msg != WM_MOUSEHWHEEL) {
		return false;
	}

	if (_isResizingOrMoving || !_srcTracker.IsFocused() || !_srcTracker.ViewportInputReady()) {
		_streamingInput.Cancel(_hwndRenderer);
		return false;
	}

	return _streamingInput.HandleMessage(hwndPreview, _srcTracker.Handle(),
		_renderer->DestRect(), _renderer->SrcRect(), msg, wParam, lParam);
}

LRESULT CALLBACK ScalingWindow::_StreamingWheelHook(int action, WPARAM message, LPARAM parameters) noexcept {
	if (action != HC_ACTION || (message != WM_MOUSEWHEEL && message != WM_MOUSEHWHEEL)) {
		return CallNextHookEx(nullptr, action, message, parameters);
	}

	ScalingWindow& window = Get();
	if (!window._renderer || window._isFirstFrame || window._isResizingOrMoving || !window._srcTracker.ViewportInputReady() ||
		GetForegroundWindow() != window._srcTracker.Handle()) {
		return CallNextHookEx(nullptr, action, message, parameters);
	}

	const auto& input = *reinterpret_cast<const MSLLHOOKSTRUCT*>(parameters);
	const RECT& renderer = window.RendererRect();
	if (!PtInRect(&renderer, input.pt) ||
		input.pt.x < std::numeric_limits<SHORT>::min() || input.pt.x > std::numeric_limits<SHORT>::max() ||
		input.pt.y < std::numeric_limits<SHORT>::min() || input.pt.y > std::numeric_limits<SHORT>::max()) {
		return CallNextHookEx(nullptr, action, message, parameters);
	}

	const HWND hit = WindowFromPoint(input.pt);
	if (hit != window._hwndRenderer && hit != window.Handle()) {
		return CallNextHookEx(nullptr, action, message, parameters);
	}

	WPARAM modifiers = 0;
	if (GetAsyncKeyState(VK_SHIFT) < 0) {
		modifiers |= MK_SHIFT;
	}
	if (GetAsyncKeyState(VK_CONTROL) < 0) {
		modifiers |= MK_CONTROL;
	}
	const WPARAM wheel = MAKEWPARAM(LOWORD(modifiers), HIWORD(input.mouseData));
	if (PostMessageW(window._hwndRenderer, UINT(message), wheel, MAKELPARAM(input.pt.x, input.pt.y))) {
		return 1;
	}
	return CallNextHookEx(nullptr, action, message, parameters);
}

LRESULT ScalingWindow::_MessageHandler(UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
	if (_options.detachedOutput) {
		if (msg == CommonSharedConstants::WM_FRONTEND_RENDER && _renderer) {
			Render();
			return 0;
		}
		if (msg == WM_DESTROY) {
			++_runId;
			_renderer.reset();
			_hwndRenderer = nullptr;
			if (!_isSrcRepositioning) {
				CleanAfterSrcRepositioned();
			}
		}
		return base_type::_MessageHandler(msg, wParam, lParam);
	}
	if (_RouteStreamingInput(Handle(), msg, wParam, lParam)) {
		return msg >= WM_XBUTTONDOWN && msg <= WM_XBUTTONDBLCLK;
	}
	if (_options.IsPlayerProjection()) {
		if (msg == VnProjectedInput::WakeMessage) { _projectedInput.Wake(); return 0; }
		if (msg == VnPlayerToolbar::HoverMessage) {
			POINT point{};
			if (GetPhysicalCursorPos(&point)) _RevealPlayerToolbarForHover(point);
			return 0;
		}
		if (msg == WM_TIMER && wParam == VnProjectedInput::TimerId) { _projectedInput.WindowTimer(); return 0; }
		if (msg == WM_TIMER && wParam == VnProjectedInput::HoverTimerId) { _projectedInput.Hover(); return 0; }
		if (!IsMovingPlayerWindow() && _projectedInput.Available() && ((msg >= WM_POINTERUPDATE && msg <= WM_POINTERHWHEEL) ||
			msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) && _HandleProjectedMouse(msg,wParam,lParam)) return 0;
		if (_pictureTouch.IsPromotedMouse(msg)) return 0;
		if (msg >= WM_POINTERUPDATE && msg <= WM_POINTERHWHEEL) {
			if (const auto reply = HandlePlayerPointer(Handle(), msg, wParam)) return *reply;
		}
		if (_playerDrag) {
			if (msg == WM_CANCELMODE || (msg == WM_CAPTURECHANGED && !_playerDrag->pointer)) _EndPlayerDrag();
			else if (_HandlePlayerDragInput(msg, wParam)) return 0;
		}
		if (msg == WM_SETCURSOR && _options.playerView == VnPlayerView::Window) {
			POINT cursor{};
			if (GetCursorPos(&cursor)) {
				const int hit = _playerDrag ? _playerDrag->handle : PlayerResizeHit(cursor, _windowRect, _currentDpi);
				LPCWSTR shape = nullptr;
				switch (hit) {
				case HTCAPTION: shape = IDC_SIZEALL; break;
				case HTLEFT: case HTRIGHT: shape = IDC_SIZEWE; break;
				case HTTOP: case HTBOTTOM: shape = IDC_SIZENS; break;
				case HTTOPLEFT: case HTBOTTOMRIGHT: shape = IDC_SIZENWSE; break;
				case HTTOPRIGHT: case HTBOTTOMLEFT: shape = IDC_SIZENESW; break;
				}
				if (shape) { SetCursor(LoadCursorW(nullptr, shape)); return TRUE; }
			}
		}
		if (msg == WM_CAPTURECHANGED || msg == WM_CANCELMODE) _projectionPress = 0;
		if (msg == WM_SETCURSOR && LOWORD(lParam) == HTCLIENT && _projectedInput.ApplyGameCursor(Handle())) return TRUE;
		if (msg == WM_CANCELMODE) {
			if (_edgePress) _projectedInput.DiscardPress(_edgePress->pointer);
			_edgePress.reset();
			_pictureTouch.Clear();
		}
		if (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) {
			if (_isFirstFrame || !_renderer || !_CanShowGameOverlay()) return 0;
			const RECT& picture = _renderer->DestRect();
			POINT point{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
			switch (msg) {
			case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
			case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK:
			case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK:
				_projectionPress = 0;
				if (!ClientToScreen(Handle(), &point) || !PtInRect(&picture, point)) break;
				_projectionPressOrigin = point;
				if ((msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) && _playerToolbar.RevealAt(point, picture)) break;
				if (msg == WM_LBUTTONDOWN && _options.playerView == VnPlayerView::Window) {
					const int edge = PlayerResizeHit(point, _windowRect, _currentDpi);
					if (edge >= HTLEFT && edge <= HTBOTTOMRIGHT) { _BeginPlayerDrag(edge); break; }
				}
				_projectionPress = msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK ? WM_LBUTTONUP :
					msg == WM_RBUTTONDOWN || msg == WM_RBUTTONDBLCLK ? WM_RBUTTONUP : WM_MBUTTONUP;
				break;
			case WM_MOUSEMOVE: {
				const bool hasPosition = ClientToScreen(Handle(), &point) != FALSE;
				if (_projectionPress && (!hasPosition || MovedBeyondTap(_projectionPressOrigin, point, _currentDpi, false))) {
					_projectionPress = 0;
				}
				if (hasPosition && !(wParam & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2)))
					_RevealPlayerToolbarForHover(point);
				break;
			}
			case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP:
				if (std::exchange(_projectionPress, 0u) == msg &&
					ClientToScreen(Handle(), &point) && PtInRect(&picture, point) &&
					!MovedBeyondTap(_projectionPressOrigin, point, _currentDpi, false)) {
					_UsePlayerPicture(picture);
				}
				break;
			}
			return 0;
		}
	}

	if (_renderer) {
		_renderer->MessageHandler(msg, wParam, lParam);
	}

	switch (msg) {
	case WM_TIMER:
		if (wParam == TouchActionTimer) {
			KillTimer(Handle(), TouchActionTimer);
			const auto action = std::exchange(_pendingTouchAction, std::nullopt);
			if (action && IsWindowVisible(Handle()) && _CanShowGameOverlay())
				SendMessageW(Handle(), VnPlayerToolbar::CommandMessage, WORD(*action), 0);
			return 0;
		}
		if (wParam == PlayerDragTimer) {
			if (_playerDrag && (_playerDrag->globalButtonReadable || std::exchange(_playerDrag->motionPending, false))) {
				const bool released = _playerDrag->globalButtonReadable && GetAsyncKeyState(VK_LBUTTON) >= 0;
				// A non-activating window can miss capture outside its bounds. Poll
				// as a fallback while held, but never follow the mouse after release.
				if (released && _playerDrag->handle == HTCAPTION) _EndPlayerDrag();
				else _UpdatePlayerDrag(released);
			}
			return 0;
		}
		if (wParam == VnPlayerToolbar::TimerId && _renderer && !_isFirstFrame) {
			bool gameHasCapture = false;
			const bool available = IsWindowVisible(Handle()) && !_alignedStopPending && _CanShowGameOverlay(&gameHasCapture);
			const bool lockedPointer = _projectedInput.UpdateGamePointerLock();
			const auto& picture = _renderer->DestRect();
			_playerToolbar.Update(picture, available && !gameHasCapture && !lockedPointer,
				_playerDrag.has_value() || _projectedInput.BlocksToolbarHover(), _projectedInput.DisplayPosition());
			if (_playerToolbar.VisibleWindow()) {
				_playerToolbar.UpdateStats(_renderer->PlayerFps(), Win32Helper::GetSizeOfRect(_renderer->SrcRect()),
					Win32Helper::GetSizeOfRect(picture), _renderer->PlayerProcessingUs());
			}
			return 0;
		}
		break;
	case VnPlayerToolbar::DragInputMessage:
		return _HandlePlayerDragInput(UINT(wParam), WPARAM(lParam));
	case VnPlayerToolbar::GripPointerMessage:
		_HandleGripPointer(LOWORD(wParam), UINT32(lParam), HIWORD(wParam) != 0);
		return 0;
	case VnPlayerToolbar::TouchCommandMessage:
		// Windows can deliver a compatibility mouse click just after touch-up.
		// Keep its original hit surface alive while that input drains. Hiding it
		// inside POINTERUP would send the click to a different window underneath.
		if (!wParam) {
			if (_pendingTouchAction) {
				KillTimer(Handle(), TouchActionTimer);
				_pendingTouchAction.reset();
			}
		} else if (_options.isolatedCapture && _srcTracker.IsFocused() && !_alignedStopPending &&
			SetTimer(Handle(), TouchActionTimer, 125, nullptr)) _pendingTouchAction = VnToolbarAction(wParam);
		return 0;
	case VnPlayerToolbar::CommandMessage:
		if (!_options.isolatedCapture || !_srcTracker.IsFocused() || _isFirstFrame || _alignedStopPending) return 0;
		switch (VnToolbarAction(wParam)) {
		case VnToolbarAction::ToggleFullscreen:
			_ChangePlayerView(_options.playerView == VnPlayerView::Fullscreen ? VnPlayerView::Window : VnPlayerView::Fullscreen);
			break;
		case VnToolbarAction::NativeInputFallback:
			_ChangePlayerView(_options.IsPlayerPointerView() ? _lastPlayerProjection : VnPlayerView::Native);
			break;
		case VnToolbarAction::Performance:
			_playerToolbar.TogglePerformance(_renderer->DestRect());
			_renderer->MeasurePlayerProcessing(_playerToolbar.PerformanceVisible());
			break;
		case VnToolbarAction::Screenshot:
			TakeScreenshot();
			break;
		case VnToolbarAction::Minimize: {
			const HWND source = _srcTracker.Handle();
			if (_srcTracker.MatchesWindowThread() && (GetWindowStyle(source) & WS_MINIMIZEBOX) &&
				!PostMessageW(source, WM_SYSCOMMAND, SC_MINIMIZE, 0)) {
				ShowWindowAsync(source, SW_SHOWMINIMIZED);
			}
			break;
		}
		case VnToolbarAction::Stop: _DelayedStop(); break;
		case VnToolbarAction::Move: _BeginPlayerDrag(HTCAPTION); break;
		}
		return 0;
	case WM_CREATE:
	{
		if (_options.feedback) _options.feedback->Bind(Handle());
		// 源窗口的输入已被附加到了缩放窗口上，这是所有者窗口的默认行为，但我们不需要
		// 见 https://devblogs.microsoft.com/oldnewthing/20130412-00/?p=4683
		if (!_options.isolatedCapture) AttachThreadInput(
			GetCurrentThreadId(),
			GetWindowThreadProcessId(_srcTracker.Handle(), nullptr),
			FALSE
		);

		// 防止缩放 UWP 窗口时无法遮挡任务栏
		// https://github.com/dechamps/WindowInvestigator/issues/3
		if (!_options.IsAlignedInput() && !_options.IsFramedPlayerWindow()) {
			SetProp(Handle(), L"TreatAsDesktopFullscreen", (HANDLE)TRUE);
		}

		_currentDpi = GetDpiForWindow(Handle());

		// 设置窗口不透明。不完全透明时可关闭 DirectFlip
		if (_options.IsFramedPlayerWindow()) {
			const DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_ROUND;
			DwmSetWindowAttribute(Handle(), DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
			const MARGINS margins{ 1, 1, 1, 1 };
			DwmExtendFrameIntoClientArea(Handle(), &margins);
		} else if (!SetLayeredWindowAttributes(Handle(), 0, 255, LWA_ALPHA)) {
			Logger::Get().Win32Error("SetLayeredWindowAttributes 失败");
		}

		if (_options.IsWindowedMode()) {
			BOOL value = TRUE;
			DwmSetWindowAttribute(Handle(), DWMWA_TRANSITIONS_FORCEDISABLED, &value, sizeof(value));

			if (_IsBorderless()) {
				// 保留窗口阴影
				MARGINS margins{ 1,1,1,1 };
				DwmExtendFrameIntoClientArea(Handle(), &margins);
			}

			if (_srcTracker.WindowKind() == SrcWindowKind::NoNativeFrame && Win32Helper::GetOSVersion().IsWin11()) {
				// Win11 中禁用边框和圆角以模仿 NoNativeFrame 的样式
				COLORREF color = DWMWA_COLOR_NONE;
				DwmSetWindowAttribute(Handle(), DWMWA_BORDER_COLOR, &color, sizeof(color));

				DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_DONOTROUND;
				DwmSetWindowAttribute(Handle(), DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
			}

			_UpdateFrameMargins();

			// 创建用于在窗口外调整尺寸的辅助窗口
			_CreateBorderHelperWindows();
		}

		// 提高时钟精度，默认为 15.6ms。缩放结束时还原
		if (!_options.isolatedCapture) timeBeginPeriod(1);
		break;
	}
	case CommonSharedConstants::WM_FRONTEND_RENDER:
	{
		// 调整窗口大小时会进入 OS 的内部循环，我们的消息循环没有机会调用 Render。幸运的是
		// 内部循环会正常分发消息，因此有必要在窗口过程中执行渲染以避免调整大小时渲染暂停。
		if (!_renderer) {
			return 0;
		}
		
		// 删除消息队列中的其他 WM_FRONTEND_RENDER 以避免重复渲染
		{
			MSG msg1;
			while (PeekMessage(&msg1, Handle(), CommonSharedConstants::WM_FRONTEND_RENDER,
				CommonSharedConstants::WM_FRONTEND_RENDER, PM_REMOVE)
			) {
				// 不做处理
			}
		}

		Render();
		return 0;
	}
	case WM_ENTERSIZEMOVE:
	{
		_isResizingOrMoving = true;
		if (!_isPreparingForResizing) {
			_cursorManager->OnStartMove();
		}

		if (_options.IsTouchSupportEnabled()) {
			_UpdateTouchProps(_srcTracker.SrcRect());
		}

		// 广播用户开始调整缩放窗口大小或移动缩放窗口
		PostMessage(HWND_BROADCAST, WM_MAGPIE_SCALINGCHANGED, 3, (LPARAM)Handle());
		return 0;
	}
	case WM_EXITSIZEMOVE:
	{
		_isResizingOrMoving = false;
		_renderer->OnEndResize();
		_cursorManager->OnEndResizeMove();

		if (!_options.preserveSourcePlacement && !_srcTracker.MoveOnEndResizeMove()) {
			Logger::Get().Error("SrcTracker::MoveOnEndResizeMove 失败");
			_DelayedStop();
			return 0;
		}

		_cursorManager->OnSrcRectChanged();

		if (_options.IsTouchSupportEnabled()) {
			_UpdateTouchProps(_srcTracker.SrcRect());
		}

		// 广播缩放窗口位置或大小改变
		PostMessage(HWND_BROADCAST, WM_MAGPIE_SCALINGCHANGED, 2, (LPARAM)Handle());
		return 0;
	}
	case WM_GETDPISCALEDSIZE:
	{
		// DPI 改变时保持渲染尺寸保持不变
		const uint32_t newDpi = (uint32_t)wParam;
		SIZE& newSize = *(SIZE*)lParam;

		// A drag already proposes the physical pixel size of this picture.
		if (_options.playerView == VnPlayerView::Window) return TRUE;
		if (_options.IsWindowedMode()) {
			// 边框宽度变化会导致窗口尺寸变化
			int width = _rendererRect.right - _rendererRect.left;
			int height = 0;
			if (_CalcWindowedScalingWindowSize(width, height, true, newDpi)) {
				newSize = SIZE{ width, height };
			} else {
				Logger::Get().Error("_CalcWindowedScalingWindowSize 失败");
				_DelayedStop();
			}
		} else {
			newSize = _AdjustFullscreenWindowSize(
				Win32Helper::GetSizeOfRect(_windowRect), newDpi);
		}
		
		return TRUE;
	}
	case WM_SETTINGCHANGE:
		if (wParam != SPI_SETWORKAREA || !_options.IsGameOverlay()) break;
		[[fallthrough]];
	case WM_DISPLAYCHANGE:
	{
		if (_renderer && (_options.IsGameOverlay() ||
			(!_isFirstFrame && !_options.IsWindowedMode() && _options.HasPreferredOutputDisplay()))) {
			_DelayedStop(false, true);
		}
		break;
	}
	case WM_DPICHANGED:
	{
		_currentDpi = HIWORD(wParam);
		// Windowed output keeps its physical size and position across a DPI change.
		if (_options.playerView == VnPlayerView::Window) return 0;
		if (_options.IsGameOverlay()) {
			// The suggested rect scales this overlay independently of its source.
			if (_renderer) {
				_DelayedStop(false, true);
			}
			return 0;
		}

		RECT* newRect = (RECT*)lParam;
		SetWindowPos(
			Handle(),
			NULL,
			newRect->left,
			newRect->top,
			newRect->right - newRect->left,
			newRect->bottom - newRect->top,
			SWP_NOZORDER | SWP_NOACTIVATE
		);

		return 0;
	}
	case WM_NCHITTEST:
	{
		if (_directFullscreenInput) return HTTRANSPARENT;
		if (_options.IsPlayerProjection()) return HTCLIENT;
		if (_options.IsAlignedInput()) {
			return HTTRANSPARENT;
		}
		if (!_options.IsWindowedMode()) {
			break;
		}

		// 鼠标在叠加层工具栏上时可以拖动缩放窗口
		if (_renderer->IsCursorOnOverlayCaptionArea()) {
			return HTCAPTION;
		}

		const int16_t srcHitTest = _cursorManager->SrcHitTest();
		if (srcHitTest != HTNOWHERE) {
			return srcHitTest;
		}

		break;
	}
	case WM_LBUTTONDOWN:
	case WM_RBUTTONDOWN:
	case WM_NCLBUTTONDOWN:
	case WM_NCRBUTTONDOWN:
	{
		if (_options.IsAlignedInput()) {
			return 0;
		}
		// 在以下情况下会收到光标消息:
		// 1、未捕获光标且缩放后的位置未被遮挡而缩放前的位置被遮挡
		// 2、光标位于叠加层或黑边上
		// 这时鼠标点击将激活源窗口
		const HWND hwndForground = GetForegroundWindow();
		if (hwndForground != _srcTracker.Handle()) {
			if (!_srcTracker.SetFocus()) {
				// 设置前台窗口失败，可能是因为前台窗口是开始菜单
				if (WindowHelper::IsStartMenu(hwndForground)) {
					using namespace std::chrono;

					// 限制触发频率
					static steady_clock::time_point prevTimePoint{};
					auto now = steady_clock::now();
					if (duration_cast<milliseconds>(now - prevTimePoint).count() >= 1000) {
						prevTimePoint = now;

						// 模拟按键关闭开始菜单
						INPUT inputs[]{
							INPUT{
								.type = INPUT_KEYBOARD,
								.ki = KEYBDINPUT{
									.wVk = VK_LWIN
								}
							},
							INPUT{
								.type = INPUT_KEYBOARD,
								.ki = KEYBDINPUT{
									.wVk = VK_LWIN,
									.dwFlags = KEYEVENTF_KEYUP
								}
							}
						};
						SendInput((UINT)std::size(inputs), inputs, sizeof(INPUT));

						// 等待系统处理
						Sleep(1);
					}

					_srcTracker.SetFocus();
				}
			}
		}

		if (msg == WM_NCLBUTTONDOWN &&
			(wParam == HTCAPTION || (wParam >= HTSIZEFIRST && wParam <= HTSIZELAST)))
		{
			if (Win32Helper::IsWindowHung(_srcTracker.Handle())) {
				Logger::Get().Error("源窗口已挂起");
				_DelayedStop(true);
				// 阻止拖拽和调整大小
				return 0;
			}
		}

		break;
	}
	case WM_NCACTIVATE:
	{
		wParam = _srcTracker.IsFocused();
		break;
	}
	case WM_MOUSEACTIVATE:
	{
		if (_options.IsAlignedInput()) {
			return MA_NOACTIVATEANDEAT;
		}
		// 使得点击缩放窗口后关闭开始菜单能激活源窗口
		return MA_NOACTIVATE;
	}
	// 调整大小时消息的顺序以及我们的处理如下:
	// 
	// WM_SIZING: 在用户调整尺寸时确保等比例以及限制最小和最大尺寸。
	// ↓
	// WM_WINDOWPOSCHANGING: 也要确保等比例，因为被第三方程序使用 SetWindowPos 修改
	// 尺寸时不会收到 WM_SIZING。如果第三方程序指定了 SWP_NOSENDCHANGING 标志我们
	// 不会收到 WM_WINDOWPOSCHANGING。
	// ↓
	// WM_NCCALCSIZE: 更新数据和渲染器矩形，这使得调整大小的过程中不会出现闪烁。如果需
	// 要，在这里移除原生标题栏。
	// ↓
	// WM_WINDOWPOSCHANGED: 收尾工作，如更新辅助窗口位置、广播消息等。也要更新数据和渲
	// 染器矩形，因为移动时不会收到 WM_NCCALCSIZE。
	case WM_SIZING:
	{
		if (!_options.IsWindowedMode()) {
			return TRUE;
		}

		RECT& windowRect = *(RECT*)lParam;

		int windowWidth;
		int windowHeight;
		if (wParam == WMSZ_TOP || wParam == WMSZ_BOTTOM) {
			// 上下两边上调整尺寸时宽度随高度变化
			windowWidth = 0;
			windowHeight = windowRect.bottom - windowRect.top;
		} else {
			// 其他边上调整尺寸时使用高度随宽度变化
			windowWidth = windowRect.right - windowRect.left;
			windowHeight = 0;
		}

		if (!_CalcWindowedScalingWindowSize(windowWidth, windowHeight, false)) {
			Logger::Get().Error("_CalcWindowedScalingWindowSize 失败");
			_DelayedStop();
			return TRUE;
		}

		if (wParam == WMSZ_LEFT || wParam == WMSZ_TOPLEFT || wParam == WMSZ_BOTTOMLEFT) {
			windowRect.left = windowRect.right - windowWidth;
		} else {
			windowRect.right = windowRect.left + windowWidth;
		}

		if (wParam == WMSZ_TOP || wParam == WMSZ_TOPLEFT || wParam == WMSZ_TOPRIGHT) {
			windowRect.top = windowRect.bottom - windowHeight;
		} else {
			windowRect.bottom = windowRect.top + windowHeight;
		}

		return TRUE;
	}
	case WM_WINDOWPOSCHANGING:
	{
		WINDOWPOS& windowPos = *(WINDOWPOS*)lParam;

		// 阻止 OS 修改置顶状态。当源窗口中途置顶/取消置顶时，OS 会试图修改缩放窗口的置顶
		// 状态，这不是我们想要的。
		if (!(windowPos.flags & SWP_NOZORDER) && !_options.IsDebugMode() && !_options.IsGameOverlay()) {
			if (_CalcTopmostState()) {
				if (windowPos.hwndInsertAfter != HWND_TOP) {
					windowPos.hwndInsertAfter = HWND_TOPMOST;
				}
			} else if (windowPos.hwndInsertAfter == HWND_TOPMOST) {
				windowPos.hwndInsertAfter = HWND_NOTOPMOST;
			}
		}

		// 如果全屏模式缩放包含 WS_MAXIMIZE 样式，创建窗口时将收到 WM_WINDOWPOSCHANGING，
		// 应该忽略。
		if (!_renderer || (windowPos.flags & (SWP_NOSIZE | SWP_NOMOVE)) == (SWP_NOSIZE | SWP_NOMOVE)) {
			return 0;
		}

		if (!(windowPos.flags & SWP_NOSIZE)) {
			if (_options.IsWindowedMode()) {
				// 用户调整尺寸时 WM_SIZING 已经确保等比例
				if (!_isResizingOrMoving) {
					// cx 不为 0 时使用 cx 计算，否则使用 cy 计算
					if (windowPos.cx == 0) {
						if (windowPos.cy == 0) {
							// cx 和 cy 都为 0 则使用最小尺寸
							windowPos.cx = 1;
						}
					} else {
						windowPos.cy = 0;
					}

					if (!_CalcWindowedScalingWindowSize(windowPos.cx, windowPos.cy, false)) {
						Logger::Get().Error("_CalcWindowedScalingWindowSize 失败");
						_DelayedStop();
						return 0;
					}
				}
			} else {
				SIZE newSize = _AdjustFullscreenWindowSize({ windowPos.cx, windowPos.cy });
				windowPos.cx = newSize.cx;
				windowPos.cy = newSize.cy;
			}
		}
		
		if (_GuardPlayerSource() && IsWindowVisible(Handle()) &&
			_projectedInput.GetSourceAppearance() != SourceAppearanceState::Concealed) {
			const LONG left = windowPos.flags & SWP_NOMOVE ? _windowRect.left : windowPos.x;
			const LONG top = windowPos.flags & SWP_NOMOVE ? _windowRect.top : windowPos.y;
			const SIZE size = windowPos.flags & SWP_NOSIZE ? Win32Helper::GetSizeOfRect(_windowRect) :
				SIZE{windowPos.cx, windowPos.cy};
			const RECT proposed{left, top, left + size.cx, top + size.cy};
			const auto covered = CoverPlayerSource(proposed, _srcTracker.WindowFrameRect(), _currentDpi);
			if (!covered) {
				windowPos.flags |= SWP_NOMOVE | SWP_NOSIZE;
				return 0;
			}
			if (covered->left != left || covered->top != top) {
				windowPos.flags &= ~SWP_NOMOVE;
				windowPos.x = covered->left;
				windowPos.y = covered->top;
			}
		}

		// 在这里更新窗口矩形和渲染器矩形可以减少闪烁，和 WM_NCCALCSIZE 的目的类似。
		// 由于 WM_WINDOWPOSCHANGING 消息是可选的，仍应在 WM_WINDOWPOSCHANGED 中
		// 执行相同的操作。
		_UpdateWindowRectFromWindowPos(windowPos);
		_UpdateRendererRect();

		return 0;
	}
	case WM_NCCALCSIZE:
	{
		// 如果全屏模式缩放包含 WS_MAXIMIZE 样式，创建窗口时将收到 WM_NCCALCSIZE，
		// 应该忽略。
		if (!_renderer || !wParam) {
			return 0;
		}

		NCCALCSIZE_PARAMS& params = *(NCCALCSIZE_PARAMS*)lParam;
		// 此时第一个成员是新窗口矩形
		_windowRect = params.rgrc[0];

		if (_options.IsWindowedMode()) {
			_UpdateFrameMargins();

			if (!_IsBorderless()) {
				// 应用默认边框
				LRESULT ret = DefWindowProc(Handle(), WM_NCCALCSIZE, wParam, lParam);
				if (ret != 0) {
					return ret;
				}

				// 重新应用原始上边框，因此我们完全移除了默认边框中的上边框和标题栏，但保留了其他方向的边框
				params.rgrc[0].top = _windowRect.top;
			}
		}

		// WM_NCCALCSIZE 内更新渲染器尺寸可以避免闪烁
		_UpdateRendererRect();
		return 0;
	}
	case WM_WINDOWPOSCHANGED:
	{
		const WINDOWPOS& windowPos = *(WINDOWPOS*)lParam;

		if (_options.IsWindowedMode()) {
			// WS_EX_NOACTIVATE 和处理 WM_MOUSEACTIVATE 仍然无法完全阻止缩放窗口接收
			// 焦点。进行下面的操作：调整缩放窗口尺寸，打开开始菜单然后关闭，缩放窗口便
			// 得到焦点了。这应该是 OS 的 bug，下面的代码用于规避它。
			if (!(windowPos.flags & SWP_NOACTIVATE)) {
				_srcTracker.SetFocus();
			}
		}

		if ((windowPos.flags & (SWP_NOSIZE | SWP_NOMOVE)) == (SWP_NOSIZE | SWP_NOMOVE)) {
			return 0;
		}

		// 下面的代码用于防止在缩放窗口调整大小或移动中途源窗口挂起时我们卡在 DefWindowProc
		// 里。但它有个问题是要等待源窗口响应消息，因为有的窗口响应速度很慢，我们一直避免同步
		// 等待。目前我把它禁用了，希望能找到更好的解决方案。因为缩放窗口调整大小或移动的过程
		// 中不会捕获光标，因此即使触发了也不会造成严重后果。
		// if (_isResizingOrMoving && Win32Helper::IsWindowHung(_srcTracker.Handle())) {
		//     Logger::Get().Error("源窗口已挂起");
		//     _DelayedStop(true);
		// }

		// 更新窗口矩形和渲染器矩形，因为 WM_NCCALCSIZE 和 WM_WINDOWPOSCHANGING 都是可选的
		_UpdateWindowRectFromWindowPos(windowPos);
		_UpdateRendererRect();
		if (_renderer) _playerToolbar.Reposition(_renderer->DestRect());

		_RepostionBorderHelperWindows();

		if (_options.IsTouchSupportEnabled()) {
			_UpdateTouchHoleWindows(false);
		}

		// 即使不广播也更新窗口属性，第三方程序如果需要可以定期检索
		_UpdateWindowProps();

		// Interactive movement publishes coordinates immediately and broadcasts once on release.
		if (!_isResizingOrMoving && !_srcTracker.IsMoving() && !IsMovingPlayerWindow()) {
			// 广播缩放窗口位置或大小改变
			PostMessage(HWND_BROADCAST, WM_MAGPIE_SCALINGCHANGED, 2, (LPARAM)Handle());
		}

		// 不调用 DefWindowProc，因此不会收到 WM_SIZE 和 WM_MOVE
		return 0;
	}
	case WM_SYSCOMMAND:
	{
		// 使用 WM_SYSCOMMAND 区分接下来的 WM_ENTERSIZEMOVE 是调整大小还是移动
		_isPreparingForResizing = (wParam & 0xFFF0) == SC_SIZE;
		if (_isPreparingForResizing) {
			_srcTracker.SetFocus();
		}
		break;
	}
	case WM_DESTROY:
	{
		if (_options.feedback) _options.feedback->Bind(nullptr);
		// Match WM_CREATE before session cleanup resets the options.
		if (!_options.isolatedCapture) timeEndPeriod(1);
		KillTimer(Handle(), TouchActionTimer);
		_pendingTouchAction.reset();
		_sourceAppearanceDeadline = 0;
		_EndPlayerDrag();
		Logger::Get().Info("缩放结束");
		_playerToolbarPinned = _playerToolbar.IsPinned();
		_playerToolbar.Detach();
		_projectedInput.Detach();
		RemovePropW(Handle(),L"VN.ProjectedInput");
		_gameFrame.Reset();

		// 更新 _runId 表明当前缩放结束
		++_runId;

		_keepScreenOnGuard.reset();

		if (_exclModeMutex) {
			_exclModeMutex.ReleaseMutex();
			_exclModeMutex.reset();
		}

		for (wil::unique_hwnd& hWnd : _hwndTouchHoles) {
			hWnd.reset();
		}

		_streamingWheelHook.reset();
		if (_options.IsStreamingInput()) {
			_streamingInput.Cancel(_hwndRenderer);
		}

		_cursorManager.reset();
		Logger::Get().Info("CursorManager 已析构");

		_renderer.reset();
		Logger::Get().Info("Renderer 已析构");

		if (!_isSrcRepositioning) {
			// 缩放结束时保存配置
			_options.save(_options, NULL);
			CleanAfterSrcRepositioned();
		}

		_RemoveWindowProps();

		// 广播停止缩放
		PostMessage(HWND_BROADCAST, WM_MAGPIE_SCALINGCHANGED, 0, 0);
		break;
	}
	}

	return base_type::_MessageHandler(msg, wParam, lParam);
}

LRESULT ScalingWindow::_RendererWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
	if (Get()._options.IsStreamingInput()) {
		if (msg == WM_MOUSEACTIVATE) {
			return MA_NOACTIVATE;
		}

		if (Get()._RouteStreamingInput(hWnd, msg, wParam, lParam)) {
			return msg >= WM_XBUTTONDOWN && msg <= WM_XBUTTONDBLCLK;
		}
	}

	if (msg == WM_WINDOWPOSCHANGING) {
		WINDOWPOS& windowPos = *(WINDOWPOS*)lParam;
		if (!(windowPos.flags & SWP_NOSIZE)) {
			// 为了平滑调整窗口尺寸，渲染所在窗口需要在 WM_WINDOWPOSCHANGING 中
			// 更新渲染尺寸。
			Get()._ResizeRenderer();
		} else if (!(windowPos.flags & SWP_NOMOVE)) {
			Get()._MoveRenderer();
		}

		return 0;
	}

	return DefWindowProc(hWnd, msg, wParam, lParam);
}

bool ScalingWindow::_CalcWindowedScalingWindowSize(int& width, int& height, bool isRendererSize, uint32_t dpi) const noexcept {
	assert((width == 0) != (height == 0));

	if (dpi == 0) {
		dpi = _currentDpi;
	}

	const RECT& srcRect = _srcTracker.SrcRect();
	const float srcAspectRatio = float(srcRect.bottom - srcRect.top) / (srcRect.right - srcRect.left);

	// 计算最小尺寸时使用源窗口包含窗口框架的矩形而不是被缩放区域
	const RECT& srcFrameRect = _srcTracker.WindowFrameRect();
	const int spaceAround = (int)lroundf(WINDOWED_MODE_MIN_SPACE_AROUND *
		dpi / float(USER_DEFAULT_SCREEN_DPI));
	const int minRendererWidth = srcFrameRect.right - srcFrameRect.left + spaceAround;
	const int minRendererHeight = srcFrameRect.bottom - srcFrameRect.top + spaceAround;

	int xExtraSpace;
	int yExtraSpace;
	if (_IsBorderless()) {
		xExtraSpace = 2 * _nonTopBorderThicknessInClient;
		yExtraSpace = _topBorderThicknessInClient + _nonTopBorderThicknessInClient;
	} else {
		RECT rect{};
		AdjustWindowRectExForDpi(&rect, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
		xExtraSpace = rect.right - rect.left;
		yExtraSpace = _topBorderThicknessInClient + rect.bottom;
	}

	if (!isRendererSize) {
		if (width != 0) {
			width -= xExtraSpace;
		} else {
			height -= yExtraSpace;
		}
	}

	int rendererWidth;
	int rendererHeight;
	if (width != 0) {
		rendererWidth = width;
		rendererHeight = (int)std::lround(rendererWidth * srcAspectRatio);
	} else {
		assert(height != 0);
		rendererHeight = height;
		rendererWidth = (int)std::lround(rendererHeight / srcAspectRatio);
	}

	// 确保渲染窗口比源窗口稍大
	if (rendererWidth > rendererHeight) {
		if (rendererHeight < minRendererHeight) {
			rendererHeight = minRendererHeight;
			rendererWidth = (int)std::lround(rendererHeight / srcAspectRatio);
		}
	} else {
		if (rendererWidth < minRendererWidth) {
			rendererWidth = minRendererWidth;
			rendererHeight = (int)std::lround(rendererWidth * srcAspectRatio);
		}
	}

	width = rendererWidth + xExtraSpace;
	height = rendererHeight + yExtraSpace;

	// 确保缩放窗口尺寸不超过系统限制
	const int maxWidth = GetSystemMetricsForDpi(SM_CXMAXTRACK, dpi);
	const int maxHeight = GetSystemMetricsForDpi(SM_CYMAXTRACK, dpi);
	if (width > maxWidth || height > maxHeight) {
		// 尝试最大宽度，失败则使用最大高度
		int testHeight = (int)std::lround((maxWidth - xExtraSpace) * srcAspectRatio) + yExtraSpace;
		if (testHeight < maxHeight) {
			width = maxWidth;
			height = testHeight;
		} else {
			height = maxHeight;
			width = (int)std::lround((maxHeight - yExtraSpace) / srcAspectRatio) + xExtraSpace;
		}

		rendererWidth = width - xExtraSpace;
		rendererHeight = height - yExtraSpace;
		if (rendererWidth < minRendererWidth || rendererHeight < minRendererHeight) {
			// 源窗口太大
			return false;
		}
	}

	return true;
}

RECT ScalingWindow::_CalcWindowedRendererRect() const noexcept {
	if (_IsBorderless()) {
		return {
			_windowRect.left + (LONG)_nonTopBorderThicknessInClient,
			_windowRect.top + (LONG)_topBorderThicknessInClient,
			_windowRect.right - (LONG)_nonTopBorderThicknessInClient,
			_windowRect.bottom - (LONG)_nonTopBorderThicknessInClient
		};
	} else {
		RECT frameRect{};
		AdjustWindowRectExForDpi(&frameRect, WS_OVERLAPPEDWINDOW, FALSE, 0, _currentDpi);

		return {
			_windowRect.left - frameRect.left,
			_windowRect.top + (LONG)_topBorderThicknessInClient,
			_windowRect.right - frameRect.right,
			_windowRect.bottom - frameRect.bottom
		};
	}
}

std::optional<RECT> ScalingWindow::_FindCompanionRect(const RECT* existing) const noexcept {
	const HMONITOR display = MonitorFromWindow(_srcTracker.Handle(), MONITOR_DEFAULTTONEAREST);
	MONITORINFO monitor{ .cbSize = sizeof(monitor) };
	if (!GetMonitorInfoW(display, &monitor)) return std::nullopt;
	UINT dpiX = USER_DEFAULT_SCREEN_DPI, dpiY = USER_DEFAULT_SCREEN_DPI;
	GetDpiForMonitor(display, MDT_EFFECTIVE_DPI, &dpiX, &dpiY);
	return FitPlayerCompanion(_srcTracker.SrcRect(), _srcTracker.WindowFrameRect(), monitor.rcWork, dpiX, existing,
		_options.preferIntegerPlayerSize);
}

bool ScalingWindow::_FollowMovedPlayer(const RECT& previousWindow) noexcept {
	if (!_srcTracker.TranslateCapturedClient(previousWindow)) return false;
	if (_options.followSourceFullscreen) {
		MONITORINFO monitor{ .cbSize = sizeof(monitor) };
		if (!GetMonitorInfoW(MonitorFromWindow(_srcTracker.Handle(), MONITOR_DEFAULTTONULL), &monitor) ||
			_srcTracker.SrcRect() == monitor.rcMonitor) return false;
	}
	if (_options.playerView == VnPlayerView::Companion) {
		auto beside = _FindCompanionRect(&_windowRect);
		if (!beside) return false;
		if (*beside != _windowRect) {
			_isMovingDueToSrcMoved = true;
			const bool moved = SetWindowPos(Handle(), nullptr, beside->left, beside->top,
				beside->right - beside->left, beside->bottom - beside->top,
				SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOCOPYBITS);
			_isMovingDueToSrcMoved = false;
			if (!moved) return false;
		}
	}
	_UpdateWindowProps();
	return true;
}

ScalingError ScalingWindow::_CalcPlayerProjectionRect(bool followSource, VnPlayerView& view, RECT& result) noexcept {
	MONITORINFOEXW monitor{};
	monitor.cbSize = sizeof(monitor);
	HMONITOR display = MonitorFromWindow(_srcTracker.Handle(), MONITOR_DEFAULTTONEAREST);
	if (!GetMonitorInfoW(display, &monitor)) return ScalingError::OutputDisplayUnavailable;
	const bool nativeFullscreen = followSource && EqualRect(&_srcTracker.SrcRect(), &monitor.rcMonitor);
	if (followSource) view = nativeFullscreen ? VnPlayerView::Fullscreen : VnPlayerView::Window;
	if (_playerWindowPlacement && !nativeFullscreen && view != VnPlayerView::Companion) {
		MONITORINFOEXW saved{};
		saved.cbSize = sizeof(saved);
		if (GetMonitorInfoW(_playerWindowPlacement->display, &saved) && _playerWindowPlacement->name == saved.szDevice) {
			display = _playerWindowPlacement->display;
			monitor = saved;
		} else {
			_playerWindowPlacement.reset();
		}
	}
	if (view != VnPlayerView::Window) {
		result = monitor.rcMonitor;
		return ScalingError::NoError;
	}
	UINT dpiX = USER_DEFAULT_SCREEN_DPI, dpiY = USER_DEFAULT_SCREEN_DPI;
	GetDpiForMonitor(display, MDT_EFFECTIVE_DPI, &dpiX, &dpiY);
	auto fitted = FitPlayerWindow(_srcTracker.SrcRect(), _srcTracker.WindowFrameRect(), monitor.rcWork, dpiX,
		_options.preferIntegerPlayerSize);
	if (_playerWindowPlacement) {
		RECT saved = _playerWindowPlacement->picture;
		OffsetRect(&saved, monitor.rcWork.left - _playerWindowPlacement->work.left, monitor.rcWork.top - _playerWindowPlacement->work.top);
		if (auto placed = PlacePlayerWindow(saved, _srcTracker.SrcRect(), monitor.rcWork, dpiX, HTCAPTION, {})) {
			// Restore intentional overhang if the display and picture size still fit the saved placement.
			fitted = EqualRect(&monitor.rcWork, &_playerWindowPlacement->work) &&
				Win32Helper::GetSizeOfRect(saved) == Win32Helper::GetSizeOfRect(*placed) ? saved : *placed;
		}
	}
	if (!fitted) return ScalingError::InvalidSourceWindow;
	result = *fitted;
	return ScalingError::NoError;
}

ScalingError ScalingWindow::_CalcFullscreenRendererRect(uint32_t& monitorCount) noexcept {
	if (_useCompanionWhenItFits && _options.IsPlayerPointerView()) {
		if (auto beside = _FindCompanionRect()) {
			_options.playerView = VnPlayerView::Companion;
			_options.IsAlignedInput(false);
			_rendererRect = *beside;
			monitorCount = 0;
			return ScalingError::NoError;
		}
		_options.playerView = VnPlayerView::Native;
		_options.IsAlignedInput(true);
	}
	if (_options.IsPlayerProjection()) {
		monitorCount = 0;
		return _CalcPlayerProjectionRect(_options.followSourceFullscreen, _options.playerView, _rendererRect);
	}
	if (_options.IsAlignedInput()) {
		// Match the game's physical client area. A point over the enhanced frame
		// already has the correct native desktop coordinate for the game.
		_rendererRect = _srcTracker.SrcRect();
		monitorCount = 0;
		return ScalingError::NoError;
	}

	if (_options.HasPreferredOutputDisplay()) {
		const std::wstring resolved = _options.resolveOutputDisplay ? _options.resolveOutputDisplay() : std::wstring{};
		const std::wstring& device = _options.resolveOutputDisplay ? resolved : _options.outputDisplay;
		if (device.empty()) {
			return ScalingError::OutputDisplayUnavailable;
		}
		struct Search {
			const std::wstring& device;
			RECT bounds{};
			bool found = false;
		} search{ device };

		EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR monitor, HDC, LPRECT, LPARAM param) -> BOOL {
			auto& search = *reinterpret_cast<Search*>(param);
			MONITORINFOEXW info{};
			info.cbSize = sizeof(info);
			if (GetMonitorInfoW(monitor, &info)
				&& CompareStringOrdinal(info.szDevice, -1, search.device.c_str(), -1, TRUE) == CSTR_EQUAL) {
				search.bounds = info.rcMonitor;
				search.found = true;
				return FALSE;
			}
			return TRUE;
		}, LPARAM(&search));

		if (!search.found) {
			return ScalingError::OutputDisplayUnavailable;
		}
		_rendererRect = search.bounds;
		monitorCount = 1;
		return ScalingError::NoError;
	}

	switch (_options.multiMonitorUsage) {
	// 使用距离源窗口最近的显示器
	case MultiMonitorUsage::Closest:
	{
		if (ScalingError error = _InitialMoveSrcWindowInFullscreen(); error != ScalingError::NoError) {
			return error;
		}

		monitorCount = 1;
		return ScalingError::NoError;
	}
	// 使用源窗口跨越的所有显示器
	case MultiMonitorUsage::Intersected:
	{
		if (_srcTracker.IsZoomed()) {
			// 最大化的窗口不能跨越屏幕
			HMONITOR hMon = MonitorFromWindow(_srcTracker.Handle(), MONITOR_DEFAULTTONULL);
			MONITORINFO mi{ .cbSize = sizeof(mi) };
			if (!GetMonitorInfo(hMon, &mi)) {
				Logger::Get().Win32Error("GetMonitorInfo 失败");
				return ScalingError::ScalingFailedGeneral;
			}

			_rendererRect = mi.rcMonitor;
			monitorCount = 1;
			return ScalingError::NoError;
		}

		// [0] 存储源窗口坐标，[1] 存储计算结果
		struct MonitorEnumParam {
			RECT srcRect;
			RECT destRect;
			uint32_t monitorCount;
		} param{};

		// 使用窗口框架矩形来计算和哪些屏幕相交，而不是被缩放区域
		if (!Win32Helper::GetWindowFrameRect(_srcTracker.Handle(), param.srcRect)) {
			Logger::Get().Error("GetWindowFrameRect 失败");
			return ScalingError::ScalingFailedGeneral;
		}

		MONITORENUMPROC monitorEnumProc = [](HMONITOR, HDC, LPRECT monitorRect, LPARAM data) {
			MonitorEnumParam* param = (MonitorEnumParam*)data;

			if (Win32Helper::IsRectOverlap(param->srcRect, *monitorRect)) {
				UnionRect(&param->destRect, monitorRect, &param->destRect);
				++param->monitorCount;
			}

			return TRUE;
		};

		if (!EnumDisplayMonitors(NULL, NULL, monitorEnumProc, (LPARAM)&param)) {
			Logger::Get().Win32Error("EnumDisplayMonitors 失败");
			return ScalingError::ScalingFailedGeneral;
		}

		_rendererRect = param.destRect;

		if (ScalingError error = _InitialMoveSrcWindowInFullscreen(); error != ScalingError::NoError) {
			return error;
		}

		monitorCount = param.monitorCount;
		return ScalingError::NoError;
	}
	// 使用所有显示器 (Virtual Screen)
	case MultiMonitorUsage::All:
	{
		int vsWidth = GetSystemMetrics(SM_CXVIRTUALSCREEN);
		int vsHeight = GetSystemMetrics(SM_CYVIRTUALSCREEN);
		int vsX = GetSystemMetrics(SM_XVIRTUALSCREEN);
		int vsY = GetSystemMetrics(SM_YVIRTUALSCREEN);
		_rendererRect = { vsX, vsY, vsX + vsWidth, vsY + vsHeight };

		if (ScalingError error = _InitialMoveSrcWindowInFullscreen(); error != ScalingError::NoError) {
			return error;
		}

		monitorCount = GetSystemMetrics(SM_CMONITORS);
		return ScalingError::NoError;
	}
	default:
		assert(false);
		return ScalingError::ScalingFailedGeneral;
	}
}

// 全屏模式缩放无需保持比例，但要限制最大尺寸
SIZE ScalingWindow::_AdjustFullscreenWindowSize(SIZE size, uint32_t dpi) const noexcept {
	if (dpi == 0) {
		dpi = _currentDpi;
	}

	const LONG maxWidth = GetSystemMetricsForDpi(SM_CXMAXTRACK, dpi);
	const LONG maxHeight = GetSystemMetricsForDpi(SM_CYMAXTRACK, dpi);
	return SIZE{ std::clamp(size.cx, 1l, maxWidth), std::clamp(size.cy, 1l, maxHeight) };
}

ScalingError ScalingWindow::_InitialMoveSrcWindowInFullscreen() noexcept {
	HMONITOR hMonitor = MonitorFromWindow(_srcTracker.Handle(), MONITOR_DEFAULTTONULL);
	assert(hMonitor);

	MONITORINFO mi{ .cbSize = sizeof(mi) };
	if (!GetMonitorInfo(hMonitor, &mi)) {
		Logger::Get().Win32Error("GetMonitorInfo 失败");
		return ScalingError::ScalingFailedGeneral;
	}

	if (_options.multiMonitorUsage == MultiMonitorUsage::Closest) {
		_rendererRect = mi.rcMonitor;
	}

	if (_options.preserveSourcePlacement || _srcTracker.IsZoomed()) {
		return ScalingError::NoError;
	}

	const RECT& srcRect = _srcTracker.SrcRect();
	const SIZE srcSize = Win32Helper::GetSizeOfRect(srcRect);
	const SIZE monitorSize = Win32Helper::GetSizeOfRect(mi.rcMonitor);

	if (srcSize.cx > monitorSize.cx || srcSize.cy > monitorSize.cy) {
		// 被缩放区域比屏幕更大时无法使用 DesktopDuplication 捕获
		if (_options.captureMethod == CaptureMethod::DesktopDuplication) {
			return ScalingError::CaptureFailed;
		} else {
			return ScalingError::NoError;
		}
	}

	// 作为优化，如果窗口有一部分不在屏幕上则将被缩放区域移动到屏幕中央。Desktop Duplication
	// 不能捕获屏幕外的内容，所以被缩放区域必须在屏幕内。
	// 
	// 无需考虑被任务栏遮挡，缩放时任务栏将自动隐藏。
	bool shouldMove = false;
	if (_options.captureMethod == CaptureMethod::DesktopDuplication) {
		shouldMove = !Win32Helper::PtInRect(mi.rcMonitor, POINT{ srcRect.left,srcRect.top })
			|| !Win32Helper::PtInRect(mi.rcMonitor, POINT{ srcRect.left,srcRect.bottom })
			|| !Win32Helper::PtInRect(mi.rcMonitor, POINT{ srcRect.right,srcRect.top })
			|| !Win32Helper::PtInRect(mi.rcMonitor, POINT{ srcRect.right,srcRect.bottom });
	} else {
		shouldMove = !MonitorFromPoint(POINT{ srcRect.left,srcRect.top }, MONITOR_DEFAULTTONULL)
			|| !MonitorFromPoint(POINT{ srcRect.left,srcRect.bottom }, MONITOR_DEFAULTTONULL)
			|| !MonitorFromPoint(POINT{ srcRect.right,srcRect.top }, MONITOR_DEFAULTTONULL)
			|| !MonitorFromPoint(POINT{ srcRect.right,srcRect.bottom }, MONITOR_DEFAULTTONULL);
	}

	if (shouldMove) {
		// 不要跨屏幕移动，否则如果 DPI 缩放不同会造成源窗口尺寸改变
		int offsetX = mi.rcMonitor.left + (monitorSize.cx - srcSize.cx) / 2 - srcRect.left;
		int offsetY = mi.rcMonitor.top + (monitorSize.cy - srcSize.cy) / 2 - srcRect.top;
		if (!_srcTracker.Move(offsetX, offsetY, false)) {
			return ScalingError::InvalidSourceWindow;
		}
	}

	return ScalingError::NoError;
}

void ScalingWindow::_Show() noexcept {
	if (_options.IsAlignedInput() && !_srcTracker.AlignedClientGeometryMatches()) {
		_DelayedStop(false, true);
		return;
	}
	// 显示前设置窗口属性，这样其他程序可以根据缩放窗口是否可见判断当前是否处于缩放状态
	_SetWindowProps();

	if (Win32Helper::IsWindowHung(_srcTracker.Handle(), _options.sourceStartupTimeoutMs)) {
		Logger::Get().Error("源窗口已挂起");
		ShowError(ScalingError::InvalidSourceWindow);
		_DelayedStop(true);
		return;
	}

	// 缩放窗口可能有 WS_MAXIMIZE 样式，因此使用 SetWindowsPos 而不是 ShowWindow 
	// 以避免 OS 更改窗口尺寸和位置。
	// 
	// SWP_NOACTIVATE 可以避免干扰 OS 内部的前台窗口历史，否则关闭开始菜单时不会自
	// 动激活源窗口。
	if (_options.IsGameOverlay()) {
		// A borderless game or streaming client already fills this display. When
		// every physical pixel maps to itself, Windows can deliver the first click,
		// drags and touch straight to the original foreground window.
		if (_options.isolatedCapture && _options.playerView == VnPlayerView::Fullscreen &&
			InputProjection().Aligned() && _srcTracker.AlignedClientGeometryMatches()) {
			const LONG_PTR style = GetWindowLongPtrW(Handle(), GWL_EXSTYLE);
			if (style & WS_EX_LAYERED) {
				SetLastError(ERROR_SUCCESS);
				_directFullscreenInput = SetWindowLongPtrW(Handle(), GWL_EXSTYLE, style | WS_EX_TRANSPARENT) != 0 ||
					GetLastError() == ERROR_SUCCESS;
			}
		}
		if (_options.isolatedCapture) {
			_options.waitForOpeningPicture = false;
			SetPropW(Handle(), L"VN.PlayerView", reinterpret_cast<HANDLE>(uintptr_t(_options.playerView)));
			if (_directFullscreenInput) SetPropW(Handle(), L"VN.DirectFullscreenInput", reinterpret_cast<HANDLE>(1));
			_AttachPlayerInput();
			_playerToolbar.Attach(Handle(), _options.playerView, _options.playerAppearance, _playerToolbarPinned,
				(GetWindowStyle(_srcTracker.Handle()) & WS_MINIMIZEBOX) != 0);
		}
		_SetGameOverlayVisible(_CanShowGameOverlay());
	} else {
		SetWindowPos(Handle(), nullptr, 0, 0, 0, 0, SWP_SHOWWINDOW | SWP_NO_ACTIVATE_MOVE_SIZE);
	}

	if (_options.IsStreamingInput()) {
		// Focus-routed wheel input can bypass the preview. Reroute only while
		// the foreground game owns this visible preview and the pointer hits it.
		_streamingWheelHook.reset(SetWindowsHookExW(WH_MOUSE_LL, _StreamingWheelHook, wil::GetModuleInstanceHandle(), 0));
		if (!_streamingWheelHook) {
			Logger::Get().Win32Warn("Streaming wheel interception unavailable");
		}
	}

	if (_options.feedback && !(_options.isolatedCapture && _options.IsGameOverlay()))
		_options.feedback->Presented(Handle());

	// 广播开始缩放
	PostMessage(HWND_BROADCAST, WM_MAGPIE_SCALINGCHANGED, 1, (LPARAM)Handle());

	if (_options.IsWindowedMode()) {
		if (!_EnsureCaptionVisibleOnScreen()) {
			_RepostionBorderHelperWindows();
		}
	}

	// 如果源窗口位于前台则将缩放窗口置顶
	if (_srcTracker.IsFocused()) {
		_UpdateFocusStateAsync();
	}

	if (_options.IsTouchSupportEnabled()) {
		// 显示触控辅助窗口
		for (const wil::unique_hwnd& hWnd : _hwndTouchHoles) {
			if (!hWnd) {
				continue;
			}

			SetWindowPos(hWnd.get(), Handle(), 0, 0, 0, 0,
				SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOREDRAW | SWP_NOMOVE | SWP_NOSIZE);
		}
	}

	// 保持屏幕常亮
	if (_options.IsKeepScreenOn()) {
		_keepScreenOnGuard = KeepScreenOnHelper::EnableKeepScreenOn();
	}
	
	// 模拟独占全屏
	if (_options.IsSimulateExclusiveFullscreen()) {
		// 延迟 1s 以避免干扰游戏的初始化，见 #495
		([]()->winrt::fire_and_forget {
			const uint32_t runId = RunId();

			co_await 1s;
			co_await Dispatcher();

			if (RunId() != runId) {
				co_return;
			}

			if (!Get()._exclModeMutex) {
				Get()._exclModeMutex = ExclModeHelper::EnterExclMode();
			}
		})();
	};
}

void ScalingWindow::_ResizeRenderer() noexcept {
	if (!_renderer->OnResize()) {
		Logger::Get().Error("更改 Renderer 尺寸失败");
		return;
	}

	if (!_options.isolatedCapture) _cursorManager->OnScalingPosChanged();
	if (!_options.isolatedCapture || !_isMovingDueToSrcMoved) Render();
}

void ScalingWindow::_MoveRenderer() noexcept {
	_renderer->OnMove();

	// The compositor can translate an unchanged picture in place. Let the
	// usual frame loop render it, keeping rendering out of the mouse handler.
	if (!_isMovingDueToSrcMoved && !IsMovingPlayerWindow()) {
		if (!_options.isolatedCapture) _cursorManager->OnScalingPosChanged();
		Render();
	}
}

bool ScalingWindow::_UpdateSrcState(
	bool& isSrcRepositioning,
	bool& srcFocusedChanged
) noexcept {
	HWND hwndFore = GetForegroundWindow();

	if (hwndFore == Handle()) {
		// 缩放窗口不应该得到焦点，我们通过 WS_EX_NOACTIVATE 样式和处理 WM_MOUSEACTIVATE
		// 等消息来做到这一点。但如果由于某种我们尚未了解的机制这些手段都失败了，这里
		// 进行纠正。
		_srcTracker.SetFocus();
		hwndFore = GetForegroundWindow();
	}

	// 在 3D 游戏模式下需检测前台窗口变化
	if (_options.Is3DGameMode() && !_CheckForegroundFor3DGameMode(hwndFore)) {
		return false;
	}

	bool isSrcInvisibleOrMinimized = false;
	bool srcRectChanged = false;
	bool srcSizeChanged = false;
	bool srcMovingChanged = false;
	bool sourceViewportMissing = false;
	const bool viewportWasReady = _srcTracker.ViewportInputReady();
	const RECT previousWindow = _srcTracker.WindowRect();
	if (!_srcTracker.UpdateState(hwndFore, _options.IsWindowedMode(), _isResizingOrMoving,
		_options.resolveSourceViewport, isSrcInvisibleOrMinimized, srcFocusedChanged,
		srcRectChanged, srcSizeChanged, srcMovingChanged, sourceViewportMissing)) {
		if (sourceViewportMissing) {
			ShowError(ScalingError::SourceViewportUnavailable);
		}
		return false;
	}
	if (_options.IsStreamingInput() && viewportWasReady && !_srcTracker.ViewportInputReady()) {
		_streamingInput.Cancel(_hwndRenderer);
	}
	if (srcRectChanged && !srcSizeChanged && !isSrcInvisibleOrMinimized && !_isFirstFrame &&
		_options.isolatedCapture && _options.IsFramedPlayerWindow() && _options.captureMethod == CaptureMethod::GraphicsCapture &&
		!_options.captureSecondaryWindows && _FollowMovedPlayer(previousWindow)) return true;

	const bool tracksClient = _options.IsAlignedInput() || _directFullscreenInput ||
		(_options.isolatedCapture && _options.playerView != VnPlayerView::None);
	const bool alignedClientChanged = tracksClient && !IsIconic(_srcTracker.Handle()) &&
		!_srcTracker.AlignedClientGeometryMatches();
	if (isSrcInvisibleOrMinimized || srcSizeChanged || alignedClientChanged ||
		(!_options.IsWindowedMode() && srcRectChanged)) {
		// 不要立刻设置 _isSrcSizing，销毁窗口是异步的
		isSrcRepositioning = true;

		if (srcSizeChanged) {
			// 源窗口大小改变则清除记忆
			_lastWindowedRendererWidth = 0;
		} else if (isSrcInvisibleOrMinimized) {
			if (_options.IsWindowedMode()) {
				_lastWindowedRendererWidth = _rendererRect.right - _rendererRect.left;
			}
		}

		return false;
	}

	if (_options.detachedOutput) {
		return true;
	}

	if (srcMovingChanged) {
		assert(_options.IsWindowedMode());

		if (_srcTracker.IsMoving()) {
			_cursorManager->OnSrcStartMove();
		} else {
			_cursorManager->OnSrcEndMove();
			_EnsureCaptionVisibleOnScreen();
		}

		if (_options.IsTouchSupportEnabled()) {
			_UpdateTouchProps(_srcTracker.SrcRect());
		}

		// 广播用户开始或结束移动缩放窗口
		PostMessage(HWND_BROADCAST, WM_MAGPIE_SCALINGCHANGED,
			_srcTracker.IsMoving() ? 3 : 2, (LPARAM)Handle());
	}

	if (srcRectChanged) {
		assert(_options.IsWindowedMode());

		_cursorManager->OnSrcRectChanged();

		if (_options.IsStreamingInput()) {
			// The capture origin changes, but an explicitly captured preview should stay put.
			_UpdateWindowProps();
			return true;
		}

		// 窗口模式缩放时允许源窗口移动
		const RECT& srcRect = _srcTracker.WindowRect();
		const LONG newLeft = (srcRect.left + srcRect.right + _windowRect.left - _windowRect.right) / 2;
		const LONG newTop = (srcRect.top + srcRect.bottom + _windowRect.top - _windowRect.bottom) / 2;
		// _srcTracker.IsMoving() 只能反应源窗口的持续拖拽
		_isMovingDueToSrcMoved = true;
		SetWindowPos(Handle(), NULL, newLeft, newTop, 0, 0,
			SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSIZE | SWP_NOSENDCHANGING);
		_isMovingDueToSrcMoved = false;
	}
	
	return true;
}

// 返回真表示应继续缩放
bool ScalingWindow::_CheckForegroundFor3DGameMode(HWND hwndFore) const noexcept {
	if (!hwndFore || hwndFore == _srcTracker.Handle()) {
		return true;
	}

	if (WindowHelper::IsForbiddenSystemWindow(hwndFore)) {
		return true;
	}

	RECT rectForground;
	if (!Win32Helper::GetWindowFrameRect(hwndFore, rectForground)) {
		Logger::Get().Error("DwmGetWindowAttribute 失败");
		return false;
	}
	
	if (!Win32Helper::IntersectRect(rectForground, rectForground, _rendererRect)) {
		// 没有重叠
		return true;
	}

	// 允许稍微重叠，减少意外停止缩放的机率
	SIZE rectSize = Win32Helper::GetSizeOfRect(rectForground);
	return rectSize.cx < 8 || rectSize.cy < 8;
}

// 用于和其他程序交互
void ScalingWindow::_SetWindowProps() const noexcept {
	const HWND hWnd = Handle();
	SetProp(hWnd, L"Magpie.Windowed", (HANDLE)(_options.IsWindowedMode() || _options.IsFramedPlayerWindow()));
	SetProp(hWnd, L"Magpie.SrcHWND", _srcTracker.Handle());
	
	_UpdateWindowProps();
}

void ScalingWindow::_UpdateWindowProps() const noexcept {
	const HWND hWnd = Handle();

	const RECT& srcRect = _renderer->SrcRect();
	SetProp(hWnd, L"Magpie.SrcLeft", (HANDLE)(INT_PTR)srcRect.left);
	SetProp(hWnd, L"Magpie.SrcTop", (HANDLE)(INT_PTR)srcRect.top);
	SetProp(hWnd, L"Magpie.SrcRight", (HANDLE)(INT_PTR)srcRect.right);
	SetProp(hWnd, L"Magpie.SrcBottom", (HANDLE)(INT_PTR)srcRect.bottom);

	const RECT& destRect = _renderer->DestRect();
	SetProp(hWnd, L"Magpie.DestLeft", (HANDLE)(INT_PTR)destRect.left);
	SetProp(hWnd, L"Magpie.DestTop", (HANDLE)(INT_PTR)destRect.top);
	SetProp(hWnd, L"Magpie.DestRight", (HANDLE)(INT_PTR)destRect.right);
	SetProp(hWnd, L"Magpie.DestBottom", (HANDLE)(INT_PTR)destRect.bottom);
}

// 供 TouchHelper.exe 使用
void ScalingWindow::_UpdateTouchProps(const RECT& srcRect) const noexcept {
	assert(_options.IsTouchSupportEnabled());

	const HWND hWnd = Handle();

	if (_isResizingOrMoving) {
		// 调整大小时应禁用触控变换
		SetProp(hWnd, L"Magpie.SrcTouchLeft",
			(HANDLE)(INT_PTR)std::numeric_limits<LONG>::min());
		return;
	}
	
	RECT srcTouchRect = srcRect;
	RECT destTouchRect = _rendererRect;

	// 拖动源窗口时将源矩形和目标矩形都尽可能放大
	if (_srcTracker.IsMoving()) {
		assert(srcRect == _srcTracker.SrcRect());

		// 测试发现 MagSetInputTransform 存在坐标限制，太大的值是无效的
		static constexpr int MIN_COORD = -20000;
		static constexpr int MAX_COORD = 20000;

		// 计算四个方向中的最小放大倍数
		double destCenterX = (_rendererRect.left + _rendererRect.right) / 2.0;
		double destCenterY = (_rendererRect.top + _rendererRect.bottom) / 2.0;
		double factorLeft = (destCenterX - MIN_COORD) / (destCenterX - _rendererRect.left);
		double factorTop = (destCenterY - MIN_COORD) / (destCenterY - _rendererRect.top);
		double factorRight = (MAX_COORD - destCenterX) / (_rendererRect.right - destCenterX);
		double factorBottom = (MAX_COORD - destCenterY) / (_rendererRect.bottom - destCenterY);
		double minFactor = std::min(std::min(factorLeft, factorTop), std::min(factorRight, factorBottom));

		double srcCenterX = (srcRect.left + srcRect.right) / 2.0;
		double srcCenterY = (srcRect.top + srcRect.bottom) / 2.0;
		srcTouchRect.left = std::lround(srcCenterX - (srcCenterX - srcRect.left) * minFactor);
		srcTouchRect.top = std::lround(srcCenterY - (srcCenterY - srcRect.top) * minFactor);
		srcTouchRect.right = std::lround(srcCenterX + (srcRect.right - srcCenterX) * minFactor);
		srcTouchRect.bottom = std::lround(srcCenterY + (srcRect.bottom - srcCenterY) * minFactor);

		destTouchRect.left = std::lround(destCenterX - (destCenterX - _rendererRect.left) * minFactor);
		destTouchRect.top = std::lround(destCenterY - (destCenterY - _rendererRect.top) * minFactor);
		destTouchRect.right = std::lround(destCenterX + (_rendererRect.right - destCenterX) * minFactor);
		destTouchRect.bottom = std::lround(destCenterY + (_rendererRect.bottom - destCenterY) * minFactor);
	}

	SetProp(hWnd, L"Magpie.SrcTouchLeft", (HANDLE)(INT_PTR)srcTouchRect.left);
	SetProp(hWnd, L"Magpie.SrcTouchTop", (HANDLE)(INT_PTR)srcTouchRect.top);
	SetProp(hWnd, L"Magpie.SrcTouchRight", (HANDLE)(INT_PTR)srcTouchRect.right);
	SetProp(hWnd, L"Magpie.SrcTouchBottom", (HANDLE)(INT_PTR)srcTouchRect.bottom);

	SetProp(hWnd, L"Magpie.DestTouchLeft", (HANDLE)(INT_PTR)destTouchRect.left);
	SetProp(hWnd, L"Magpie.DestTouchTop", (HANDLE)(INT_PTR)destTouchRect.top);
	SetProp(hWnd, L"Magpie.DestTouchRight", (HANDLE)(INT_PTR)destTouchRect.right);
	SetProp(hWnd, L"Magpie.DestTouchBottom", (HANDLE)(INT_PTR)destTouchRect.bottom);
}

// 文档要求窗口被销毁前清理所有属性，但实际上这不是必须的，见
// https://devblogs.microsoft.com/oldnewthing/20231030-00/?p=108939
void ScalingWindow::_RemoveWindowProps() const noexcept {
	const HWND hWnd = Handle();
	RemoveProp(hWnd, L"Magpie.SrcHWND");
	RemovePropW(hWnd, L"VN.PresentationReady");
	RemovePropW(hWnd, L"VN.PlayerView");
	RemovePropW(hWnd, L"VN.DirectFullscreenInput");
	RemovePropW(hWnd, L"VN.WaitingForPicture");
	RemoveProp(hWnd, L"Magpie.SrcLeft");
	RemoveProp(hWnd, L"Magpie.SrcTop");
	RemoveProp(hWnd, L"Magpie.SrcRight");
	RemoveProp(hWnd, L"Magpie.SrcBottom");
	RemoveProp(hWnd, L"Magpie.DestLeft");
	RemoveProp(hWnd, L"Magpie.DestTop");
	RemoveProp(hWnd, L"Magpie.DestRight");
	RemoveProp(hWnd, L"Magpie.DestBottom");

	if (_options.IsTouchSupportEnabled()) {
		RemoveProp(hWnd, L"Magpie.SrcTouchLeft");
		RemoveProp(hWnd, L"Magpie.SrcTouchTop");
		RemoveProp(hWnd, L"Magpie.SrcTouchRight");
		RemoveProp(hWnd, L"Magpie.SrcTouchBottom");
		RemoveProp(hWnd, L"Magpie.DestTouchLeft");
		RemoveProp(hWnd, L"Magpie.DestTouchTop");
		RemoveProp(hWnd, L"Magpie.DestTouchRight");
		RemoveProp(hWnd, L"Magpie.DestTouchBottom");
	}
}

LRESULT ScalingWindow::_BorderHelperWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
	if (msg == WM_NCCREATE) {
		SetWindowLongPtr(hWnd, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCT*)lParam)->lpCreateParams);
	} else {
		switch (msg) {
#ifdef MP_DEBUG_BORDER
		case WM_ERASEBKGND:
		{
			// 用颜色标示辅助窗口
			int side = (int)GetWindowLongPtr(hWnd, GWLP_USERDATA);
			HBRUSH hBrush = CreateSolidBrush(side % 2 == 0 ? RGB(255, 0, 0) : RGB(0, 0, 255));
			RECT clientRect;
			GetClientRect(hWnd, &clientRect);
			FillRect((HDC)wParam, &clientRect, hBrush);
			DeleteBrush(hBrush);
			return TRUE;
		}
#endif
		case WM_NCHITTEST:
		{
			POINT cursorPos{ GET_X_LPARAM(lParam),GET_Y_LPARAM(lParam) };
			ScreenToClient(hWnd, &cursorPos);

			RECT clientRect;
			GetClientRect(hWnd, &clientRect);
			if (!Win32Helper::PtInRect(clientRect, cursorPos)) {
				return HTNOWHERE;
			}

			switch (GetWindowLongPtr(hWnd, GWLP_USERDATA)) {
			case 0:
			{
				const int resizeHandleWidth = clientRect.right - clientRect.left;
				if (cursorPos.y < resizeHandleWidth) {
					return HTTOPLEFT;
				} else if (cursorPos.y + resizeHandleWidth >= clientRect.bottom) {
					return HTBOTTOMLEFT;
				} else {
					return HTLEFT;
				}
			}
			case 1:
			{
				const int resizeHandleHeight = clientRect.bottom - clientRect.top;
				if (cursorPos.x < 2 * resizeHandleHeight) {
					return HTTOPLEFT;
				} else if (cursorPos.x + 2 * resizeHandleHeight >= clientRect.right) {
					return HTTOPRIGHT;
				} else {
					return HTTOP;
				}
			}
			case 2:
			{
				const int resizeHandleWidth = clientRect.right - clientRect.left;
				if (cursorPos.y < resizeHandleWidth) {
					return HTTOPRIGHT;
				} else if (cursorPos.y + resizeHandleWidth >= clientRect.bottom) {
					return HTBOTTOMRIGHT;
				} else {
					return HTRIGHT;
				}
			}
			case 3:
			{
				const int resizeHandleHeight = clientRect.bottom - clientRect.top;
				if (cursorPos.x < 2 * resizeHandleHeight) {
					return HTBOTTOMLEFT;
				} else if (cursorPos.x + 2 * resizeHandleHeight >= clientRect.right) {
					return HTBOTTOMRIGHT;
				} else {
					return HTBOTTOM;
				}
			}
			}
			break;
		}
		case WM_NCLBUTTONDOWN:
		case WM_NCLBUTTONDBLCLK:
		case WM_NCMOUSEMOVE:
		case WM_NCLBUTTONUP:
		{
			if (wParam >= HTSIZEFIRST || wParam <= HTSIZELAST) {
				// 将这些消息传给主窗口才能调整窗口大小
				return Get()._MessageHandler(msg, wParam, lParam);
			}
			return 0;
		}
		}
	}

	return DefWindowProc(hWnd, msg, wParam, lParam);
}

void ScalingWindow::_CreateBorderHelperWindows() noexcept {
	[[maybe_unused]] static Ignore _ = [] {
		WNDCLASSEXW wcex{
			.cbSize = sizeof(wcex),
			.lpfnWndProc = _BorderHelperWndProc,
			.hInstance = wil::GetModuleInstanceHandle(),
			.lpszClassName = CommonSharedConstants::SCALING_BORDER_HELPER_WINDOW_CLASS_NAME
		};
		RegisterClassEx(&wcex);

		return Ignore();
	}();

	if (Win32Helper::IsWindowHung(_srcTracker.Handle())) {
		Logger::Get().Error("源窗口已挂起");
		_DelayedStop(true);
		return;
	}

	const bool isBorderless = _IsBorderless();
	for (int i = 0; i < 4; ++i) {
		// 启用触控支持时始终创建四个辅助窗口，因为缩放窗口是透明的
		if (i != 1 && !isBorderless && !_options.IsTouchSupportEnabled()) {
			continue;
		}

		_hwndResizeHelpers[i].reset(CreateWindowEx(
#ifdef MP_DEBUG_BORDER
			WS_EX_NOACTIVATE,
#else
			WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP,
#endif
			CommonSharedConstants::SCALING_BORDER_HELPER_WINDOW_CLASS_NAME,
			nullptr,
			WS_POPUP,
			0, 0, 0, 0,
			Handle(),
			NULL,
			wil::GetModuleInstanceHandle(),
			(void*)(intptr_t)i
		));
	}
}

void ScalingWindow::_RepostionBorderHelperWindows() noexcept {
	int resizeHandleLen =
		GetSystemMetricsForDpi(SM_CXPADDEDBORDER, _currentDpi) +
		GetSystemMetricsForDpi(SM_CYSIZEFRAME, _currentDpi);
	// 启用触控支持时扩大窗口边缘可调整尺寸的区域
	if (_options.IsTouchSupportEnabled()) {
		resizeHandleLen *= 2;
	}

	int flags = SWP_NOACTIVATE | SWP_NOCOPYBITS;

	if (_areResizeHelperWindowsVisible) {
		flags |= SWP_NOZORDER;
	} else {
		_areResizeHelperWindowsVisible = true;
		flags |= SWP_SHOWWINDOW;

		// 辅助窗口的所有者链包含源窗口，因此应检查源窗口是否挂起，否则 SetWindowPos
		// 可能卡死。
		if (Win32Helper::IsWindowHung(_srcTracker.Handle())) {
			Logger::Get().Error("源窗口已挂起");
			_DelayedStop(true);
			return;
		}
	}

#ifndef MP_DEBUG_BORDER
	flags |= SWP_NOREDRAW;
#endif

	// ┌────────────────────┐
	// │         1          │
	// ├───┬────────────┬───┤
	// │   │            │   │
	// │ 0 │            │ 2 │
	// │   │            │   │
	// ├───┴────────────┴───┤
	// │         3          │
	// └────────────────────┘
	if (const wil::unique_hwnd& hWnd = _hwndResizeHelpers[0]) {
		SetWindowPos(
			hWnd.get(),
			NULL,
			_rendererRect.left - resizeHandleLen,
			_rendererRect.top,
			resizeHandleLen,
			_rendererRect.bottom - _rendererRect.top,
			flags
		);
	}
	if (const wil::unique_hwnd& hWnd = _hwndResizeHelpers[1]) {
		SetWindowPos(
			hWnd.get(),
			NULL,
			_rendererRect.left - resizeHandleLen,
			_rendererRect.top - resizeHandleLen,
			_rendererRect.right - _rendererRect.left + 2 * resizeHandleLen,
			resizeHandleLen,
			flags
		);
	}
	if (const wil::unique_hwnd& hWnd = _hwndResizeHelpers[2]) {
		SetWindowPos(
			hWnd.get(),
			NULL,
			_rendererRect.right,
			_rendererRect.top,
			resizeHandleLen,
			_rendererRect.bottom - _rendererRect.top,
			flags
		);
	}
	if (const wil::unique_hwnd& hWnd = _hwndResizeHelpers[3]) {
		SetWindowPos(
			hWnd.get(),
			NULL,
			_rendererRect.left - resizeHandleLen,
			_rendererRect.bottom,
			_rendererRect.right - _rendererRect.left + 2 * resizeHandleLen,
			resizeHandleLen,
			flags
		);
	}
}

static LRESULT CALLBACK BkgWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
	if (msg == WM_WINDOWPOSCHANGING) {
		// 确保始终在缩放窗口后
		((WINDOWPOS*)lParam)->hwndInsertAfter = ScalingWindow::Get().Handle();
	}

	return DefWindowProc(hWnd, msg, wParam, lParam);
}

// 将黑边映射到源窗口
RECT ScalingWindow::_CalcSrcTouchRect() const noexcept {
	const RECT& srcRect = _renderer->SrcRect();
	const RECT& destRect = _renderer->DestRect();

	const double scaleX = double(destRect.right - destRect.left) / (srcRect.right - srcRect.left);
	const double scaleY = double(destRect.bottom - destRect.top) / (srcRect.bottom - srcRect.top);

	RECT srcTouchRect = srcRect;

	if (destRect.left > _rendererRect.left) {
		srcTouchRect.left -= lround((destRect.left - _rendererRect.left) / scaleX);
	}
	if (destRect.top > _rendererRect.top) {
		srcTouchRect.top -= lround((destRect.top - _rendererRect.top) / scaleX);
	}
	if (destRect.right < _rendererRect.right) {
		srcTouchRect.right += lround((_rendererRect.right - destRect.right) / scaleY);
	}
	if (destRect.bottom < _rendererRect.bottom) {
		srcTouchRect.bottom += lround((_rendererRect.bottom - destRect.bottom) / scaleY);
	}

	return srcTouchRect;
}

// 在源窗口四周创建辅助窗口拦截黑边上的触控点击。
// 
// 直接将 srcRect 映射到 destRect 是天真的想法。似乎可以创建一个全屏的背景窗口来屏
// 蔽黑边，该方案的问题是无法解决源窗口和黑边的重叠部分。作为黑边，本应拦截用户点击，
// 但这也拦截了对源窗口的操作；若是不拦截会导致在黑边上可以操作源窗口。
// 
// 我们的方案是：将源窗口和其周围映射到整个缩放窗口，并在源窗口四周创建背景窗口拦截
// 对黑边的点击。注意这些背景窗口不能由 TouchHelper.exe 创建，因为它有 UIAccess
// 权限，创建的窗口会遮盖缩放窗口。
void ScalingWindow::_UpdateTouchHoleWindows(bool onInit) noexcept {
	if (_options.IsWindowedMode()) {
		// 窗口模式缩放不存在黑边，因此不需要创建辅助窗口
		_UpdateTouchProps(_srcTracker.SrcRect());
		return;
	}

	const RECT& srcRect = _srcTracker.SrcRect();
	const RECT srcTouchRect = _CalcSrcTouchRect();
	_UpdateTouchProps(srcTouchRect);

	[[maybe_unused]] static Ignore _ = [] {
		WNDCLASSEXW wcex{
			.cbSize = sizeof(wcex),
			.lpfnWndProc = BkgWndProc,
			.hInstance = wil::GetModuleInstanceHandle(),
			.lpszClassName = CommonSharedConstants::TOUCH_HELPER_HOLE_WINDOW_CLASS_NAME
		};
		RegisterClassEx(&wcex);

		return Ignore();
	}();

	const auto createOrUpdateHoleWindow = [&](uint32_t idx, LONG left, LONG top, LONG right, LONG bottom) noexcept {
		wil::unique_hwnd& hWnd = _hwndTouchHoles[idx];
		if (hWnd) {
			SetWindowPos(hWnd.get(), Handle(), left, top, right - left, bottom - top,
				SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOREDRAW | SWP_NOCOPYBITS);
		} else {
			hWnd.reset(CreateWindowEx(
				WS_EX_NOREDIRECTIONBITMAP | WS_EX_NOACTIVATE,
				CommonSharedConstants::TOUCH_HELPER_HOLE_WINDOW_CLASS_NAME,
				nullptr,
				WS_POPUP,
				left,
				top,
				right - left,
				bottom - top,
				NULL,
				NULL,
				wil::GetModuleInstanceHandle(),
				0
			));

			// 推迟到缩放窗口显示后再显示
			if (!onInit) {
				SetWindowPos(hWnd.get(), Handle(), 0, 0, 0, 0,
					SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOREDRAW | SWP_NOMOVE | SWP_NOSIZE);
			}
		}
	};

	//      srcTouchRect
	// ┌───┬───────────┬───┐
	// │   │     1     │   │
	// │   ├───────────┤   │
	// │   │           │   │
	// │ 0 │  srcRect  │ 2 │
	// │   │           │   │
	// │   ├───────────┤   │
	// │   │     3     │   │
	// └───┴───────────┴───┘

	if (srcRect.left > srcTouchRect.left) {
		createOrUpdateHoleWindow(0, srcTouchRect.left, srcTouchRect.top, srcRect.left, srcTouchRect.bottom);
	} else {
		_hwndTouchHoles[0].reset();
	}

	if (srcRect.top > srcTouchRect.top) {
		createOrUpdateHoleWindow(1, srcRect.left, srcTouchRect.top, srcRect.right, srcRect.top);
	} else {
		_hwndTouchHoles[1].reset();
	}

	if (srcRect.right < srcTouchRect.right) {
		createOrUpdateHoleWindow(2, srcRect.right, srcTouchRect.top, srcTouchRect.right, srcTouchRect.bottom);
	} else {
		_hwndTouchHoles[2].reset();
	}

	if (srcRect.bottom < srcTouchRect.bottom) {
		createOrUpdateHoleWindow(3, srcRect.left, srcRect.bottom, srcRect.right, srcTouchRect.bottom);
	} else {
		_hwndTouchHoles[3].reset();
	}
}

void ScalingWindow::_UpdateFrameMargins() const noexcept {
	assert(_options.IsWindowedMode());

	if (Win32Helper::GetOSVersion().IsWin11() || _IsBorderless()) {
		return;
	}

	// 由于缩放窗口有 WS_EX_NOREDIRECTIONBITMAP 样式，所以不需要绘制黑色实线。需要扩展到
	// 标题栏高度，原因见 XamlWindowT::_UpdateFrameMargins 中的注释。
	RECT frame{};
	AdjustWindowRectExForDpi(&frame, GetWindowStyle(Handle()), FALSE, 0, _currentDpi);

	MARGINS margins{ .cyTopHeight = -frame.top };
	DwmExtendFrameIntoClientArea(Handle(), &margins);
}

winrt::fire_and_forget ScalingWindow::_UpdateFocusStateAsync() noexcept {
	if (_options.IsGameOverlay()) {
		co_return;
	}

	if (_options.IsWindowedMode()) {
		// 根据源窗口状态绘制非客户区，我们必须自己控制非客户区是绘制成焦点状态还是非焦点
		// 状态，因为缩放窗口实际上永远不会得到焦点。
		DefWindowProc(Handle(), WM_NCACTIVATE, _srcTracker.IsFocused(), 0);
	}

	if (!_options.IsDebugMode()) {
		if (Win32Helper::IsWindowHung(_srcTracker.Handle())) {
			Logger::Get().Error("源窗口已挂起");
			_DelayedStop();
			co_return;
		}

		// 这里搞得很复杂，是我反复实验得到的，若要修改应测试下列情形：
		// 1. 缩放 WindowCase 中的 TopmostWindow 和 PopupHostWindow
		// 2. 缩放常规窗口然后切换到管理员身份的窗口。测试这一条时应直接运行，不要调试，因
		// 为调试状态下 SetWindowPos 的行为有变化
		// 3. 缩放时将任意窗口最小化然后还原
		// 4. 缩放时拖动任意窗口

		const bool oldTopmost = IsTopmostWindow(Handle());
		const bool newTopmost = _CalcTopmostState();
		if (oldTopmost != newTopmost) {
			if (newTopmost) {
				for (int i = 0; i < 10; ++i) {
					SetWindowPos(Handle(), HWND_TOPMOST, 0, 0, 0, 0, SWP_NO_ACTIVATE_MOVE_SIZE);

					if (IsTopmostWindow(Handle()) == newTopmost) {
						break;
					}
				}

				// 全屏模式缩放时确保缩放窗口在所有置顶窗口之上，这使不支持 MPO 的显卡更容易激
				// 活 DirectFlip。
				if (!_options.IsWindowedMode()) {
					SetWindowPos(Handle(), HWND_TOP, 0, 0, 0, 0, SWP_NO_ACTIVATE_MOVE_SIZE);
				}
			} else {
				const auto dispatcher = ScalingWindow::Dispatcher();
				const uint32_t runId = ScalingWindow::RunId();
				bool isInBackground = false;

				HWND hwndFore = GetForegroundWindow();
				if (!hwndFore) {
					// 切换窗口时有一个瞬间无前台窗口，这里等待切换完成
					co_await winrt::resume_after(1ms);
					isInBackground = true;
					hwndFore = GetForegroundWindow();
				}
				
				bool isForeMovable = true;
				if (hwndFore) {
					DWORD windowIL;
					isForeMovable = Win32Helper::GetWindowIntegrityLevel(hwndFore, windowIL) &&
						windowIL <= Win32Helper::GetCurrentProcessIntegrityLevel();
				}
				
				if (!isForeMovable) {
					if (!isInBackground) {
						co_await winrt::resume_background();
						isInBackground = true;
					}

					// 等待 DWM 开始合成新帧以避免显示中间状态
					Win32Helper::WaitForDwmComposition();
				}

				if (isInBackground) {
					if (!(co_await dispatcher)) co_return;

					// 等待时源窗口重新回到前台了应放弃后续操作
					if (runId != ScalingWindow::RunId() || _srcTracker.IsFocused()) {
						co_return;
					}
				}

				for (int i = 0; i < 10; ++i) {
					HDWP hDwp = BeginDeferWindowPos(isForeMovable ? 2 : 3);

					// 改变置顶状态
					hDwp = DeferWindowPos(hDwp, Handle(), HWND_NOTOPMOST,
						0, 0, 0, 0, SWP_NO_ACTIVATE_MOVE_SIZE);

					// 将缩放窗口恰好置于源窗口前
					if (isForeMovable) {
						// 这个方式没有中间状态，但会导致源窗口遮挡前台窗口，之后会手动将前台窗口移到顶部
						hDwp = DeferWindowPos(hDwp, Handle(), _srcTracker.Handle(),
							0, 0, 0, 0, SWP_NO_ACTIVATE_MOVE_SIZE);
					} else {
						// 这个方式不会移动源窗口，但有中间状态。如果前台窗口 IL 更高，这是唯一的办法
						hDwp = DeferWindowPos(hDwp, Handle(), _srcTracker.Handle(),
							0, 0, 0, 0, SWP_NO_ACTIVATE_MOVE_SIZE | SWP_NOOWNERZORDER);
						hDwp = DeferWindowPos(hDwp, _srcTracker.Handle(), Handle(),
							0, 0, 0, 0, SWP_NO_ACTIVATE_MOVE_SIZE | SWP_NOOWNERZORDER);
					}

					EndDeferWindowPos(hDwp);

					// 确保缩放窗口刚好在源窗口前
					if (IsTopmostWindow(Handle()) == newTopmost &&
						GetWindow(_srcTracker.Handle(), GW_HWNDPREV) == Handle()) {
						break;
					}
				}

				if (isForeMovable && hwndFore && GetForegroundWindow() == hwndFore) {
					SetWindowPos(hwndFore, HWND_TOP, 0, 0, 0, 0, SWP_NO_ACTIVATE_MOVE_SIZE);
				}
			}
		}
	}

	if (_srcTracker.IsFocused()) {
		PostMessage(HWND_BROADCAST, WM_MAGPIE_SCALINGCHANGED, 1, (LPARAM)Handle());
	} else {
		// lParam 传 1 表示转到后台而非结束缩放
		PostMessage(HWND_BROADCAST, WM_MAGPIE_SCALINGCHANGED, 0, 1);
	}
}

bool ScalingWindow::_CalcTopmostState() const noexcept {
	// 源窗口置顶时缩放窗口必须置顶
	if (IsTopmostWindow(_srcTracker.Handle())) {
		return true;
	}

	// 源窗口位于前台时一般将缩放窗口置顶，这是为了防止有些窗口突破 OS 维护的所有者关系
	// 顺序，如 GH#1232。一个例外是源窗口有弹窗时缩放窗口应在弹窗下方，除了常规弹窗，还
	// 应检查模拟模态弹窗（见 ScalingService.cpp 的 IsPopupWindow）。
	return !_options.IsTopmostDisabled() &&
		_srcTracker.IsFocused() &&
		!GetWindow(_srcTracker.Handle(), GW_ENABLEDPOPUP) &&
		IsWindowEnabled(_srcTracker.Handle());
}

bool ScalingWindow::_IsBorderless() const noexcept {
	assert(_options.IsWindowedMode());

	const SrcWindowKind srcWindowKind = _srcTracker.WindowKind();
	// NoBorder: Win11 中这类窗口有着特殊的边框，因此和 Win10 的处理方式相同。
	// NoNativeFrame: Win11 中实现为无标题栏并隐藏边框。
	return srcWindowKind == SrcWindowKind::NoBorder || 
		(srcWindowKind == SrcWindowKind::NoNativeFrame && Win32Helper::GetOSVersion().IsWin10());
}

void ScalingWindow::_UpdateRendererRect() noexcept {
	RECT oldRendererRect = _rendererRect;

	if (_options.IsWindowedMode()) {
		_rendererRect = _CalcWindowedRendererRect();
	} else {
		_rendererRect = _windowRect;
	}

	if (_rendererRect == oldRendererRect) {
		return;
	}

	const bool resized = Win32Helper::GetSizeOfRect(_rendererRect) !=
		Win32Helper::GetSizeOfRect(oldRendererRect);

	// 全屏模式缩放时不移动源窗口，因为我们不限制最小尺寸，而且源窗口可能处于最大化或全屏状态
	if (_options.IsWindowedMode() && !_options.IsStreamingInput() && !_options.preserveSourcePlacement &&
		!_isMovingDueToSrcMoved && !_srcTracker.IsMoving()) {
		// 确保源窗口中心点和缩放窗口中心点相同。应先移动源窗口，因为之后需要调整光标位置
		const RECT& srcRect = _srcTracker.WindowRect();
		const int offsetX = (_windowRect.left + _windowRect.right - srcRect.left - srcRect.right) / 2;
		const int offsetY = (_windowRect.top + _windowRect.bottom - srcRect.top - srcRect.bottom) / 2;
		if (!_srcTracker.Move(offsetX, offsetY, _isResizingOrMoving)) {
			Logger::Get().Error("SrcTracker::Move 失败");
			_DelayedStop();
			return;
		}

		_cursorManager->OnSrcRectChanged();
	}

	if (_hwndRenderer == Handle()) {
		if (resized) {
			// 为了平滑调整窗口尺寸，渲染所在窗口需要在 WM_NCCALCSIZE 中
			// 更新渲染尺寸。
			_ResizeRenderer();
		} else {
			_MoveRenderer();
		}
	} else {
		// 渲染口过程将在 WM_NCCALCSIZE 中更新渲染尺寸
		SetWindowPos(
			_hwndRenderer,
			NULL,
			_nonTopBorderThicknessInClient,
			_topBorderThicknessInClient,
			_rendererRect.right - _rendererRect.left,
			_rendererRect.bottom - _rendererRect.top,
			SWP_NOACTIVATE | SWP_NOCOPYBITS | SWP_NOZORDER | (resized ? 0 : SWP_NOSIZE)
		);
	}
}

// OS 有类似的机制，但我们很少能触发，只能自己处理。参考自
// https://github.com/Blinue/nt5src/blob/daad8a087a4e75422ec96b7911f1df4669989611/Source/XPSP1/NT/windows/core/ntuser/kernel/movesize.c#L592
bool ScalingWindow::_EnsureCaptionVisibleOnScreen() noexcept {
	struct EnumData {
		RECT windowRect;
		bool captionVisible;
	} data{ _windowRect, false };

	static const auto enumMonitorProc = [](HMONITOR hMon, HDC, LPRECT, LPARAM lParam) {
		EnumData& data = *(EnumData*)lParam;

		// 使用工作矩形而不是屏幕矩形
		MONITORINFO mi{ .cbSize = sizeof(mi) };
		if (!GetMonitorInfo(hMon, &mi)) {
			return TRUE;
		}

		if (Win32Helper::IsRectOverlap(data.windowRect, mi.rcWork) && data.windowRect.top >= mi.rcWork.top) {
			data.captionVisible = true;
			return FALSE;
		} else {
			return TRUE;
		}
	};

	EnumDisplayMonitors(NULL, NULL, enumMonitorProc, (LPARAM)&data);

	if (data.captionVisible) {
		return false;
	}

	// 调整位置使得标题栏可见
	HMONITOR hMon = MonitorFromWindow(Handle(), MONITOR_DEFAULTTONEAREST);
	MONITORINFO mi{ .cbSize = sizeof(mi) };
	if (!GetMonitorInfo(hMon, &mi)) {
		Logger::Get().Win32Error("GetMonitorInfo 失败");
		return false;
	}

	// 为了避免光标位置跳跃应等待渲染而且不要使用 SWP_NOSENDCHANGING
	_shouldWaitForGpu = true;
	bool result = SetWindowPos(
		Handle(),
		NULL,
		_windowRect.left, mi.rcWork.top, 0, 0,
		SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOREDRAW | SWP_NOSIZE
	);
	_shouldWaitForGpu = false;
	return result;
}

void ScalingWindow::_UpdateWindowRectFromWindowPos(const WINDOWPOS& windowPos) noexcept {
	assert((windowPos.flags & (SWP_NOSIZE | SWP_NOMOVE)) != (SWP_NOSIZE | SWP_NOMOVE));

	if (windowPos.flags & SWP_NOSIZE) {
		const LONG offsetX = windowPos.x - _windowRect.left;
		const LONG offsetY = windowPos.y - _windowRect.top;
		_windowRect.left = windowPos.x;
		_windowRect.top = windowPos.y;
		_windowRect.right += offsetX;
		_windowRect.bottom += offsetY;
	} else if (windowPos.flags & SWP_NOMOVE) {
		_windowRect.right = _windowRect.left + windowPos.cx;
		_windowRect.bottom = _windowRect.top + windowPos.cy;
	} else {
		_windowRect.left = windowPos.x;
		_windowRect.top = windowPos.y;
		_windowRect.right = windowPos.x + windowPos.cx;
		_windowRect.bottom = windowPos.y + windowPos.cy;
	}
}

void ScalingWindow::_BeginPlayerDrag(int handle, const POINTER_INFO* contact) noexcept {
	if (_options.playerView != VnPlayerView::Window || !_options.isolatedCapture || !_CanShowGameOverlay()) return;
	// The grip and the output share a message loop. Read the event's screen
	// coordinates before changing capture, even if later motion is queued.
	const DWORD mousePosition = contact ? 0 : GetMessagePos();
	const POINT cursor = contact ? contact->ptPixelLocation :
		POINT{GET_X_LPARAM(mousePosition), GET_Y_LPARAM(mousePosition)};
	MONITORINFO monitor{ .cbSize = sizeof(monitor) };
	if (handle != HTCAPTION && !GetMonitorInfoW(MonitorFromWindow(Handle(), MONITOR_DEFAULTTONEAREST), &monitor)) return;
	_EndPlayerDrag();
	if (!contact && !SetTimer(Handle(), PlayerDragTimer, handle == HTCAPTION ? 16 : 48, nullptr)) return;
	_projectionPress = 0;
	// This starts inside our own button-down handler. Background AppContainer
	// windows can receive that event while global asynchronous button state is unavailable.
	_playerDrag = PlayerDrag{handle, cursor, _windowRect, monitor.rcWork, !contact && GetAsyncKeyState(VK_LBUTTON) < 0,
		contact ? std::optional(contact->pointerId) : std::nullopt};
	// While the grip owns the press, the mouse can run ahead of its moving
	// window. Do not let game hover reclaim and remap that desktop pointer.
	if (IsMovingPlayerWindow()) _projectedInput.Cancel(true);
	_projectedInput.SetSourceAppearance(SourceAppearanceRequest::Conceal);
	if (_playerDrag && !contact) SetCapture(Handle());
}

void ScalingWindow::_HandleGripPointer(UINT message, UINT32 id, bool onGrip) noexcept {
	const bool moving = _playerDrag && _playerDrag->pointer == id;
	POINTER_INFO info{};
	if (message == WM_POINTERCAPTURECHANGED || !GetPointerInfo(id, &info) || (info.pointerFlags & POINTER_FLAG_CANCELED)) {
		if (moving) _EndPlayerDrag();
		return;
	}
	if (info.pointerType != PT_TOUCH && info.pointerType != PT_PEN) return;
	if (message == WM_POINTERDOWN) {
		if (_playerDrag && _playerDrag->pointer) _EndPlayerDrag();
		const UINT button = info.pointerType == PT_TOUCH ? POINTER_FLAG_INCONTACT : POINTER_FLAG_FIRSTBUTTON;
		if (onGrip && !_playerDrag && (info.pointerFlags & POINTER_FLAG_PRIMARY) && (info.pointerFlags & button))
			_BeginPlayerDrag(HTCAPTION, &info);
	} else if (moving && (message == WM_POINTERUPDATE || message == WM_POINTERUP)) {
		_UpdatePlayerDrag(message == WM_POINTERUP, &info.ptPixelLocation);
	}
}

void ScalingWindow::_UsePlayerPicture(const RECT& picture, bool touch) noexcept {
	if (_options.playerView == VnPlayerView::Companion) _playerToolbar.Reveal(picture, touch);
	else if (_projectedInput.Available() && !touch) return;
	else if (touch) SendMessageW(Handle(), VnPlayerToolbar::TouchCommandMessage, WORD(VnToolbarAction::NativeInputFallback), 0);
	else _ChangePlayerView(VnPlayerView::Native);
}

void ScalingWindow::_RevealPlayerToolbarForHover(POINT point) noexcept {
	if (!_renderer || _isFirstFrame || _alignedStopPending || _playerDrag || _projectedInput.BlocksToolbarHover() ||
		!IsWindowVisible(Handle())) return;
	const RECT& picture = _renderer->DestRect();
	if (!_playerToolbar.CanRevealAt(point, picture)) return;
	// A projected game's native input point can be underneath the toolbar.
	if (const auto displayed = _projectedInput.DisplayPosition(); displayed &&
		(displayed->x != point.x || displayed->y != point.y)) return;
	bool gameHasCapture = false;
	if (_CanShowGameOverlay(&gameHasCapture) && !gameHasCapture && !_projectedInput.UpdateGamePointerLock()) {
		_playerToolbar.Reveal(picture);
	}
}

bool ScalingWindow::_HandleProjectedMouse(UINT msg, WPARAM wp, LPARAM lp) noexcept {
	if (msg == WM_POINTERWHEEL || msg == WM_POINTERHWHEEL || msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) {
		return _renderer && !_isFirstFrame && !_playerDrag && _CanShowGameOverlay() &&
			_projectedInput.Handle(Handle(),msg,wp,lp);
	}
	const UINT32 id = GET_POINTERID_WPARAM(wp);
	const bool edging = _edgePress && _edgePress->pointer == id;
	const bool resizing = _playerDrag && _playerDrag->pointer == id && _playerDrag->handle != HTCAPTION;
	POINTER_INFO info{};
	if (msg == WM_POINTERCAPTURECHANGED || !GetPointerInfo(id,&info) || (info.pointerFlags & POINTER_FLAG_CANCELED)) {
		if (edging || resizing) {
			_projectedInput.DiscardPress(id);
			_EndPlayerDrag();
			return true;
		}
		if (msg == WM_POINTERCAPTURECHANGED && _projectedInput.Tracking())
			return _projectedInput.Handle(Handle(),msg,wp,lp);
		return false;
	}
	if (info.pointerType != PT_MOUSE || info.hwndTarget != Handle() || !_renderer || _isFirstFrame) return false;
	if (!_CanShowGameOverlay()) {
		if (edging || resizing) { _projectedInput.DiscardPress(id); _EndPlayerDrag(); }
		return false;
	}
	const POINT at = info.ptPixelLocation;
	const bool up = msg == WM_POINTERUP || info.ButtonChangeType == POINTER_CHANGE_FIRSTBUTTON_UP;
	if (resizing) {
		if (msg == WM_POINTERUPDATE || up) _UpdatePlayerDrag(up,&at);
		return true;
	}
	if (_playerDrag) return false;
	if ((msg == WM_POINTERUPDATE || msg == WM_POINTERENTER) &&
		info.ButtonChangeType == POINTER_CHANGE_NONE && !(info.pointerFlags & POINTER_FLAG_INCONTACT)) {
		_RevealPlayerToolbarForHover(at);
	}
	if (edging && (msg == WM_POINTERUPDATE || up)) {
		if (MovedBeyondTap(_edgePress->origin,at,_currentDpi,false)) {
			const EdgePress pressed = *_edgePress;
			_projectedInput.DiscardPress(id);
			// Absolute pointers can cross several pixels between messages.
			// Anchor the resize at the original down, including an up-only move.
			info.ptPixelLocation = pressed.origin;
			_BeginPlayerDrag(pressed.handle,&info);
			_edgePress.reset();
			_UpdatePlayerDrag(up,&at);
			return true;
		}
		if (up) _edgePress.reset();
	}
	if (msg == WM_POINTERDOWN && info.ButtonChangeType == POINTER_CHANGE_FIRSTBUTTON_DOWN) {
		const RECT& picture = _renderer->DestRect();
		// With a mouse, hovering opens the toolbar. A direct click on a game
		// button at the top center must reach the picture while the bar is hidden.
		if (_options.playerView == VnPlayerView::Window && PtInRect(&picture,at)) {
			const int edge = PlayerResizeHit(at,_windowRect,_currentDpi);
			if (edge >= HTLEFT && edge <= HTBOTTOMRIGHT) _edgePress = EdgePress{id,edge,at};
		}
	}
	return _projectedInput.Handle(Handle(),msg,wp,lp);
}

std::optional<LRESULT> ScalingWindow::HandlePlayerPointer(HWND receiver, UINT message, WPARAM wParam) noexcept {
	if (message == WM_POINTERACTIVATE) return PA_NOACTIVATE;
	if (receiver != Handle()) {
		// The transparent surface can own a real contact while the mouse
		// is parked at a game pixel. Leave out-of-contact positioning to
		// Windows. Only the owner of a down can complete the tap.
		if (message == WM_CANCELMODE) {
			_pictureTouch.Clear();
			return std::nullopt;
		}
		const auto id = GET_POINTERID_WPARAM(wParam);
		if (message == WM_POINTERDOWN) {
			POINTER_INPUT_TYPE type{};
			if (!GetPointerType(id, &type) || (type != PT_TOUCH && type != PT_PEN)) return std::nullopt;
		} else if (!_pictureTouch.Tracks(id)) return std::nullopt;
	}
	RECT picture{};
	VnTapTarget target{};
	if ((message == WM_POINTERDOWN || _pictureTouch.PressedWindow()) && !_isFirstFrame && _renderer && _CanShowGameOverlay()) {
		picture = _renderer->DestRect();
		target.source = _renderer->SrcRect();
		target.viewport = _srcTracker.InputViewportWindow();
		POINTER_INFO info{};
		if (target.viewport && GetPointerInfo(GET_POINTERID_WPARAM(wParam), &info)) {
			if (auto mapped = StreamingGeometry::MapPoint(info.ptPixelLocation, picture, target.source))
				target.control = _srcTracker.InputControlAt(*mapped);
		}
	}
	POINT at{};
	const auto result = _pictureTouch.Update(receiver, message, wParam, _currentDpi, picture, at, target);
	if (result == VnPointerTap::Result::Unhandled) return std::nullopt;
	if (message == WM_POINTERDOWN) {
		if (_pictureTouch.PressedWindow()) _projectedInput.TouchStarted(receiver);
		if (_playerDrag && _playerDrag->pointer && _playerDrag->pointer != GET_POINTERID_WPARAM(wParam)) _EndPlayerDrag();
		_projectionPress = 0;
		if (_pendingTouchAction) SendMessageW(Handle(), VnPlayerToolbar::TouchCommandMessage, 0, 0);
	}
	if (result == VnPointerTap::Result::Tapped && !_playerToolbar.RevealAt(at, picture, true)) {
		if (_projectedInput.Available()) _projectedInput.ContactTap(receiver, GET_POINTERID_WPARAM(wParam));
		else _UsePlayerPicture(picture, true);
	}
	return 0;
}

bool ScalingWindow::_HandlePlayerDragInput(UINT message, WPARAM buttons) noexcept {
	if (!_playerDrag || _playerDrag->pointer) return false;
	const bool released = message == WM_LBUTTONUP;
	if (!released && message != WM_MOUSEMOVE) return false;
	if (!released && !(buttons & MK_LBUTTON)) {
		_EndPlayerDrag();
	} else if (!released && !IsMovingPlayerWindow()) {
		_playerDrag->motionPending = true;
	} else if (released || !_playerDrag->globalButtonReadable) {
		const DWORD screen = GetMessagePos();
		const POINT position{GET_X_LPARAM(screen), GET_Y_LPARAM(screen)};
		_UpdatePlayerDrag(released, &position);
	} else if (GetAsyncKeyState(VK_LBUTTON) < 0) {
		// The fallback timer can already have followed newer physical motion.
		// Keep following the live cursor instead of replaying an older point.
		_UpdatePlayerDrag(false);
	}
	return true;
}

void ScalingWindow::_UpdatePlayerDrag(bool released, const POINT* position) noexcept {
	if (!_playerDrag) return;
	POINT cursor = position ? *position : POINT{};
	if (!IsWindowVisible(Handle()) || !_CanShowGameOverlay() || (!position && !GetPhysicalCursorPos(&cursor))) {
		_EndPlayerDrag();
		return;
	}
	const auto& gesture = *_playerDrag;
	const POINT delta{cursor.x - gesture.origin.x, cursor.y - gesture.origin.y};
	constexpr UINT moveFlags = SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER;
	if (IsMovingPlayerWindow()) {
		const RECT placed = MovePlayerByGrip(gesture.start, gesture.origin, cursor);
		if (placed.left != _windowRect.left || placed.top != _windowRect.top)
			SetWindowPos(Handle(), nullptr, placed.left, placed.top, 0, 0, moveFlags | SWP_NOSIZE);
	} else if (delta.x || delta.y || !EqualRect(&gesture.start, &_windowRect)) {
		const auto placed = PlacePlayerWindow(gesture.start, _srcTracker.SrcRect(), gesture.work, _currentDpi, gesture.handle, delta,
			_options.preferIntegerPlayerSize);
		if (placed && !EqualRect(&*placed, &_windowRect)) {
			const SIZE size = Win32Helper::GetSizeOfRect(*placed);
			const UINT flags = moveFlags | (size == Win32Helper::GetSizeOfRect(_windowRect) ? SWP_NOSIZE : 0);
			SetWindowPos(Handle(), nullptr, placed->left, placed->top, size.cx, size.cy, flags);
		}
	}
	if (released) _EndPlayerDrag();
}

void ScalingWindow::_EndPlayerDrag() noexcept {
	_edgePress.reset();
	if (!_playerDrag) return;
	const bool usedGrip = IsMovingPlayerWindow();
	const bool moved = !EqualRect(&_playerDrag->start, &_windowRect);
	if (moved) _RememberPlayerPlacement(MonitorFromRect(&_windowRect, MONITOR_DEFAULTTONEAREST));
	_playerDrag.reset();
	KillTimer(Handle(), PlayerDragTimer);
	if (GetCapture() == Handle()) ReleaseCapture();
	if (usedGrip && _renderer && IsWindowVisible(Handle()) && _CanShowGameOverlay())
		_projectedInput.UpdateRelay();
	if (usedGrip && moved) PostMessage(HWND_BROADCAST, WM_MAGPIE_SCALINGCHANGED, 2, (LPARAM)Handle());
}

void ScalingWindow::_RememberPlayerPlacement(HMONITOR display) noexcept {
	MONITORINFOEXW monitor{};
	monitor.cbSize = sizeof(monitor);
	if (GetMonitorInfoW(display, &monitor)) _playerWindowPlacement = PlayerPlacement{_windowRect, monitor.rcWork, display, monitor.szDevice};
}

bool ScalingWindow::_CanShowGameOverlay(bool* gameHasCapture) const noexcept {
	const HWND source = _srcTracker.Handle();
	if (!_srcTracker.ViewportInputReady() || IsIconic(source) || !IsWindowEnabled(source)) return false;
	if (!_options.isolatedCapture) return true;
	if (!_srcTracker.IsFocused() || GetForegroundWindow() != source) return false;
	// Win32 menus live in separate windows and are absent from a WGC game frame.
	const DWORD tid = GetWindowThreadProcessId(source, nullptr);
	const DWORD drawing = _srcTracker.InputViewportThread();
	const DWORD queues[] = {tid,drawing == tid ? 0 : drawing};
	constexpr DWORD menuFlags = GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE;
	for (const DWORD queue : queues) {
		GUITHREADINFO gui{ .cbSize = sizeof(GUITHREADINFO) };
		if (!queue || !GetGUIThreadInfo(queue,&gui)) continue;
		if (gui.flags & menuFlags) return false;
		if (gameHasCapture && _srcTracker.OwnsInputWindow(gui.hwndCapture)) *gameHasCapture = true;
	}
	return true;
}

VnProjection ScalingWindow::InputProjection() const noexcept {
	return {_renderer->DestRect(), _srcTracker.SrcRect(), _srcTracker.InputViewportWindow()};
}

void ScalingWindow::_AttachPlayerInput() noexcept {
	_projectedInput.Detach();
	RemovePropW(Handle(),L"VN.ProjectedInput");
	if (!_options.isolatedCapture || _directFullscreenInput ||
		(_options.playerView != VnPlayerView::Window && _options.playerView != VnPlayerView::Fullscreen)) return;
	_projectedInput.Attach(Handle());
	if (_projectedInput.Available()) SetPropW(Handle(),L"VN.ProjectedInput",reinterpret_cast<HANDLE>(1));
}

bool ScalingWindow::_GuardPlayerSource() const noexcept {
	return _options.isolatedCapture && _options.playerView == VnPlayerView::Window;
}

bool ScalingWindow::_PreparePlayerSource() noexcept {
	const HWND player = Handle();
	const auto state = _projectedInput.GetSourceAppearance();
	const auto cover = CoverPlayerSource(_windowRect, _srcTracker.WindowFrameRect(), _currentDpi);
	const bool covered = cover && *cover == _windowRect;
	if (covered || state == SourceAppearanceState::Concealed) {
		_sourceAppearanceDeadline = 0;
		_projectedInput.SetSourceAppearance(covered && !_playerDrag ?
			SourceAppearanceRequest::Prepare : SourceAppearanceRequest::Conceal);
		return true;
	}

	_projectedInput.SetSourceAppearance(SourceAppearanceRequest::Conceal);
	const auto now = GetTickCount64();
	if (!_sourceAppearanceDeadline) _sourceAppearanceDeadline = now + 450;
	const bool waiting = state != SourceAppearanceState::Unavailable && now < _sourceAppearanceDeadline;
	const bool shown = IsWindowVisible(player);
	if (!shown && waiting) return false;
	if (cover) {
		// This only relocates our picture. Keep the source's position and size.
		const auto old = std::exchange(_isMovingDueToSrcMoved, true);
		const bool moved = SetWindowPos(player, nullptr, cover->left, cover->top, 0, 0,
			SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
		_isMovingDueToSrcMoved = old;
		if (moved && _windowRect == *cover) {
			_sourceAppearanceDeadline = 0;
			_projectedInput.SetSourceAppearance(_playerDrag ?
				SourceAppearanceRequest::Conceal : SourceAppearanceRequest::Prepare);
			return true;
		}
	}
	if (shown) _HideGameOverlay();
	if (!waiting) {
		ShowError(ScalingError::SourceWindowCannotBeHidden);
		_DelayedStop();
	}
	return false;
}

void ScalingWindow::_HideGameOverlay() noexcept {
	const HWND overlay = Handle();
	_projectedInput.Cancel();
	_gameFrame.Hide();
	_playerToolbar.Hide();
	if (GetWindowStyle(overlay) & WS_VISIBLE)
		SetWindowPos(overlay, nullptr, 0, 0, 0, 0, SWP_HIDEWINDOW | SWP_NO_ACTIVATE_MOVE_SIZE | SWP_NOZORDER);
	if (_pendingTouchAction) {
		KillTimer(overlay, TouchActionTimer);
		_pendingTouchAction.reset();
	}
	_EndPlayerDrag();
	_projectionPress = 0;
	_pictureTouch.Clear();
}

void ScalingWindow::_SetGameOverlayVisible(bool visible) noexcept {
	const HWND overlay = Handle();
	if (!visible) {
		_HideGameOverlay();
		_sourceAppearanceDeadline = 0;
		// Withdraw the picture before handing the original appearance back.
		_projectedInput.SetSourceAppearance(SourceAppearanceRequest::Release);
		return;
	}

	if (_GuardPlayerSource()) {
		if (!_PreparePlayerSource()) return;
		_gameFrame.Hide();
	} else if (_options.isolatedCapture && _options.playerView != VnPlayerView::None) {
		_gameFrame.Update(overlay, _srcTracker.PlayerTitleRect(), _windowRect);
	}
	if (GetWindowStyle(overlay) & WS_VISIBLE) return;

	if (_options.isolatedCapture) {
		// The hidden player is created in the topmost group. Showing it in place
		// keeps the game foreground, including after a countdown started by the UI.
		UINT flags = SWP_SHOWWINDOW | SWP_NO_ACTIVATE_MOVE_SIZE | SWP_NOOWNERZORDER;
		if (IsTopmostWindow(overlay)) flags |= SWP_NOZORDER;
		if (!SetWindowPos(overlay, HWND_TOPMOST, 0, 0, 0, 0, flags)) {
			Logger::Get().Win32Warn("Could not show the isolated player window");
			return;
		}
		if (IsWindowVisible(overlay)) {
			SetPropW(overlay, L"VN.PresentationReady", _srcTracker.Handle());
			if (_options.feedback) _options.feedback->Presented(overlay);
		}
		return;
	}

	// CreateWindowEx inserts a newly owned window at the top of its band, even over
	// unrelated applications. Show immediately above the game and leave its owner in place.
	const HWND source = _srcTracker.Handle();
	HWND predecessor = GetWindow(source, GW_HWNDPREV);
	UINT flags = SWP_SHOWWINDOW | SWP_NO_ACTIVATE_MOVE_SIZE | SWP_NOOWNERZORDER;
	if (predecessor == overlay) {
		flags |= SWP_NOZORDER;
	} else if (!predecessor || (!IsTopmostWindow(source) && IsTopmostWindow(predecessor))) {
		predecessor = IsTopmostWindow(source) ? HWND_TOPMOST : HWND_TOP;
	}
	SetWindowPos(overlay, predecessor, 0, 0, 0, 0, flags);
}

void ScalingWindow::_DelayedStop(bool onSrcHung, bool onSrcRepositioning) noexcept {
	if (_options.IsGameOverlay()) {
		if (std::exchange(_alignedStopPending, true)) {
			return;
		}
		_SetGameOverlayVisible(false);
	}
	if (!onSrcHung && !_options.IsGameOverlay()) {
		const HWND hwndSrc = _srcTracker.Handle();
		if (IsTopmostWindow(Handle()) && !(IsWindow(hwndSrc) && Win32Helper::IsWindowHung(hwndSrc))) {
			// 提前取消置顶，这样销毁时出现问题不会影响和桌面环境交互
			SetWindowPos(Handle(), HWND_NOTOPMOST, 0, 0, 0, 0,
				SWP_NO_ACTIVATE_MOVE_SIZE | SWP_NOOWNERZORDER);
		}
	}

	// 延迟销毁可以避免中间状态
	_dispatcher.TryEnqueue([runId(RunId()), onSrcRepositioning]() {
		if (runId == RunId()) {
			if (onSrcRepositioning) {
				ScalingWindow::Get()._isSrcRepositioning = true;
				ScalingWindow::Get().Destroy();
			} else {
				ScalingWindow::Get().Stop();
			}
		}
	});
}

}
