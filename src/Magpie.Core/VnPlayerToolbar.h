// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "ScalingOptions.h"
#include "VnPointerTap.h"
#include <array>
#include <optional>
#include <string>
#include <windows.h>

namespace Magpie {

enum class VnToolbarAction : WORD {
	Pin = 1, ToggleFullscreen, NativeInputFallback, Stop, Move, Performance, Screenshot, Minimize
};

class VnPlayerToolbar final {
public:
	static constexpr UINT CommandMessage = WM_APP + 0x632;
	static constexpr UINT DragInputMessage = WM_APP + 0x633;
	static constexpr UINT TouchCommandMessage = WM_APP + 0x634;
	static constexpr UINT GripPointerMessage = WM_APP + 0x635;
	static constexpr UINT HoverMessage = WM_APP + 0x636;
	static constexpr UINT_PTR TimerId = 0x632;

	void Attach(HWND output, VnPlayerView view, VnPlayerAppearance appearance, bool pinned, bool canMinimize) noexcept;
	void Detach() noexcept;
	void SetAppearance(VnPlayerAppearance appearance) noexcept;
	void Update(const RECT& image, bool visible, bool dragging, std::optional<POINT> displayPosition) noexcept;
	void Reposition(const RECT& image) noexcept;
	HWND VisibleWindow() const noexcept { return _window && IsWindowVisible(_window) ? _window : nullptr; }
	bool IsGrip(HWND window) const noexcept { return _grip && window == _grip; }
	RECT RevealArea(const RECT& image) const noexcept;
	bool CanRevealAt(POINT cursor, const RECT& image) const noexcept;
	bool RevealAt(POINT cursor, const RECT& image, bool touch = false) noexcept;
	void Reveal(const RECT& image, bool touch = false) noexcept;
	bool IsPinned() const noexcept { return _pinned; }
	void TogglePin() noexcept;
	bool PerformanceVisible() const noexcept { return _performanceVisible; }
	void TogglePerformance(const RECT& image) noexcept;
	void UpdateStats(uint32_t fps, SIZE source, SIZE output, uint32_t processingUs) noexcept;
	void ScreenshotFinished(bool saved) noexcept;
	void Hide() noexcept;

private:
	static LRESULT CALLBACK _WndProc(HWND, UINT, WPARAM, LPARAM) noexcept;
	static LRESULT CALLBACK _ButtonProc(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR) noexcept;
	LRESULT _Message(HWND, UINT, WPARAM, LPARAM) noexcept;
	const wchar_t* _Label(VnToolbarAction action) const noexcept;
	void _SetLabels() noexcept;
	void _RegisterTooltip(HWND tool) const noexcept;
	void _UpdateStatsText() noexcept;
	const wchar_t* _Text(const wchar_t* english, const wchar_t* simplifiedChinese,
		const wchar_t* traditionalChinese, const wchar_t* japanese) const noexcept;
	void _RefreshColors() noexcept;
	void _RefreshFont() noexcept;
	RECT _Bounds(const RECT& image) const noexcept;
	void _Show(const RECT& bounds) noexcept;
	void _Place(const RECT& bounds, bool shown) noexcept;
	void _FadeTo(BYTE target) noexcept;
	void _AdvanceFade() noexcept;
	void _SetOpacity(BYTE value) noexcept;
	void _Layout(HWND window, int width, int height) noexcept;
	void _Draw(const DRAWITEMSTRUCT& item) const noexcept;

	HWND _output = nullptr;
	HWND _window = nullptr;
	std::array<HWND, 6> _buttons{};
	HWND _grip = nullptr, _tooltip = nullptr, _fps = nullptr, _details = nullptr;
	HFONT _font = nullptr, _iconFont = nullptr;
	VnPointerTap _touch;
	UINT _dpi = USER_DEFAULT_SCREEN_DPI;
	VnPlayerView _view = VnPlayerView::None;
	VnPlayerAppearance _appearance;
	struct Colors { COLORREF background, text, hover, pressed, selectedText, stop, stopText; } _colors{};
	bool _pinned = false;
	bool _canMinimize = false;
	bool _performanceVisible = false, _screenshotSaved = false;
	uint32_t _lastFps = 0, _processingUs = 0;
	SIZE _sourceSize{}, _outputSize{};
	std::wstring _fpsText, _detailsText;
	bool _motion = false, _layered = false;
	BYTE _opacity = 0, _fadeFrom = 0, _fadeTo = 0;
	ULONGLONG _fadeStart = 0;
	ULONGLONG _lastInside = 0;
	ULONGLONG _touchVisibleUntil = 0, _screenshotFeedbackUntil = 0;
};

}
