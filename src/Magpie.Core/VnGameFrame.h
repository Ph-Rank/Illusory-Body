// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <winrt/Windows.UI.Composition.Desktop.h>

namespace Magpie {

// Covers only the exposed title of the foreground game. The game retains its
// styles, client coordinates, menu and placement, even if the player crashes.
class VnGameFrame {
public:
	void Update(HWND player, const RECT& strip, const RECT& picture) noexcept;
	void Hide() noexcept;
	void Reset() noexcept;

private:
	static LRESULT CALLBACK _WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
	void _InitializeBackdrop() noexcept;
	wil::unique_hwnd _window;
	winrt::Windows::UI::Composition::Desktop::DesktopWindowTarget _backdrop{ nullptr };
	RECT _strip{};
	RECT _picture{};
	bool _visible = false;
};

}
