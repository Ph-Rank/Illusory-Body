// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>
#include <windows.h>

namespace Magpie::InputCore {

// Keep the Windows message, raw device flag order, virtual key and
// native down/up pair together. X1 and X2 share the same message id.
struct TrackableButton {
	UINT down, up;
	WORD data;
	int virtualKey;
	DWORD press, release;
};

inline constexpr TrackableButton TrackableButtons[] = {
	{WM_LBUTTONDOWN, WM_LBUTTONUP, 0, VK_LBUTTON, MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP},
	{WM_RBUTTONDOWN, WM_RBUTTONUP, 0, VK_RBUTTON, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP},
	{WM_MBUTTONDOWN, WM_MBUTTONUP, 0, VK_MBUTTON, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_MIDDLEUP},
	{WM_XBUTTONDOWN, WM_XBUTTONUP, XBUTTON1, VK_XBUTTON1, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XUP},
	{WM_XBUTTONDOWN, WM_XBUTTONUP, XBUTTON2, VK_XBUTTON2, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XUP},
};

inline const TrackableButton* TrackedButton(DWORD activity) noexcept {
	for (const auto& button : TrackableButtons)
		if (LOWORD(activity) == button.down && HIWORD(activity) == button.data) return &button;
	return nullptr;
}

inline const TrackableButton* FindButtonTransition(UINT message, WORD data) noexcept {
	for (const auto& button : TrackableButtons)
		if ((message == button.down || message == button.up) && data == button.data) return &button;
	return nullptr;
}

inline uint32_t ButtonBit(const TrackableButton& button) noexcept {
	return 1u << (&button - TrackableButtons);
}

} // namespace Magpie::InputCore
