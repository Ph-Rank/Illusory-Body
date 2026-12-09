// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "VnGameFrame.h"
#include <dwmapi.h>
#include <windows.ui.composition.interop.h>
#include <winrt/Windows.Foundation.Numerics.h>

namespace Magpie {

namespace {
constexpr wchar_t WindowClass[] = L"VN_Upscaler_GameFrame";

// The output covers part or all of this strip. Remove its overlap before
// showing the strip so it cannot intercept input intended for the player.
bool SetExposedRegion(HWND window, const RECT& strip, const RECT& picture) noexcept {
	const LONG width = strip.right - strip.left, height = strip.bottom - strip.top;
	wil::unique_hrgn region(CreateRectRgn(0, 0, width, height));
	if (!region) return false;
	RECT overlap{};
	if (IntersectRect(&overlap, &strip, &picture)) {
		OffsetRect(&overlap, -strip.left, -strip.top);
		wil::unique_hrgn covered(CreateRectRgnIndirect(&overlap));
		if (!covered || CombineRgn(region.get(), region.get(), covered.get(), RGN_DIFF) == ERROR) return false;
	}
	if (!SetWindowRgn(window, region.get(), FALSE)) return false;
	region.release(); // SetWindowRgn transfers ownership on success.
	return true;
}
}

void VnGameFrame::_InitializeBackdrop() noexcept {
	// Windows owns the wallpaper and renders it directly behind this visual.
	// This works without a desktop capture or access to a wallpaper file.
	try {
		using namespace winrt::Windows::UI::Composition;
		Compositor compositor;
		auto brush = compositor.TryCreateBlurredWallpaperBackdropBrush();
		if (!brush) return;
		auto visual = compositor.CreateSpriteVisual();
		visual.Brush(brush);
		visual.RelativeSizeAdjustment({ 1.0f, 1.0f });
		auto interop = compositor.as<ABI::Windows::UI::Composition::Desktop::ICompositorDesktopInterop>();
		Desktop::DesktopWindowTarget target{ nullptr };
		winrt::check_hresult(interop->CreateDesktopWindowTarget(_window.get(), TRUE,
			reinterpret_cast<ABI::Windows::UI::Composition::Desktop::IDesktopWindowTarget**>(winrt::put_abi(target))));
		target.Root(visual);
		_backdrop = std::move(target);
	} catch (const winrt::hresult_error&) {
		// Windows chooses its desktop color on systems without this material.
	}
}

void VnGameFrame::Update(HWND player, const RECT& strip, const RECT& picture) noexcept {
	RECT exposed{};
	if (IsRectEmpty(&strip) || !SubtractRect(&exposed, &strip, &picture)) {
		Hide();
		return;
	}
	if (_visible && EqualRect(&_strip, &strip) && EqualRect(&_picture, &picture)) return;
	if (!_window) {
		const HINSTANCE module = wil::GetModuleInstanceHandle();
		static const ATOM registered = [module] {
			WNDCLASSW type{};
			type.lpfnWndProc = _WindowProc;
			type.hInstance = module;
			type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
			type.lpszClassName = WindowClass;
			return RegisterClassW(&type);
		}();
		if (!registered) return;
		_window.reset(CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
			WindowClass, nullptr, WS_POPUP, strip.left, strip.top, strip.right - strip.left,
			strip.bottom - strip.top, nullptr, nullptr, module, nullptr));
		if (!_window) return;
		const BOOL disabled = TRUE;
		DwmSetWindowAttribute(_window.get(), DWMWA_TRANSITIONS_FORCEDISABLED, &disabled, sizeof(disabled));
		_InitializeBackdrop();
	}
	if (!SetExposedRegion(_window.get(), strip, picture) ||
		!SetWindowPos(_window.get(), player, strip.left, strip.top, strip.right - strip.left, strip.bottom - strip.top,
			SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOCOPYBITS | SWP_SHOWWINDOW)) {
		Hide();
		return;
	}
	_strip = strip;
	_picture = picture;
	_visible = true;
	RedrawWindow(_window.get(), nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
}

void VnGameFrame::Hide() noexcept {
	if (_window && _visible) ShowWindow(_window.get(), SW_HIDE);
	_visible = false;
}

void VnGameFrame::Reset() noexcept {
	_backdrop = nullptr;
	_window.reset();
	_visible = false;
}

LRESULT CALLBACK VnGameFrame::_WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
	switch (message) {
	case WM_PAINT: {
		PAINTSTRUCT paint{};
		const HDC dc = BeginPaint(window, &paint);
		FillRect(dc, &paint.rcPaint, GetSysColorBrush(COLOR_DESKTOP));
		EndPaint(window, &paint);
		return 0;
	}
	case WM_ERASEBKGND:
		return 1;
	case WM_MOUSEACTIVATE:
		return MA_NOACTIVATEANDEAT;
	case WM_SETTINGCHANGE:
	case WM_THEMECHANGED:
	case WM_DISPLAYCHANGE:
	case WM_SYSCOLORCHANGE:
		InvalidateRect(window, nullptr, FALSE);
		return 0;
	}
	return DefWindowProcW(window, message, wParam, lParam);
}

}
