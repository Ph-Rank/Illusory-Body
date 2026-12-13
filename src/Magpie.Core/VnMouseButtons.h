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

// The physical release of a withheld local press can arrive after a
// foreground change has already invalidated the projection. Keep only
// its identity and original deadline, independently for each button.
class WithheldPresses {
public:
	void Remember(const TrackableButton& button, ULONGLONG until) noexcept {
		_until[&button - TrackableButtons] = until;
	}

	// The next edge of that button retires the record, even if it is a
	// new press, a device change or an up delivered to the game as usual.
	bool Take(const TrackableButton& button, UINT message, ULONGLONG now) noexcept {
		auto& until = _until[&button - TrackableButtons];
		const bool match = message == button.up && until && now <= until;
		until = 0;
		return match;
	}
private:
	ULONGLONG _until[ARRAYSIZE(TrackableButtons)]{};
};

} // namespace Magpie::InputCore
