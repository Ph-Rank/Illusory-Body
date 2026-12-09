// SPDX-License-Identifier: GPL-3.0-only
#undef NODRAWTEXT
#include "pch.h"
#include "VnPlayerToolbar.h"
#include "OverlayHelper.h"
#include "Win32Helper.h"
#include <commctrl.h>
#include <windowsx.h>

namespace Magpie {
namespace {
constexpr wchar_t ToolbarClass[] = L"VN_Upscaler_PlayerToolbar";
constexpr UINT_PTR FadeTimer = 1;
constexpr ULONG FadeMilliseconds = 125;
constexpr BYTE InitialRevealOpacity = 128;
constexpr int ToolbarHeight = 38;
constexpr int DetailsHeight = 46;
constexpr int ToolbarInset = 4;
constexpr int ActionWidth = 40;
constexpr int GripWidth = 32;
constexpr int FpsWidth = 72;
constexpr std::array Actions{ VnToolbarAction::Pin, VnToolbarAction::Performance, VnToolbarAction::Screenshot,
	VnToolbarAction::Minimize, VnToolbarAction::ToggleFullscreen, VnToolbarAction::Stop };
constexpr size_t LeftActionCount = 3;
constexpr int FpsId = 101, DetailsId = 102;

wchar_t ActionIcon(VnToolbarAction action, VnPlayerView view) noexcept {
	using Icon = OverlayHelper::SegoeIcons;
	switch (action) {
	case VnToolbarAction::Pin: return Icon::Pinned;
	case VnToolbarAction::Performance: return Icon::Diagnostic;
	case VnToolbarAction::Screenshot: return Icon::Camera;
	case VnToolbarAction::Minimize: return Icon::Remove;
	case VnToolbarAction::ToggleFullscreen: return view == VnPlayerView::Fullscreen ? Icon::Favicon : Icon::FullScreen;
	case VnToolbarAction::Stop: return Icon::Cancel;
	case VnToolbarAction::Move:
	case VnToolbarAction::NativeInputFallback: return 0;
	}
	return 0;
}
int Dip(int value, UINT dpi) noexcept { return MulDiv(value, dpi, USER_DEFAULT_SCREEN_DPI); }
}

void VnPlayerToolbar::Attach(HWND output, VnPlayerView view, VnPlayerAppearance appearance, bool pinned, bool canMinimize) noexcept {
	Detach();
	_output = output;
	_view = view;
	_appearance = appearance;
	_pinned = pinned;
	_canMinimize = canMinimize;
	_dpi = GetDpiForWindow(output);
	if (!_dpi) _dpi = USER_DEFAULT_SCREEN_DPI;
	_RefreshColors();
	static const ATOM cls = [] {
		WNDCLASSEXW wc{ .cbSize = sizeof(wc), .lpfnWndProc = _WndProc, .hInstance = wil::GetModuleInstanceHandle(),
			.hCursor = LoadCursorW(nullptr, IDC_ARROW), .lpszClassName = ToolbarClass };
		return RegisterClassExW(&wc);
	}();
	if (cls) {
		_window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, ToolbarClass,
			_Text(L"Upscaling toolbar", L"放大工具栏", L"放大工具列", L"拡大ツールバー"), WS_POPUP | WS_CLIPCHILDREN,
			0, 0, 0, 0, output, nullptr, wil::GetModuleInstanceHandle(), this);
	}
	if (_window) {
		_layered = true;
		_SetOpacity(0);
		SetTimer(output, TimerId, 100, nullptr);
	}
}

void VnPlayerToolbar::_RefreshColors() noexcept {
	HIGHCONTRASTW contrast{ .cbSize = sizeof(contrast) };
	const bool highContrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
		(contrast.dwFlags & HCF_HIGHCONTRASTON);
	BOOL animation = FALSE, reduceOverlay = FALSE;
	SystemParametersInfoW(SPI_GETDISABLEOVERLAPPEDCONTENT, 0, &reduceOverlay, 0);
	_motion = !highContrast && !reduceOverlay && SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animation, 0) && animation;
	if (highContrast) {
		const auto active = GetSysColor(COLOR_HIGHLIGHT), activeText = GetSysColor(COLOR_HIGHLIGHTTEXT);
		_colors = { GetSysColor(COLOR_BTNFACE), GetSysColor(COLOR_BTNTEXT), active, active, activeText, active, activeText };
	} else if (_appearance.dark) {
		_colors = { RGB(37, 37, 41), RGB(250, 250, 250), RGB(75, 78, 84), RGB(63, 65, 70),
			RGB(250, 250, 250), RGB(177, 43, 49), RGB(255, 255, 255) };
	} else {
		_colors = { RGB(249, 249, 249), RGB(25, 25, 25), RGB(229, 229, 229), RGB(216, 216, 216),
			RGB(25, 25, 25), RGB(167, 32, 46), RGB(255, 255, 255) };
	}
}

void VnPlayerToolbar::_RefreshFont() noexcept {
	NONCLIENTMETRICSW metrics{ .cbSize = sizeof(metrics) };
	if (!SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0, _dpi)) return;
	if (const HFONT font = CreateFontIndirectW(&metrics.lfMessageFont)) {
		if (_fps) SendMessageW(_fps, WM_SETFONT, WPARAM(font), FALSE);
		if (_details) SendMessageW(_details, WM_SETFONT, WPARAM(font), FALSE);
		if (_font) DeleteObject(_font);
		_font = font;
	}
	if (const HFONT iconFont = CreateFontW(-Dip(17, _dpi), 0, 0, 0, FW_NORMAL,
		FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
		DEFAULT_PITCH, L"Segoe MDL2 Assets")) {
		if (_iconFont) DeleteObject(_iconFont);
		_iconFont = iconFont;
	}
}

void VnPlayerToolbar::SetAppearance(VnPlayerAppearance appearance) noexcept {
	_appearance = appearance;
	_RefreshColors();
	if (!_window) return;
	SetWindowTextW(_window, _Text(L"Upscaling toolbar", L"放大工具栏", L"放大工具列", L"拡大ツールバー"));
	_SetLabels();
	_UpdateStatsText();
	RedrawWindow(_window, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

void VnPlayerToolbar::Detach() noexcept {
	_touch.Clear();
	if (_output) KillTimer(_output, TimerId);
	if (_window) DestroyWindow(_window);
	if (_font) DeleteObject(_font);
	if (_iconFont) DeleteObject(_iconFont);
	_font = _iconFont = nullptr;
	_output = _window = nullptr;
	_buttons = {};
	_grip = _tooltip = _fps = _details = nullptr;
	_lastInside = _touchVisibleUntil = _screenshotFeedbackUntil = 0;
	_performanceVisible = _screenshotSaved = false;
	_lastFps = _processingUs = 0;
	_sourceSize = _outputSize = {};
	_fpsText.clear();
	_detailsText.clear();
	_layered = false;
	_opacity = _fadeFrom = _fadeTo = 0;
}

RECT VnPlayerToolbar::_Bounds(const RECT& image) const noexcept {
	const int actionCount = int(Actions.size()) - !_canMinimize;
	const int preferredWidth = 2 * ToolbarInset + FpsWidth + actionCount * ActionWidth + (_grip ? GripWidth : 0);
	const LONG width = (std::min)(image.right - image.left, LONG(Dip(preferredWidth, _dpi)));
	const LONG left = image.left + (image.right - image.left - width) / 2;
	const int height = ToolbarHeight + (_performanceVisible ? DetailsHeight : 0);
	return { left, image.top, left + width, (std::min)(image.bottom, image.top + Dip(height, _dpi)) };
}

RECT VnPlayerToolbar::RevealArea(const RECT& image) const noexcept {
	return _window && !IsWindowVisible(_window) ? _Bounds(image) : RECT{};
}

bool VnPlayerToolbar::CanRevealAt(POINT cursor, const RECT& image) const noexcept {
	const RECT area = RevealArea(image);
	return PtInRect(&area, cursor) != FALSE;
}

bool VnPlayerToolbar::RevealAt(POINT cursor, const RECT& image, bool touch) noexcept {
	if (!CanRevealAt(cursor, image)) return false;
	Reveal(image, touch);
	return true;
}

void VnPlayerToolbar::Reveal(const RECT& image, bool touch) noexcept {
	if (!_window) return;
	_lastInside = GetTickCount64();
	if (touch) _touchVisibleUntil = _lastInside + 3500;
	_Show(_Bounds(image));
}

void VnPlayerToolbar::Update(const RECT& image, bool visible, bool dragging, std::optional<POINT> displayPosition) noexcept {
	if (!_window) return;
	if (!visible || IsRectEmpty(&image)) { Hide(); return; }
	const RECT bar = _Bounds(image);
	const auto now = GetTickCount64();
	// While a game sees the mapped mouse position, the player still sees the cursor on the picture.
	POINT cursor = displayPosition.value_or(POINT{});
	const bool hasCursor = displayPosition.has_value() || GetCursorPos(&cursor) != FALSE;
	if (IsWindowVisible(_window)) {
		if (_screenshotFeedbackUntil && now >= _screenshotFeedbackUntil) {
			_screenshotFeedbackUntil = 0;
			_UpdateStatsText();
		}
		RECT tolerance = bar;
		InflateRect(&tolerance, Dip(10, _dpi), Dip(10, _dpi));
		const HWND capture = GetCapture();
		if (dragging || (hasCursor && PtInRect(&tolerance, cursor)) || (capture && IsChild(_window, capture)) || _touch.PressedWindow())
			_lastInside = now;
		if (!_pinned && !_performanceVisible && now >= _touchVisibleUntil && now >= _screenshotFeedbackUntil &&
			now - _lastInside >= 450) _FadeTo(0);
		else _Show(bar);
	} else if (_pinned || _performanceVisible || (!dragging && hasCursor && PtInRect(&bar, cursor))) {
		_lastInside = now;
		_Show(bar);
	}
}

void VnPlayerToolbar::Hide() noexcept {
	if (HWND pressed = _touch.PressedWindow()) SendMessageW(pressed, BM_SETSTATE, FALSE, 0);
	_touch.Clear();
	if (_tooltip) SendMessageW(_tooltip, TTM_POP, 0, 0);
	if (_window && IsWindowVisible(_window)) {
		KillTimer(_window, FadeTimer);
		ShowWindow(_window, SW_HIDE);
	}
	_fadeFrom = _fadeTo = _opacity = 0;
	_lastInside = _touchVisibleUntil = _screenshotFeedbackUntil = 0;
}

void VnPlayerToolbar::Reposition(const RECT& image) noexcept {
	if (_window && IsWindowVisible(_window) && !IsRectEmpty(&image)) _Place(_Bounds(image), true);
}

void VnPlayerToolbar::_Show(const RECT& bounds) noexcept {
	const bool shown = IsWindowVisible(_window) != FALSE;
	if (!shown) _SetOpacity(_motion && _layered ? InitialRevealOpacity : 255);
	_Place(bounds, shown);
	_FadeTo(255);
}

void VnPlayerToolbar::_Place(const RECT& bounds, bool shown) noexcept {
	RECT current{};
	if (shown && GetWindowRect(_window, &current) && EqualRect(&current, &bounds)) return;
	const LONG width = bounds.right - bounds.left;
	const LONG height = bounds.bottom - bounds.top;
	UINT flags = SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
	if (shown && current.right - current.left == width && current.bottom - current.top == height) flags |= SWP_NOSIZE;
	SetWindowPos(_window, HWND_TOPMOST, bounds.left, bounds.top, width, height, flags);
}

void VnPlayerToolbar::_SetOpacity(BYTE value) noexcept {
	_opacity = value;
	if (_layered && !SetLayeredWindowAttributes(_window, 0, value, LWA_ALPHA)) {
		// An ordinary opaque popup still exposes every control if layering is unavailable.
		_layered = false;
		SetWindowLongPtrW(_window, GWL_EXSTYLE, GetWindowLongPtrW(_window, GWL_EXSTYLE) & ~LONG_PTR(WS_EX_LAYERED));
	}
}

void VnPlayerToolbar::_FadeTo(BYTE target) noexcept {
	if (_fadeTo == target) return;
	_fadeFrom = _opacity;
	_fadeTo = target;
	_fadeStart = GetTickCount64();
	if (_motion && _layered && _fadeFrom != target && SetTimer(_window, FadeTimer, 16, nullptr)) return;
	_SetOpacity(target);
	KillTimer(_window, FadeTimer);
	if (!target) Hide();
}

void VnPlayerToolbar::_AdvanceFade() noexcept {
	// Use elapsed time so reversing at the edge retains the current opacity.
	const int distance = std::abs(int(_fadeTo) - int(_fadeFrom));
	const int step = int((std::min)(ULONGLONG(FadeMilliseconds), GetTickCount64() - _fadeStart) * 255 / FadeMilliseconds);
	if (!_motion || !_layered || step >= distance) {
		KillTimer(_window, FadeTimer);
		_SetOpacity(_fadeTo);
		if (!_fadeTo) Hide();
	} else {
		_SetOpacity(BYTE(int(_fadeFrom) + (_fadeTo > _fadeFrom ? step : -step)));
	}
}

void VnPlayerToolbar::TogglePin() noexcept {
	_pinned = !_pinned;
	_lastInside = GetTickCount64();
	_SetLabels();
	InvalidateRect(_buttons[0], nullptr, FALSE);
}

void VnPlayerToolbar::TogglePerformance(const RECT& image) noexcept {
	_performanceVisible = !_performanceVisible;
	_lastInside = GetTickCount64();
	_SetLabels();
	Reposition(image);
	_UpdateStatsText();
	InvalidateRect(_buttons[1], nullptr, FALSE);
}

void VnPlayerToolbar::UpdateStats(uint32_t fps, SIZE source, SIZE output, uint32_t processingUs) noexcept {
	// The details show tenths of a millisecond. Changing an invisible digit
	// should not invalidate the toolbar.
	const uint32_t roundedUs = (processingUs + 50) / 100 * 100;
	if (fps == _lastFps && source == _sourceSize && output == _outputSize && roundedUs == _processingUs) return;
	_lastFps = fps;
	_sourceSize = source;
	_outputSize = output;
	_processingUs = roundedUs;
	_UpdateStatsText();
}

void VnPlayerToolbar::ScreenshotFinished(bool saved) noexcept {
	if (!VisibleWindow()) return;
	_screenshotSaved = saved;
	_screenshotFeedbackUntil = GetTickCount64() + 1700;
	_UpdateStatsText();
}

void VnPlayerToolbar::_UpdateStatsText() noexcept {
	if (!_fps || !_details) return;
	const auto fpsText = _screenshotFeedbackUntil
		? std::wstring(_screenshotSaved
			? _Text(L"Saved", L"已截图", L"已擷取", L"保存済み")
			: _Text(L"Failed", L"截图失败", L"擷取失敗", L"保存失敗"))
		: fmt::format(L"{} FPS", _lastFps);
	if (_fpsText != fpsText) {
		_fpsText = fpsText;
		SetWindowTextW(_fps, _fpsText.c_str());
	}
	if (!_performanceVisible) return;
	const auto cost = _processingUs ? fmt::format(L"{:.1f} ms", _processingUs / 1000.0) : std::wstring(L"—");
	const std::wstring_view format = _Text(L"Capture  {}×{}    Output  {}×{}\r\nLast frame processing  {}",
		L"采集  {}×{}    输出  {}×{}\r\n最近一帧处理  {}",
		L"擷取  {}×{}    輸出  {}×{}\r\n上一幀處理時間  {}",
		L"入力  {}×{}    出力  {}×{}\r\n前のフレームの処理時間  {}");
	const auto detailsText = fmt::format(fmt::runtime(format), _sourceSize.cx, _sourceSize.cy, _outputSize.cx, _outputSize.cy, cost);
	if (_detailsText != detailsText) {
		_detailsText = detailsText;
		SetWindowTextW(_details, _detailsText.c_str());
	}
}

const wchar_t* VnPlayerToolbar::_Text(const wchar_t* english, const wchar_t* simplifiedChinese,
	const wchar_t* traditionalChinese, const wchar_t* japanese) const noexcept {
	return VnPlayerText(_appearance.language, english, simplifiedChinese, traditionalChinese, japanese);
}

const wchar_t* VnPlayerToolbar::_Label(VnToolbarAction action) const noexcept {
	switch (action) {
	case VnToolbarAction::Pin: return _pinned
		? _Text(L"Unpin toolbar", L"取消固定", L"取消固定", L"ツールバーの固定を解除")
		: _Text(L"Pin toolbar", L"固定工具栏", L"固定工具列", L"ツールバーを固定");
	case VnToolbarAction::Performance: return _performanceVisible
		? _Text(L"Hide performance", L"收起性能信息", L"隱藏效能資訊", L"パフォーマンス情報を隠す")
		: _Text(L"Show performance", L"查看性能信息", L"顯示效能資訊", L"パフォーマンス情報を表示");
	case VnToolbarAction::Screenshot: return _Text(L"Save screenshot", L"截取放大画面", L"擷取放大畫面", L"スクリーンショットを保存");
	case VnToolbarAction::Minimize: return _Text(L"Minimize game", L"最小化游戏", L"最小化遊戲", L"ゲームを最小化");
	case VnToolbarAction::ToggleFullscreen: return _view == VnPlayerView::Fullscreen
		? _Text(L"Switch to windowed", L"切换到窗口放大", L"切換至視窗放大", L"ウィンドウ表示に切り替え")
		: _Text(L"Switch to fullscreen", L"切换到全屏放大", L"切換至全螢幕放大", L"全画面表示に切り替え");
	case VnToolbarAction::Stop: return _Text(L"Stop upscaling", L"停止放大", L"停止放大", L"拡大を終了");
	case VnToolbarAction::Move: return _Text(L"Move window", L"拖动放大窗口", L"移動放大視窗", L"ウィンドウを移動");
	case VnToolbarAction::NativeInputFallback: return L"";
	}
	return L"";
}

void VnPlayerToolbar::_SetLabels() noexcept {
	if (_grip) SetWindowTextW(_grip, _Label(VnToolbarAction::Move));
	for (size_t i = 0; i < Actions.size(); ++i) {
		if (_buttons[i]) SetWindowTextW(_buttons[i], _Label(Actions[i]));
	}
	if (_tooltip) SendMessageW(_tooltip, TTM_POP, 0, 0);
}

void VnPlayerToolbar::_RegisterTooltip(HWND tool) const noexcept {
	if (!_tooltip || !tool) return;
	TOOLINFOW info{ .cbSize = sizeof(info), .uFlags = TTF_IDISHWND | TTF_SUBCLASS | TTF_TRANSPARENT };
	info.hwnd = GetParent(tool);
	info.uId = UINT_PTR(tool);
	info.lpszText = LPSTR_TEXTCALLBACKW;
	SendMessageW(_tooltip, TTM_ADDTOOLW, 0, LPARAM(&info));
}

LRESULT CALLBACK VnPlayerToolbar::_WndProc(HWND window, UINT msg, WPARAM wp, LPARAM lp) noexcept {
	auto* self = reinterpret_cast<VnPlayerToolbar*>(GetWindowLongPtrW(window, GWLP_USERDATA));
	if (msg == WM_NCCREATE) {
		self = static_cast<VnPlayerToolbar*>(reinterpret_cast<const CREATESTRUCTW*>(lp)->lpCreateParams);
		SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
	}
	return self ? self->_Message(window, msg, wp, lp) : DefWindowProcW(window, msg, wp, lp);
}

LRESULT VnPlayerToolbar::_Message(HWND window, UINT msg, WPARAM wp, LPARAM lp) noexcept {
	switch (msg) {
	case WM_CREATE: {
		_tooltip = CreateWindowExW(WS_EX_NOACTIVATE, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
			0, 0, 0, 0, window, nullptr, wil::GetModuleInstanceHandle(), nullptr);
		_fps = CreateWindowExW(0, L"STATIC", nullptr, WS_CHILD | WS_VISIBLE | SS_CENTER | SS_CENTERIMAGE | SS_NOTIFY,
			0, 0, 0, 0, window, reinterpret_cast<HMENU>(uintptr_t(FpsId)), wil::GetModuleInstanceHandle(), nullptr);
		_details = CreateWindowExW(0, L"STATIC", nullptr, WS_CHILD | SS_LEFT | SS_NOPREFIX,
			0, 0, 0, 0, window, reinterpret_cast<HMENU>(uintptr_t(DetailsId)), wil::GetModuleInstanceHandle(), nullptr);
		if (!_fps || !_details) return -1;
		_RefreshFont();
		_RegisterTooltip(_fps);
		if (_view == VnPlayerView::Window) {
			_grip = CreateWindowExW(0, L"BUTTON", _Label(VnToolbarAction::Move), WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
				0, 0, 0, 0, window, reinterpret_cast<HMENU>(uintptr_t(VnToolbarAction::Move)), wil::GetModuleInstanceHandle(), nullptr);
			if (!_grip || !SetWindowSubclass(_grip, _ButtonProc, 1, DWORD_PTR(this))) return -1;
			_RegisterTooltip(_grip);
		}
		for (size_t i = 0; i < Actions.size(); ++i) {
			if (!_canMinimize && Actions[i] == VnToolbarAction::Minimize) continue;
			_buttons[i] = CreateWindowExW(0, L"BUTTON", nullptr, WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
				0, 0, 0, 0, window, reinterpret_cast<HMENU>(uintptr_t(Actions[i])), wil::GetModuleInstanceHandle(), nullptr);
			if (!_buttons[i] || !SetWindowSubclass(_buttons[i], _ButtonProc, 1, DWORD_PTR(this))) return -1;
			_RegisterTooltip(_buttons[i]);
		}
		_SetLabels();
		_UpdateStatsText();
		return 0;
	}
	case WM_DPICHANGED: {
		_dpi = HIWORD(wp);
		_RefreshFont();
		RECT client{};
		if (GetClientRect(window, &client)) _Layout(window, client.right, client.bottom);
		RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
		return 0;
	}
	case WM_SETTINGCHANGE: case WM_THEMECHANGED: case WM_SYSCOLORCHANGE:
		_RefreshColors();
		_RefreshFont();
		RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
		return 0;
	case WM_SIZE:
		_Layout(window, LOWORD(lp), HIWORD(lp));
		return 0;
	case WM_TIMER:
		if (wp == FadeTimer && IsWindowVisible(window)) _AdvanceFade();
		return 0;
	case WM_ERASEBKGND: {
		RECT rect{};
		GetClientRect(window, &rect);
		HDC dc = reinterpret_cast<HDC>(wp);
		SetDCBrushColor(dc, _colors.background);
		FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
		return 1;
	}
	case WM_CTLCOLORSTATIC: {
		const HDC dc = reinterpret_cast<HDC>(wp);
		SetTextColor(dc, _colors.text);
		SetBkColor(dc, _colors.background);
		SetDCBrushColor(dc, _colors.background);
		return reinterpret_cast<LRESULT>(GetStockObject(DC_BRUSH));
	}
	case WM_NOTIFY: {
		auto& info = *reinterpret_cast<NMTTDISPINFOW*>(lp);
		if (info.hdr.hwndFrom == _tooltip && info.hdr.code == TTN_GETDISPINFOW) {
			const HWND tool = reinterpret_cast<HWND>(info.hdr.idFrom);
			const auto* label = tool == _fps
				? _Text(L"Upscaler output rate", L"放大输出帧率", L"放大輸出更新率", L"拡大画面のフレームレート")
				: _Label(VnToolbarAction(GetDlgCtrlID(tool)));
			info.lpszText = const_cast<wchar_t*>(label);
			return 0;
		}
		break;
	}
	case WM_DRAWITEM:
		_Draw(*reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
		return TRUE;
	case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
	case WM_POINTERACTIVATE: return PA_NOACTIVATE;
	case WM_MOUSEMOVE: case WM_LBUTTONUP:
		if (SendMessageW(_output, DragInputMessage, msg, wp)) return 0;
		break;
	case WM_NCDESTROY:
		_window = nullptr;
		_buttons = {};
		_grip = _tooltip = _fps = _details = nullptr;
		break;
	case WM_COMMAND:
		if (HIWORD(wp) == BN_CLICKED && lp && IsWindowVisible(window) &&
			std::ranges::find(_buttons, reinterpret_cast<HWND>(lp)) != _buttons.end()) {
			if (LOWORD(wp) == WORD(VnToolbarAction::Pin)) TogglePin();
			else PostMessageW(_output, CommandMessage, LOWORD(wp), 0);
		}
		return 0;
	}
	return DefWindowProcW(window, msg, wp, lp);
}

void VnPlayerToolbar::_Layout(HWND window, int width, int height) noexcept {
	if (width <= 0 || height <= 0) return;
	const int row = (std::min)(Dip(ToolbarHeight, _dpi), height);
	const int pad = (std::min)({Dip(ToolbarInset, _dpi), row / 4, width / 8});
	const int contentWidth = width - 2 * pad;
	const int gripWidth = _grip ? (std::min)(Dip(GripWidth, _dpi), contentWidth / 8) : 0;
	const int fpsWidth = (std::min)(Dip(FpsWidth, _dpi), contentWidth / 3);
	const int actionsWidth = contentWidth - gripWidth - fpsWidth;
	const int actionCount = int(Actions.size()) - !_canMinimize;
	const int actionLeft = pad + gripWidth;
	const int buttonHeight = row - 2 * pad;

	if (_grip) MoveWindow(_grip, pad, pad, gripWidth, buttonHeight, TRUE);
	MoveWindow(_fps, actionLeft + actionsWidth * int(LeftActionCount) / actionCount, pad, fpsWidth, buttonHeight, TRUE);
	int slot = 0;
	for (size_t i = 0; i < _buttons.size(); ++i) {
		if (!_buttons[i]) continue;
		const int left = actionLeft + (i < LeftActionCount ? 0 : fpsWidth);
		const int start = actionsWidth * slot / actionCount;
		const int end = actionsWidth * ++slot / actionCount;
		MoveWindow(_buttons[i], left + start, pad, end - start, buttonHeight, TRUE);
	}
	const int detailsInset = Dip(12, _dpi);
	if (_performanceVisible && height > row && width > 2 * detailsInset) {
		MoveWindow(_details, detailsInset, row, width - 2 * detailsInset, height - row, TRUE);
		ShowWindow(_details, SW_SHOWNA);
	} else {
		ShowWindow(_details, SW_HIDE);
	}
	const int curve = Dip(12, _dpi);
	HRGN region = CreateRoundRectRgn(0, -curve, width + 1, height + 1, curve, curve);
	if (region && !SetWindowRgn(window, region, TRUE)) DeleteObject(region);
}

void VnPlayerToolbar::_Draw(const DRAWITEMSTRUCT& item) const noexcept {
	wchar_t label[48]{};
	GetWindowTextW(item.hwndItem, label, ARRAYSIZE(label));
	POINT cursor{};
	const bool hover = GetCursorPos(&cursor) && WindowFromPoint(cursor) == item.hwndItem;
	const bool pressed = (item.itemState & ODS_SELECTED) != 0;
	const auto action = VnToolbarAction(item.CtlID);
	const bool selected = (action == VnToolbarAction::Pin && _pinned) ||
		(action == VnToolbarAction::Performance && _performanceVisible);
	const bool stop = action == VnToolbarAction::Stop;
	const bool active = hover || selected || pressed;
	const COLORREF highlight = stop ? _colors.stop : pressed ? _colors.pressed : _colors.hover;
	const COLORREF ink = !active ? _colors.text : stop ? _colors.stopText : _colors.selectedText;
	const int saved = SaveDC(item.hDC);
	SetDCBrushColor(item.hDC, _colors.background);
	FillRect(item.hDC, &item.rcItem, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
	if (active) {
		SelectObject(item.hDC, GetStockObject(NULL_PEN));
		SelectObject(item.hDC, GetStockObject(DC_BRUSH));
		SetDCBrushColor(item.hDC, highlight);
		const int r = Dip(8, _dpi);
		RoundRect(item.hDC, item.rcItem.left, item.rcItem.top, item.rcItem.right, item.rcItem.bottom, r, r);
	}
	if (item.CtlID == WORD(VnToolbarAction::Move)) {
		const int dot = (std::max)(2, Dip(2, _dpi)), step = Dip(5, _dpi);
		const LONG cx = (item.rcItem.left + item.rcItem.right - step - dot) / 2;
		const LONG cy = (item.rcItem.top + item.rcItem.bottom - 2 * step - dot) / 2;
		SetDCBrushColor(item.hDC, ink);
		for (int x = 0; x < 2; ++x) for (int y = 0; y < 3; ++y) {
			const RECT mark{cx + x * step, cy + y * step, cx + x * step + dot, cy + y * step + dot};
			FillRect(item.hDC, &mark, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
		}
		RestoreDC(item.hDC, saved);
		return;
	}
	const wchar_t icon = ActionIcon(action, _view);
	const bool drawIcon = icon && _iconFont;
	const HFONT font = drawIcon ? _iconFont : _font;
	SelectObject(item.hDC, font ? static_cast<HGDIOBJ>(font) : GetStockObject(DEFAULT_GUI_FONT));
	SetTextColor(item.hDC, ink);
	SetBkMode(item.hDC, TRANSPARENT);
	RECT text = item.rcItem;
	DrawTextW(item.hDC, drawIcon ? &icon : label, drawIcon ? 1 : -1, &text,
		DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
	RestoreDC(item.hDC, saved);
}

// Standard buttons expose their names and Invoke through Windows accessibility.
// Handle physical clicks without activating the toolbar or taking keyboard focus from the game.
LRESULT CALLBACK VnPlayerToolbar::_ButtonProc(HWND button, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR data) noexcept {
	auto& self = *reinterpret_cast<VnPlayerToolbar*>(data);
	if (self._touch.IsPromotedMouse(msg)) return 0;
	if ((msg == WM_MOUSEMOVE || msg == WM_LBUTTONUP) &&
		SendMessageW(self._output, DragInputMessage, msg, wp)) return 0;
	const bool grip = self.IsGrip(button);
	if (grip) {
		if (msg == WM_SETCURSOR) { SetCursor(LoadCursorW(nullptr, IDC_SIZEALL)); return TRUE; }
		if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) {
			SendMessageW(self._output, CommandMessage, WORD(VnToolbarAction::Move), 0);
			return 0;
		}
		if (msg == WM_LBUTTONUP) return 0;
	}
	if (msg == WM_POINTERDOWN || msg == WM_POINTERUPDATE || msg == WM_POINTERUP ||
		msg == WM_POINTERCAPTURECHANGED || msg == WM_POINTERENTER || msg == WM_POINTERLEAVE) {
		RECT rect{};
		if (IsWindowVisible(button)) GetWindowRect(button, &rect);
		const HWND old = self._touch.PressedWindow();
		POINT at{};
		const auto result = self._touch.Update(button, msg, wp, self._dpi, rect, at);
		const HWND pressed = self._touch.PressedWindow();
		if (old != pressed) {
			if (old) SendMessageW(old, BM_SETSTATE, FALSE, 0);
			if (pressed) SendMessageW(pressed, BM_SETSTATE, TRUE, 0);
		}
		if (result != VnPointerTap::Result::Unhandled) {
			if (msg == WM_POINTERDOWN) SendMessageW(self._output, TouchCommandMessage, 0, 0);
			if (msg == WM_POINTERDOWN || msg == WM_POINTERUP) self._touchVisibleUntil = GetTickCount64() + 3500;
			if (grip || msg == WM_POINTERDOWN)
				SendMessageW(self._output, GripPointerMessage, MAKEWPARAM(msg, grip), GET_POINTERID_WPARAM(wp));
			if (grip) return 0;
			if (result == VnPointerTap::Result::Tapped) {
				const int command = GetDlgCtrlID(button);
				if (command == int(VnToolbarAction::Pin)) self.TogglePin();
				else SendMessageW(self._output, TouchCommandMessage, WPARAM(command), 0);
			}
			return 0;
		}
	}
	switch (msg) {
	case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
	case WM_POINTERACTIVATE: return PA_NOACTIVATE;
	case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
		SetCapture(button);
		SendMessageW(button, BM_SETSTATE, TRUE, 0);
		return 0;
	case WM_MOUSEMOVE: {
		TRACKMOUSEEVENT track{ sizeof(track), TME_LEAVE, button, 0 };
		TrackMouseEvent(&track);
		InvalidateRect(button, nullptr, FALSE);
		return 0;
	}
	case WM_MOUSELEAVE:
		InvalidateRect(button, nullptr, FALSE);
		return 0;
	case WM_LBUTTONUP:
		if (GetCapture() == button) {
			ReleaseCapture();
			RECT rect{};
			GetClientRect(button, &rect);
			if (PtInRect(&rect, { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) }))
				SendMessageW(GetParent(button), WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(button), BN_CLICKED), LPARAM(button));
		}
		return 0;
	case WM_CAPTURECHANGED:
		SendMessageW(button, BM_SETSTATE, FALSE, 0);
		return 0;
	case WM_NCDESTROY: RemoveWindowSubclass(button, _ButtonProc, id); break;
	}
	return DefSubclassProc(button, msg, wp, lp);
}

}
