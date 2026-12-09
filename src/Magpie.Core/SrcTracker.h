#pragma once
#include "ScalingOptions.h"

namespace Magpie {

// 详细信息参见 https://github.com/Blinue/Magpie/pull/1071#issuecomment-2668398139
enum class SrcWindowKind {
	// 系统标题栏和边框，有阴影，左右下三边在窗口外调整大小，Win11 中有圆角
	Native,
	// 无标题栏，系统边框（上边框可能自绘），有阴影，左右下三边在窗口外调整大
	// 小，Win11 中有圆角
	NoTitleBar,
	// 无标题栏，是否有边框取决于 OS 版本（Win10 中不存在边框，Win11 中边框
	// 被绘制到客户区内），有阴影，在窗口内调整大小，Win11 中有圆角
	NoBorder,
	// 无标题栏、边框和阴影，在窗口内调整大小，Win11 中无圆角。可能自绘非客户区
	NoNativeFrame,
	// 无标题栏，系统边框但上边框较粗，有阴影，左右下三边在窗口外调整大小，Win11 中有圆角
	OnlyThickFrame
};

class SrcTracker {
public:
	SrcTracker() = default;

	// 防止意外复制
	SrcTracker(const SrcTracker&) = delete;
	SrcTracker(SrcTracker&&) = delete;

	ScalingError Set(HWND hWnd, const ScalingOptions& options, bool& isInvisibleOrMinimized) noexcept;

	bool UpdateState(
		HWND hwndFore,
		bool isWindowedMode,
		bool isResizingOrMoving,
		const SourceViewportResolver& resolveViewport,
		bool& isInvisibleOrMinimized,
		bool& focusedChanged,
		bool& rectChanged,
		bool& sizeChanged,
		bool& movingChanged,
		bool& sourceViewportMissing
	) noexcept;

	bool Move(int offsetX, int offsetY, bool async) noexcept;

	bool MoveOnEndResizeMove() noexcept;

	HWND Handle() const noexcept {
		return _hWnd;
	}

	const RECT& WindowRect() const noexcept {
		return _windowRect;
	}

	const RECT& WindowFrameRect() const noexcept {
		return _windowFrameRect;
	}

	const RECT& SrcRect() const noexcept {
		return _srcRect;
	}
	RECT PlayerTitleRect() const noexcept;
	const std::array<float, 4>& NormalizedCaptureBounds() const noexcept {
		return _normalizedCaptureBounds;
	}

	bool IsFocused() const noexcept {
		return _isFocused;
	}
	bool ViewportInputReady() const noexcept {
		return _viewportInputReady;
	}

	bool AlignedClientGeometryMatches() const noexcept;
	bool InputViewportMatches() const noexcept;
	HWND InputViewportWindow() const noexcept { return _viewportWindow; }
	DWORD InputViewportThread() const noexcept { return _viewportThread; }
	bool OwnsInputWindow(HWND window) const noexcept;
	HWND InputControlAt(POINT screen) const noexcept;
	bool TranslateCapturedClient(const RECT& previousWindow) noexcept;
	bool MatchesWindowThread() const noexcept;

	bool SetFocus() const noexcept;

	// IsMaximized 已定义为宏
	bool IsZoomed() const noexcept {
		return _isMaximized;
	}

	SrcWindowKind WindowKind() const noexcept {
		return _windowKind;
	}

	// 只在窗口模式缩放时有效
	bool IsMoving() const noexcept {
		return _isMoving;
	}

private:
	ScalingError _CalcSrcRect(
		const ScalingOptions& options,
		bool hasCustomNonclient,
		LONG borderThicknessInFrame
	) noexcept;

	HWND _hWnd = NULL;
	DWORD _sourceProcess = 0, _sourceThread = 0;
	RECT _windowRect{};
	RECT _windowFrameRect{};
	RECT _srcRect{};
	RECT _alignedClientRect{};
	std::optional<LONG> _menuCaptionHeight;
	UINT _alignedSourceDpi = 0;
	HMONITOR _captureMonitor = nullptr;
	std::array<float, 4> _normalizedCaptureBounds{ 0, 0, 1, 1 };
	RECT _viewportInWindow{};
	UINT _viewportDpi = 0;
	HWND _viewportWindow{};
	DWORD _viewportThread{}, _viewportProcess{};
	bool _viewportInputReady = true;
	bool _hasPlayerHeader = false;
	std::chrono::steady_clock::time_point _latestViewportCheck{};
	SrcWindowKind _windowKind = SrcWindowKind::Native;

	bool _isFocused = false;
	bool _isMaximized = false;
	bool _isMoving = false;
	bool _mayMoveSource = false;
};

}
