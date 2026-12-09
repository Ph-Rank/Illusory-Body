// SPDX-License-Identifier: GPL-3.0-only
#pragma once

namespace Vn {

class PanelLayout {
public:
	explicit PanelLayout(SIZE contentSize) noexcept : _contentSize(contentSize) {}

	void Add(HWND window, RECT bounds);
	void ChangeDpi(HWND panel) noexcept;
	void Arrange(HWND panel) noexcept;
	bool Scroll(HWND panel, int bar, UINT request) noexcept;
	bool Wheel(HWND panel, int bar, int delta) noexcept;
	void Reveal(HWND panel, HWND child) noexcept;

private:
	struct Control {
		HWND window;
		RECT bounds;
	};
	std::vector<Control> _controls;
	wil::unique_hfont _font;
	const SIZE _contentSize;
	UINT _dpi = USER_DEFAULT_SCREEN_DPI;
	POINT _offset{};
	POINT _wheelRemainder{};
	bool _arranging = false;
};

}
