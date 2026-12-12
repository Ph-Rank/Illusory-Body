// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <optional>
#include <utility>
#include <windows.h>

namespace Magpie {

// Bridge the short Windows input handoff on the local display. A streamer
// can carry or suppress the real system cursor without this image in its video.
class VnPointerImage {
public:
	~VnPointerImage() {
		if (_owner && _window && GetPropW(_owner,L"VN.DisplayCursor") == _window.get())
			RemovePropW(_owner,L"VN.DisplayCursor");
	}
	bool Show(HWND owner, HCURSOR shape, POINT at) noexcept {
		if (!shape) { _shape = nullptr; Hide(); return true; }
		if (_unavailable) return false;
		if (!_window) {
			wil::unique_hwnd local(CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
				L"STATIC", nullptr, WS_POPUP, 0,0,0,0, owner,nullptr,wil::GetModuleInstanceHandle(),nullptr));
			// Set the exclusion on the separate, still-hidden window before
			// putting any cursor pixels on it. The picture keeps its normal affinity.
			if (!local || !SetWindowDisplayAffinity(local.get(),WDA_EXCLUDEFROMCAPTURE)) {
				_unavailable = true;
				return false;
			}
			_window = std::move(local);
			_owner = owner;
			SetPropW(owner,L"VN.DisplayCursor",_window.get());
		}
		if (shape != _shape && !UpdateShape(shape,at)) {
			_shape = nullptr;
			Hide();
			return false;
		}
		return Move(at);
	}
	bool Move(POINT at) noexcept {
		if (!_shape) return false;
		const POINT pos{at.x-_hot.x,at.y-_hot.y};
		if (!_window) return false;
		// A press or a shape sample often repeats the last hover. Avoid a
		// redundant z-order change immediately before a native mouse button.
		const bool visible = IsWindowVisible(_window.get()) &&
			(GetWindowLongPtrW(_window.get(), GWL_EXSTYLE) & WS_EX_TOPMOST);
		RECT current{};
		if (visible && GetWindowRect(_window.get(), &current) && current.left == pos.x && current.top == pos.y)
			return true;
		const UINT flags = SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | (visible ? SWP_NOZORDER : SWP_SHOWWINDOW);
		if (SetWindowPos(_window.get(), HWND_TOPMOST, pos.x, pos.y, 0, 0, flags)) return true;
		Hide();
		return false;
	}
	void Hide() noexcept {
		if (_window && IsWindowVisible(_window.get())) ShowWindow(_window.get(),SW_HIDE);
	}
	std::optional<POINT> Position() const noexcept {
		RECT rect{};
		if (!_window || !IsWindowVisible(_window.get()) || !GetWindowRect(_window.get(), &rect))
			return std::nullopt;
		return POINT{rect.left + _hot.x, rect.top + _hot.y};
	}

private:
	bool UpdateShape(HCURSOR shape, POINT at) noexcept {
		ICONINFO info{};
		if (!GetIconInfo(shape,&info)) return false;
		wil::unique_hbitmap mask(info.hbmMask), color(info.hbmColor);
		BITMAP layout{};
		if (!GetObjectW(color ? color.get() : mask.get(),sizeof(layout),&layout)) return false;
		const LONG width = layout.bmWidth, height = color ? layout.bmHeight : layout.bmHeight/2;
		if (width<1 || height<1 || width>512 || height>512) return false;
		wil::unique_hdc screen(CreateCompatibleDC(nullptr));
		if (!screen) return false;
		BITMAPINFO dib{};
		dib.bmiHeader = {sizeof(BITMAPINFOHEADER),width,-height,1,32,BI_RGB};
		uint32_t* dark{};
		uint32_t* light{};
		wil::unique_hbitmap black(CreateDIBSection(screen.get(),&dib,DIB_RGB_COLORS,reinterpret_cast<void**>(&dark),nullptr,0));
		wil::unique_hbitmap white(CreateDIBSection(screen.get(),&dib,DIB_RGB_COLORS,reinterpret_cast<void**>(&light),nullptr,0));
		if (!black || !white) return false;
		const size_t count = size_t(width)*height;
		std::fill_n(dark,count,0u);
		std::fill_n(light,count,0x00ffffffu);
		auto previous = SelectObject(screen.get(),white.get());
		const auto restore = wil::scope_exit([&]{SelectObject(screen.get(),previous);});
		if (!DrawIconEx(screen.get(),0,0,shape,width,height,0,nullptr,DI_NORMAL)) return false;
		SelectObject(screen.get(),black.get());
		if (!DrawIconEx(screen.get(),0,0,shape,width,height,0,nullptr,DI_NORMAL)) return false;
		GdiFlush();
		// Reconstruct premultiplied alpha from the two mattes. Legacy XOR-only pixels
		// use the light outline so they are still visible on the enlarged picture.
		for (size_t i=0; i<count; ++i) {
			const int transmission = int(light[i]&255)-int(dark[i]&255);
			dark[i] = (dark[i]&0x00ffffff) | (uint32_t(255-std::clamp(transmission,0,255))<<24);
		}
		SIZE size{width,height};
		POINT origin{}, position{at.x-LONG(info.xHotspot),at.y-LONG(info.yHotspot)};
		BLENDFUNCTION blend{AC_SRC_OVER,0,255,AC_SRC_ALPHA};
		if (!UpdateLayeredWindow(_window.get(),nullptr,&position,&size,screen.get(),&origin,0,&blend,ULW_ALPHA)) return false;
		_hot = {LONG(info.xHotspot),LONG(info.yHotspot)};
		// The layered image's origin can change with the cursor shape.
		// Expose its hotspot alongside the existing display HWND.
		SetPropW(_window.get(), L"VN.CursorHotspot",
			reinterpret_cast<HANDLE>(UINT_PTR(MAKELONG(_hot.x, _hot.y)) + 1));
		_shape = shape;
		return true;
	}
	wil::unique_hwnd _window;
	HWND _owner{};
	HCURSOR _shape{};
	POINT _hot{};
	bool _unavailable = false;
};
}
