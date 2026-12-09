// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "PanelLayout.h"

namespace Vn {
namespace {

int Scale(LONG value, UINT dpi) noexcept {
	return MulDiv(value, dpi, USER_DEFAULT_SCREEN_DPI);
}

int RevealOffset(LONG from, LONG to, LONG extent) noexcept {
	if (from < 0 || to - from > extent) {
		return from;
	}
	return std::max(0L, to - extent);
}

}

void PanelLayout::Add(HWND window, RECT bounds) {
	_controls.push_back({ window, bounds });
}

void PanelLayout::ChangeDpi(HWND panel) noexcept {
	const UINT dpi = GetDpiForWindow(panel);
	if (!dpi) {
		return;
	}
	_offset.x = MulDiv(_offset.x, dpi, _dpi);
	_offset.y = MulDiv(_offset.y, dpi, _dpi);
	_dpi = dpi;

	NONCLIENTMETRICSW metrics{};
	metrics.cbSize = sizeof(metrics);
	wil::unique_hfont font;
	if (SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0, dpi)) {
		font.reset(CreateFontIndirectW(&metrics.lfMessageFont));
	}
	const WPARAM fontHandle = font ? WPARAM(font.get()) : WPARAM(GetStockObject(DEFAULT_GUI_FONT));
	for (const auto& control : _controls) {
		SendMessageW(control.window, WM_SETFONT, fontHandle, TRUE);
	}
	_font = std::move(font);
	Arrange(panel);
}

void PanelLayout::Arrange(HWND panel) noexcept {
	if (_arranging || _controls.empty()) {
		return;
	}
	_arranging = true;
	const auto finish = wil::scope_exit([&] { _arranging = false; });
	const auto updatePage = [&](int bar, LONG full, LONG page, LONG offset) {
		SCROLLINFO info{
			.cbSize = sizeof(info),
			.fMask = SIF_RANGE | SIF_PAGE | SIF_POS,
			.nMax = Scale(full, _dpi) - 1,
			.nPage = UINT(std::max(1L, page)),
			.nPos = offset
		};
		return SetScrollInfo(panel, bar, &info, TRUE);
	};

	// Showing one scrollbar can reduce the available page for the other.
	for (int pass = 0; pass < 2; ++pass) {
		RECT view{};
		GetClientRect(panel, &view);
		_offset.x = updatePage(SB_HORZ, _contentSize.cx, view.right, _offset.x);
		_offset.y = updatePage(SB_VERT, _contentSize.cy, view.bottom, _offset.y);
	}

	for (const auto& control : _controls) {
		const auto& rect = control.bounds;
		SetWindowPos(control.window, nullptr, Scale(rect.left, _dpi) - _offset.x,
			Scale(rect.top, _dpi) - _offset.y, Scale(rect.right - rect.left, _dpi),
			Scale(rect.bottom - rect.top, _dpi), SWP_NOACTIVATE | SWP_NOZORDER);
	}
}

bool PanelLayout::Scroll(HWND panel, int bar, UINT request) noexcept {
	SCROLLINFO info{ .cbSize = sizeof(info), .fMask = SIF_ALL };
	if (!GetScrollInfo(panel, bar, &info)) {
		return false;
	}

	int position = info.nPos;
	const int line = Scale(28, _dpi);
	switch (request) {
	case SB_LINEUP: position -= line; break;
	case SB_LINEDOWN: position += line; break;
	case SB_PAGEUP: position -= int(info.nPage); break;
	case SB_PAGEDOWN: position += int(info.nPage); break;
	case SB_TOP: position = info.nMin; break;
	case SB_BOTTOM: position = info.nMax; break;
	case SB_THUMBTRACK: position = info.nTrackPos; break;
	case SB_ENDSCROLL:
	case SB_THUMBPOSITION:
		return true;
	default:
		return false;
	}
	(bar == SB_VERT ? _offset.y : _offset.x) = position;
	Arrange(panel);
	return true;
}

bool PanelLayout::Wheel(HWND panel, int bar, int delta) noexcept {
	SCROLLINFO info{ .cbSize = sizeof(info), .fMask = SIF_RANGE | SIF_PAGE };
	if (!GetScrollInfo(panel, bar, &info) || int(info.nPage) > info.nMax - info.nMin) {
		return false;
	}
	UINT lines = 3;
	SystemParametersInfoW(bar == SB_VERT ? SPI_GETWHEELSCROLLLINES : SPI_GETWHEELSCROLLCHARS, 0, &lines, 0);
	const int step = lines == WHEEL_PAGESCROLL ? int(info.nPage) : Scale(14, _dpi) * int(lines);
	LONG& remaining = bar == SB_VERT ? _wheelRemainder.y : _wheelRemainder.x;
	remaining += delta;
	const LONG detents = remaining / WHEEL_DELTA;
	remaining %= WHEEL_DELTA;
	if (detents) {
		(bar == SB_VERT ? _offset.y : _offset.x) += step * detents;
		Arrange(panel);
	}
	return true;
}

void PanelLayout::Reveal(HWND panel, HWND child) noexcept {
	if (!child || GetParent(child) != panel) {
		return;
	}
	RECT view{};
	RECT bounds{};
	if (!GetClientRect(panel, &view) || !GetWindowRect(child, &bounds)) {
		return;
	}
	MapWindowPoints(nullptr, panel, reinterpret_cast<POINT*>(&bounds), 2);
	const int x = RevealOffset(bounds.left, bounds.right, view.right);
	const int y = RevealOffset(bounds.top, bounds.bottom, view.bottom);
	if (x || y) {
		_offset.x += x;
		_offset.y += y;
		Arrange(panel);
	}
}

}
