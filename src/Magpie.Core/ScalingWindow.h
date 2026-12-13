#pragma once
#include "BaseWindow.h"
#include "CaptureSnapshot.h"
#include "KeepScreenOnHelper.h"
#include "ScalingOptions.h"
#include "ScalingRuntime.h"
#include "Singleton.h"
#include "SrcTracker.h"
#include "StreamingInput.h"
#include "VnGameFrame.h"
#include "VnProjectedInput.h"
#include "VnProjection.h"
#include "VnPlayerToolbar.h"

namespace Magpie {

class CursorManager;

class ScalingWindow final : public BaseWindow<ScalingWindow>, public Singleton<ScalingWindow> {
	using base_type = BaseWindow<ScalingWindow>;
	friend base_type;
	friend Singleton<ScalingWindow>;
	friend ScalingRuntime;

public:
	// 用于检查当前缩放是否结束
	static uint32_t RunId() noexcept {
		return _runId.load(std::memory_order_relaxed);
	}

	static void Dispatcher(const winrt::DispatcherQueue& value) noexcept {
		_dispatcher = value;
	}

	static const winrt::DispatcherQueue& Dispatcher() noexcept {
		return _dispatcher;
	}

	void Start(HWND hwndSrc, ScalingOptions&& options) noexcept;

	void Stop() noexcept;

	void ToggleScaling(bool isWindowedMode) noexcept;

	void SwitchToolbarState() noexcept;
	void SetPlayerAppearance(VnPlayerAppearance appearance) noexcept;
	HWND VisiblePlayerToolbar() const noexcept { return _playerToolbar.VisibleWindow(); }
	RECT PlayerToolbarRevealArea(const RECT& image) const noexcept { return _playerToolbar.RevealArea(image); }
	bool PlayerToolbarCanRevealAt(POINT cursor, const RECT& image) const noexcept { return _playerToolbar.CanRevealAt(cursor, image); }
	bool IsMovingPlayerWindow() const noexcept { return _playerDrag && _playerDrag->handle == HTCAPTION; }

	void TakeScreenshot() noexcept;
	void OnPlayerScreenshotFinished(bool saved) noexcept { _playerToolbar.ScreenshotFinished(saved); }
	void CaptureSourceSnapshot(CaptureSnapshotCallback callback) noexcept;
	void ToggleComparison(ComparisonViewCallback callback) noexcept;

	void Render() noexcept;

	const RECT& RendererRect() const noexcept {
		return _rendererRect;
	}

	const ScalingOptions& Options() const noexcept {
		return _options;
	}

	class SrcTracker& SrcTracker() noexcept {
		return _srcTracker;
	}

	const class SrcTracker& SrcTracker() const noexcept {
		return _srcTracker;
	}

	VnProjection InputProjection() const noexcept;
	std::optional<LRESULT> HandlePlayerPointer(HWND receiver, UINT message, WPARAM wParam) noexcept;

	class Renderer& Renderer() noexcept {
		return *_renderer;
	}

	const class Renderer& Renderer() const noexcept {
		return *_renderer;
	}

	class CursorManager& CursorManager() noexcept {
		return *_cursorManager;
	}

	const class CursorManager& CursorManager() const noexcept {
		return *_cursorManager;
	}

	bool IsSrcRepositioning() const noexcept {
		return _isSrcRepositioning;
	}

	void RestartAfterSrcRepositioned() noexcept;

	void CleanAfterSrcRepositioned() noexcept;

	bool IsResizingOrMoving() const noexcept {
		return _isResizingOrMoving;
	}

	void ShowToast(std::wstring_view title, std::wstring_view msg) const noexcept {
		_options.showToast(Handle(), title, msg);
	}

	void ShowToast(std::wstring_view msg) const noexcept {
		ShowToast({}, msg);
	}

	void ShowError(ScalingError error) const noexcept {
		if (_options.feedback) _options.feedback->Failed(error);
		_options.showError(_srcTracker.Handle(), error);
	}

protected:
	LRESULT _MessageHandler(UINT msg, WPARAM wParam, LPARAM lParam) noexcept;

private:
	ScalingWindow() noexcept;
	~ScalingWindow() noexcept;

	ScalingError _StartImpl(HWND hwndSrc) noexcept;
	void _StartWithCurrentOptions(HWND hwndSrc) noexcept;

	bool _RouteStreamingInput(HWND hwndPreview, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;
	static LRESULT CALLBACK _StreamingWheelHook(int action, WPARAM message, LPARAM parameters) noexcept;

	// 确保渲染窗口长宽比不变，且限制最小和最大尺寸。必须提供 width 和 height 之一，另一个
	// 应为 0。如果 isRendererSize 为真，传入的 width 和 height 为渲染矩形尺寸，否则为缩
	// 放窗口尺寸。返回时 width 和 height 是新的缩放窗口尺寸。
	bool _CalcWindowedScalingWindowSize(int& width, int& height, bool isRendererSize, uint32_t dpi = 0) const noexcept;

	RECT _CalcWindowedRendererRect() const noexcept;

	ScalingError _CalcFullscreenRendererRect(uint32_t& monitorCount) noexcept;
	std::optional<RECT> _FindCompanionRect(const RECT* existing = nullptr) const noexcept;
	bool _FollowMovedPlayer(const RECT& previousWindow) noexcept;
	ScalingError _CalcPlayerProjectionRect(bool followSource, VnPlayerView& view, RECT& result) noexcept;

	SIZE _AdjustFullscreenWindowSize(SIZE size, uint32_t dpi = 0) const noexcept;

	ScalingError _InitialMoveSrcWindowInFullscreen() noexcept;

	void _Show() noexcept;

	bool _UpdateSrcState(
		bool& isSrcRepositioning,
		bool& srcFocusedChanged
	) noexcept;

	bool _CheckForegroundFor3DGameMode(HWND hwndFore) const noexcept;

	void _SetWindowProps() const noexcept;

	void _UpdateWindowProps() const noexcept;

	void _UpdateTouchProps(const RECT& srcRect) const noexcept;

	void _RemoveWindowProps() const noexcept;

	static LRESULT CALLBACK _RendererWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

	void _ResizeRenderer() noexcept;

	void _MoveRenderer() noexcept;

	static LRESULT CALLBACK _BorderHelperWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

	void _CreateBorderHelperWindows() noexcept;

	void _RepostionBorderHelperWindows() noexcept;

	RECT _CalcSrcTouchRect() const noexcept;

	void _UpdateTouchHoleWindows(bool onInit) noexcept;

	void _UpdateFrameMargins() const noexcept;

	winrt::fire_and_forget _UpdateFocusStateAsync() noexcept;

	bool _CalcTopmostState() const noexcept;

	bool _IsBorderless() const noexcept;

	void _UpdateRendererRect() noexcept;

	bool _EnsureCaptionVisibleOnScreen() noexcept;

	void _UpdateWindowRectFromWindowPos(const WINDOWPOS& windowPos) noexcept;

	bool _CanShowGameOverlay(bool* gameHasCapture = nullptr) const noexcept;
	void _ChangePlayerView(VnPlayerView view) noexcept;
	void _UsePlayerPicture(const RECT& picture, bool touch = false) noexcept;
	void _RevealPlayerToolbarForHover(POINT point) noexcept;
	bool _HandleProjectedMouse(UINT message, WPARAM wParam, LPARAM lParam) noexcept;
	void _BeginPlayerDrag(int handle, const POINTER_INFO* contact = nullptr) noexcept;
	void _UpdatePlayerDrag(bool released, const POINT* position = nullptr) noexcept;
	void _HandleGripPointer(UINT message, UINT32 id, bool onGrip) noexcept;
	bool _HandlePlayerDragInput(UINT message, WPARAM buttons) noexcept;
	void _EndPlayerDrag() noexcept;
	void _RememberPlayerPlacement(HMONITOR display) noexcept;

	void _SetGameOverlayVisible(bool visible) noexcept;
	void _HideGameOverlay() noexcept;
	bool _GuardPlayerSource() const noexcept;
	bool _PreparePlayerSource() noexcept;
	void _AttachPlayerInput() noexcept;
	VnProjectedInput _projectedInput;
	ULONGLONG _sourceAppearanceDeadline = 0;

	void _DelayedStop(bool onSrcHung = false, bool onSrcRepositioning = false) noexcept;

	static inline std::atomic<uint32_t> _runId = 0;
	static inline winrt::DispatcherQueue _dispatcher{ nullptr };

	RECT _windowRect{};
	RECT _rendererRect{};
	HWND _hwndRenderer = NULL;

	uint32_t _currentDpi = USER_DEFAULT_SCREEN_DPI;
	uint32_t _topBorderThicknessInClient = 0;
	// Win11 中“无边框”窗口的边框在客户区内
	uint32_t _nonTopBorderThicknessInClient = 0;

	ScalingOptions _options;
	std::unique_ptr<class Renderer> _renderer;
	std::unique_ptr<class CursorManager> _cursorManager;
	StreamingInput _streamingInput;
	wil::unique_hhook _streamingWheelHook;

	class SrcTracker _srcTracker;

	KeepScreenOnHelper::Guard _keepScreenOnGuard;
	wil::unique_mutex_nothrow _exclModeMutex;

	std::array<wil::unique_hwnd, 4> _hwndResizeHelpers{};
	std::array<wil::unique_hwnd, 4> _hwndTouchHoles{};

	ScalingError _runtimeError = ScalingError::NoError;

	// 窗口缩放时切换到全屏缩放或最小化前保存尺寸供以后恢复
	LONG _lastWindowedRendererWidth = 0;
	VnPlayerView _lastPlayerProjection = VnPlayerView::Window;
	std::optional<VnPlayerView> _playerViewAfterRestart;
	bool _useCompanionWhenItFits = false;
	bool _directFullscreenInput = false;
	VnPlayerToolbar _playerToolbar;
	VnGameFrame _gameFrame;
	bool _playerToolbarPinned = false;
	UINT _projectionPress = 0;
	POINT _projectionPressOrigin{};
	VnPointerTap _pictureTouch;
	std::optional<VnToolbarAction> _pendingTouchAction;
	struct PlayerDrag {
		int handle;
		POINT origin;
		RECT start;
		RECT work;
		bool globalButtonReadable;
		std::optional<UINT32> pointer;
		bool motionPending = false;
	};
	std::optional<PlayerDrag> _playerDrag;
	struct EdgePress {
		UINT32 pointer;
		int handle;
		POINT origin;
	};
	std::optional<EdgePress> _edgePress;
	struct PlayerPlacement {
		RECT picture, work;
		HMONITOR display;
		std::wstring name;
	};
	std::optional<PlayerPlacement> _playerWindowPlacement;

	// 第一帧渲染完成后再显示
	bool _isFirstFrame = false;
	bool _isResizingOrMoving = false;
	// 用于区分调整大小和移动
	bool _isPreparingForResizing = false;
	bool _isMovingDueToSrcMoved = false;
	bool _shouldWaitForGpu = false;
	bool _areResizeHelperWindowsVisible = false;
	bool _isSrcRepositioning = false;
	bool _alignedStopPending = false;
};

}
