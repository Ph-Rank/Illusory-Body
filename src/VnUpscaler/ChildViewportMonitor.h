// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "ChildViewport.h"

#include <chrono>

namespace Vn {

enum class ChildViewportMonitorState {
	Live,
	Holding,
	Fallback,
	Paused
};

struct ChildViewportObservation {
	ChildViewportMonitorState state;
	ChildViewportStatus reason;
	std::optional<std::array<float, 4>> bounds;
	UINT dpi = 0;
	std::optional<RECT> physicalBounds;
	HWND window = nullptr;
};

// Keep one instance per captured top-level window and selector. The caller samples Win32.
class ChildViewportMonitor {
public:
	using Clock = std::chrono::steady_clock;
	static constexpr auto PollInterval = std::chrono::milliseconds(100);
	static constexpr auto SettleDelay = std::chrono::milliseconds(350);

	explicit ChildViewportMonitor(ChildViewportSelector selector);

	ChildViewportObservation Observe(
		Clock::time_point now, const ChildViewportEnumeration& windows, bool ownedModal) noexcept;

private:
	ChildViewportSelector _selector;
	std::optional<std::array<float, 4>> _lastBounds;
	UINT _lastDpi = 0;
	std::optional<Clock::time_point> _unresolvedSince;
};

bool HasOwnedViewportModal(HWND root) noexcept;

}
