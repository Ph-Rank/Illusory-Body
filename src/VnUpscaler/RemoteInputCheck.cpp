// SPDX-License-Identifier: GPL-3.0-only

#undef NODRAWTEXT
#include "pch.h"
#include "RemoteInputCheck.h"
#include "UiLanguage.h"
#include <windowsx.h>

namespace Vn {
namespace {

constexpr wchar_t ClassName[] = L"VN_Upscaler_RemoteInputCheck";
constexpr int ResetId = 100;
constexpr int StatusId = 101;
constexpr unsigned TargetCount = 9;
constexpr COLORREF Background = RGB(23, 28, 38);
constexpr COLORREF Foreground = RGB(230, 238, 247);
constexpr COLORREF Blue = RGB(82, 154, 236);
constexpr COLORREF Green = RGB(126, 218, 168);
constexpr COLORREF Amber = RGB(245, 182, 103);

int Dips(HWND window, int value) noexcept {
	const UINT dpi = GetDpiForWindow(window);
	return MulDiv(value, dpi ? dpi : USER_DEFAULT_SCREEN_DPI, USER_DEFAULT_SCREEN_DPI);
}

POINT MousePoint(LPARAM message) noexcept {
	return { GET_X_LPARAM(message), GET_Y_LPARAM(message) };
}

struct Layout {
	RECT client{};
	RECT header{};
	RECT direction{};
	RECT status{};
	RECT reset{};
	std::array<RECT, TargetCount> targets{};
	std::array<RECT, TargetCount> markers{};

	explicit Layout(HWND window) noexcept {
		GetClientRect(window, &client);
		const int margin = Dips(window, 16);
		const int gap = Dips(window, 7);
		header = { margin, margin, client.right - margin, Dips(window, 42) };
		direction = { margin, Dips(window, 44), client.right - margin, Dips(window, 80) };
		reset = { client.right - Dips(window, 100), client.bottom - Dips(window, 45),
			client.right - margin, client.bottom - Dips(window, 13) };
		status = { margin, client.bottom - Dips(window, 64), reset.left - gap, client.bottom - Dips(window, 6) };
		const int gridTop = Dips(window, 85);
		const int gridBottom = std::max(gridTop, int(status.top) - gap);
		const int cellWidth = std::max(0, (int(client.right) - 2 * margin - 2 * gap) / 3);
		const int cellHeight = std::max(0, (gridBottom - gridTop - 2 * gap) / 3);
		const int radius = std::min({ Dips(window, 13), cellWidth / 3, cellHeight / 3 });
		for (unsigned index = 0; index < targets.size(); ++index) {
			const int x = margin + int(index % 3) * (cellWidth + gap);
			const int y = gridTop + int(index / 3) * (cellHeight + gap);
			targets[index] = { x, y, x + cellWidth, y + cellHeight };
			const int cx = x + cellWidth / 2;
			const int cy = y + cellHeight / 2;
			markers[index] = { cx - radius, cy - radius, cx + radius + 1, cy + radius + 1 };
		}
	}

	int TargetAt(POINT point) const noexcept {
		const auto target = std::ranges::find_if(markers, [&](const RECT& rect) { return PtInRect(&rect, point); });
		return target == markers.end() ? -1 : int(target - markers.begin());
	}

	bool IsInGrid(POINT point) const noexcept {
		return std::ranges::any_of(targets, [&](const RECT& rect) { return PtInRect(&rect, point); });
	}
};

void Fill(HDC dc, const RECT& rect, COLORREF color) noexcept {
	SetDCBrushColor(dc, color);
	FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}

void Label(HDC dc, const wchar_t* value, RECT box, COLORREF color, UINT flags) noexcept {
	SetTextColor(dc, color);
	DrawTextW(dc, value, -1, &box, flags | DT_NOPREFIX);
}

class CheckWindow {
public:
	static LRESULT CALLBACK Procedure(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
		if (message == WM_NCCREATE) {
			const auto& create = *reinterpret_cast<CREATESTRUCTW*>(lParam);
			auto* check = static_cast<CheckWindow*>(create.lpCreateParams);
			check->_window = hwnd;
			SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(check));
		}
		if (auto* check = reinterpret_cast<CheckWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
			return check->_Message(message, wParam, lParam);
		}
		return DefWindowProcW(hwnd, message, wParam, lParam);
	}

private:
	struct Release {
		POINT point;
		POINT offset;
		bool passed;
	};

	void _Resize() noexcept {
		const Layout layout(_window);
		MoveWindow(_status, layout.status.left, layout.status.top,
			layout.status.right - layout.status.left, layout.status.bottom - layout.status.top, TRUE);
		MoveWindow(_reset, layout.reset.left, layout.reset.top,
			layout.reset.right - layout.reset.left, layout.reset.bottom - layout.reset.top, TRUE);
	}

	void _Fonts() noexcept {
		_font.reset(CreateFontW(-Dips(_window, 15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI"));
		_numberFont.reset(CreateFontW(-Dips(_window, 27), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI"));
		SendMessageW(_status, WM_SETFONT, WPARAM(_font.get()), TRUE);
		SendMessageW(_reset, WM_SETFONT, WPARAM(_font.get()), TRUE);
	}

	void _Refresh() const {
		const wchar_t* drag = _drag ? UiText(L"OK", L"通过", L"通過", L"成功") : UiText(L"—", L"待测", L"待測", L"未確認");
		const auto offset = _lastRelease ? fmt::format(fmt::runtime(UiText(L"Release offset {:+}, {:+} px",
			L"松开偏差 {:+}, {:+} 像素",
			L"放開偏差 {:+}, {:+} 像素",
			L"ボタンを離した位置のずれ {:+}, {:+} px")),
			_lastRelease->offset.x, _lastRelease->offset.y)
			: std::wstring{};
		const auto summary = fmt::format(fmt::runtime(UiText(L"Targets {}/9    Misses {}    Drag {}\r\nWheel +{}/−{}    Right {}\r\n{}",
			L"目标 {}/9    未通过 {}    拖动 {}\r\n滚轮 +{}/−{}    右键 {}\r\n{}",
			L"目標 {}/9    失誤 {}    拖曳 {}\r\n滾輪 +{}/−{}    右鍵 {}\r\n{}",
			L"目標 {}/9    ミス {}    ドラッグ {}\r\nホイール +{}/−{}    右クリック {}\r\n{}")),
			_next, _misses, drag, _wheelUp / WHEEL_DELTA, _wheelDown / WHEEL_DELTA, _rightClicks, offset);
		SetWindowTextW(_status, summary.c_str());
		InvalidateRect(_window, nullptr, FALSE);
	}

	void _Reset() {
		_press.reset();
		_lastRelease.reset();
		_next = _misses = _wheelUp = _wheelDown = _rightClicks = 0;
		_drag = false;
		_movedWhilePressed = false;
		if (GetCapture() == _window) {
			ReleaseCapture();
		}
		_Refresh();
	}

	void _Release(POINT point) {
		if (const auto press = std::exchange(_press, std::nullopt)) {
			const Layout layout(_window);
			const int start = layout.TargetAt(*press);
			const int end = layout.TargetAt(point);
			const RECT& aim = layout.markers[std::min(_next, TargetCount - 1)];
			const POINT offset{ point.x - (aim.left + (aim.right - aim.left) / 2),
				point.y - (aim.top + (aim.bottom - aim.top) / 2) };
			const bool targetPassed = _next < TargetCount && start == int(_next) && end == start;
			const bool dragPassed = _next == TargetCount && !_drag && _movedWhilePressed && start == 0 && end == int(TargetCount - 1);
			_lastRelease = Release{ point, offset, targetPassed || dragPassed };
			if (targetPassed) {
				++_next;
			} else if (dragPassed) {
				_drag = true;
			} else {
				++_misses;
			}
			if (GetCapture() == _window) {
				ReleaseCapture();
			}
			_Refresh();
		}
	}

	void _Paint() const noexcept {
		PAINTSTRUCT paint{};
		const HDC dc = BeginPaint(_window, &paint);
		const Layout layout(_window);
		Fill(dc, layout.client, Background);
		SetBkMode(dc, TRANSPARENT);
		const HGDIOBJ previous = SelectObject(dc, _font.get());
		Label(dc, UiText(L"Remote mouse check", L"远程鼠标检查", L"遠端滑鼠測試", L"リモートマウスのテスト"), layout.header, Foreground, DT_LEFT | DT_SINGLELINE);
		const auto instruction = _next < TargetCount
			? UiText(L"Click the numbered squares in order. Start with the blue square.",
				L"按顺序点击编号方块，从蓝色方块开始。",
				L"從藍色方塊開始，依照編號順序點選。",
				L"青いマスから数字の順にクリックしてください。")
			: !_drag ? UiText(L"Drag from 1 to 9 and release on 9.",
				L"从 1 拖到 9，然后在 9 上松开。",
				L"從 1 拖曳到 9，並在 9 上放開。",
				L"1 から 9 までドラッグして、9 の上で離してください。")
				: UiText(L"Scroll in both directions and right-click inside the grid.",
					L"在格子里向上、向下滚动，再点击鼠标右键。",
					L"在方格內上下捲動，然後按滑鼠右鍵。",
					L"マスの中で上下にスクロールしてから、右クリックしてください。");
		Label(dc, instruction, layout.direction, Foreground, DT_LEFT | DT_WORDBREAK);
		SelectObject(dc, _numberFont.get());
		for (unsigned index = 0; index < TargetCount; ++index) {
			const RECT& rect = layout.targets[index];
			const bool active = index == _next;
			const bool dragEnd = _next == TargetCount && !_drag && (index == 0 || index == TargetCount - 1);
			const COLORREF accent = active ? Blue : dragEnd ? Amber : index < _next ? Green : Foreground;
			Fill(dc, rect, RGB(40, 48, 61));
			const RECT& marker = layout.markers[index];
			SetDCBrushColor(dc, accent);
			FrameRect(dc, &marker, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
			const wchar_t number[] = { wchar_t(L'1' + index), 0 };
			Label(dc, number, marker, accent, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
		}
		if (_press || _lastRelease) {
			const POINT point = _press ? _pointer : _lastRelease->point;
			const COLORREF color = _press ? Foreground : _lastRelease->passed ? Green : Amber;
			const int arm = Dips(_window, 9);
			Fill(dc, {point.x - arm, point.y, point.x + arm + 1, point.y + 1}, color);
			Fill(dc, {point.x, point.y - arm, point.x + 1, point.y + arm + 1}, color);
		}
		SelectObject(dc, previous);
		EndPaint(_window, &paint);
	}

	LRESULT _Message(UINT message, WPARAM wParam, LPARAM lParam) {
		switch (message) {
		case WM_CREATE: {
			const auto& create = *reinterpret_cast<CREATESTRUCTW*>(lParam);
			_status = CreateWindowW(L"STATIC", nullptr, WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 0, 0, 0, 0,
				_window, HMENU(INT_PTR(StatusId)), create.hInstance, nullptr);
			_reset = CreateWindowW(L"BUTTON", UiText(L"Reset", L"重置", L"重設", L"リセット"), WS_CHILD | WS_VISIBLE | WS_TABSTOP,
				0, 0, 0, 0, _window, HMENU(INT_PTR(ResetId)), create.hInstance, nullptr);
			if (!_status || !_reset) {
				return -1;
			}
			_Fonts();
			_Resize();
			_Refresh();
			return 0;
		}
		case WM_GETMINMAXINFO: {
			const auto bounds = reinterpret_cast<MINMAXINFO*>(lParam);
			bounds->ptMinTrackSize = { Dips(_window, 405), Dips(_window, 365) };
			return 0;
		}
		case WM_SIZE:
			_lastRelease.reset();
			_Resize();
			if (_status) {
				_Refresh();
			}
			return 0;
		case WM_DPICHANGED: {
			const auto& rect = *reinterpret_cast<const RECT*>(lParam);
			SetWindowPos(_window, nullptr, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
				SWP_NOACTIVATE | SWP_NOZORDER);
			_Fonts();
			return 0;
		}
		case WM_COMMAND:
			if (LOWORD(wParam) == ResetId && HIWORD(wParam) == BN_CLICKED) {
				_Reset();
			}
			return 0;
		case WM_LBUTTONDOWN:
			_pointer = MousePoint(lParam);
			_press = _pointer;
			_movedWhilePressed = false;
			SetCapture(_window);
			InvalidateRect(_window, nullptr, FALSE);
			return 0;
		case WM_MOUSEMOVE:
			if (_press) {
				_pointer = MousePoint(lParam);
				const int distance = Dips(_window, 13);
				_movedWhilePressed |= (wParam & MK_LBUTTON) &&
					(std::abs(_pointer.x - _press->x) > distance || std::abs(_pointer.y - _press->y) > distance);
				InvalidateRect(_window, nullptr, FALSE);
			}
			return 0;
		case WM_LBUTTONUP:
			_Release(MousePoint(lParam));
			return 0;
		case WM_CAPTURECHANGED:
			if (_press) {
				_press.reset();
				++_misses;
				_Refresh();
			}
			return 0;
		case WM_CANCELMODE:
			if (GetCapture() == _window) {
				ReleaseCapture();
			}
			return 0;
		case WM_RBUTTONUP:
			if (Layout(_window).IsInGrid(MousePoint(lParam))) {
				++_rightClicks;
				_Refresh();
			}
			return 0;
		case WM_MOUSEWHEEL: {
			POINT point = MousePoint(lParam);
			if (ScreenToClient(_window, &point) && Layout(_window).IsInGrid(point)) {
				const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
				(delta > 0 ? _wheelUp : _wheelDown) += unsigned(std::abs(delta));
				_Refresh();
			}
			return 0;
		}
		case WM_CTLCOLORSTATIC:
			SetTextColor(reinterpret_cast<HDC>(wParam), Foreground);
			SetBkColor(reinterpret_cast<HDC>(wParam), Background);
			SetDCBrushColor(reinterpret_cast<HDC>(wParam), Background);
			return reinterpret_cast<LRESULT>(GetStockObject(DC_BRUSH));
		case WM_ERASEBKGND:
			return 1;
		case WM_PAINT:
			_Paint();
			return 0;
		case WM_DESTROY:
			PostQuitMessage(0);
			return 0;
		}
		return DefWindowProcW(_window, message, wParam, lParam);
	}

	HWND _window = nullptr;
	HWND _status = nullptr;
	HWND _reset = nullptr;
	wil::unique_hfont _font;
	wil::unique_hfont _numberFont;
	std::optional<POINT> _press;
	std::optional<Release> _lastRelease;
	POINT _pointer{};
	unsigned _next = 0;
	unsigned _misses = 0;
	unsigned _wheelUp = 0;
	unsigned _wheelDown = 0;
	unsigned _rightClicks = 0;
	bool _drag = false;
	bool _movedWhilePressed = false;
};

}

int RunRemoteInputCheck(HINSTANCE instance, int show) {
	WNDCLASSW windowClass{};
	windowClass.lpfnWndProc = CheckWindow::Procedure;
	windowClass.hInstance = instance;
	windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	windowClass.lpszClassName = ClassName;
	if (!RegisterClassW(&windowClass)) {
		return 1;
	}
	const UINT dpi = GetDpiForSystem();
	RECT bounds = { 0, 0, MulDiv(660, dpi, USER_DEFAULT_SCREEN_DPI), MulDiv(444, dpi, USER_DEFAULT_SCREEN_DPI) };
	constexpr DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
	AdjustWindowRectExForDpi(&bounds, style, FALSE, 0, dpi);
	CheckWindow check;
	const HWND window = CreateWindowW(ClassName, UiText(L"Illusory Body · Remote mouse check",
		L"Illusory Body · 远程鼠标检查",
		L"Illusory Body · 遠端滑鼠測試",
		L"Illusory Body · リモートマウスのテスト"), style,
		CW_USEDEFAULT, CW_USEDEFAULT, bounds.right - bounds.left, bounds.bottom - bounds.top, nullptr, nullptr, instance, &check);
	if (!window) {
		return 1;
	}
	ShowWindow(window, show);
	MSG msg;
	BOOL read;
	while ((read = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
		if (!IsDialogMessageW(window, &msg)) {
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
	}
	return read == -1 ? 1 : 0;
}

}
