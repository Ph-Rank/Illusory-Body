// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "VnInputQueue.h"

namespace Magpie::InputCore {

// Interpretation of one report, independent of the desktop and the renderer.
// An original edge has already passed through Windows. It must never generate
// another down/up. An unrelated up cannot release the current button.
struct RelayIntent {
	enum class Kind : uint8_t {
		Motion, Wheel, Press, Release, OriginalPress, OriginalRelease, Ignore, Invalid
	};

	Kind kind;
	const TrackableButton* button = nullptr;

	bool StartsPress() const noexcept { return kind == Kind::Press || kind == Kind::OriginalPress; }
	bool EndsPress() const noexcept { return kind == Kind::Release || kind == Kind::OriginalRelease; }
	bool CanCarryMotion() const noexcept {
		return kind == Kind::Motion || kind == Kind::Press || kind == Kind::Release;
	}

	static RelayIntent Classify(const Report& report, DWORD held) noexcept {
		if (report.message == WM_MOUSEMOVE && !report.originalButton) return { Kind::Motion };
		if (!report.originalButton && (report.message == WM_MOUSEWHEEL || report.message == WM_MOUSEHWHEEL))
			return { Kind::Wheel };

		const auto* button = FindButtonTransition(report.message, HIWORD(report.data));
		if (!button) return { Kind::Invalid };
		if (report.message == button->down) {
			if (report.originalButton && held) return { Kind::Invalid };
			if (report.originalButton) return { Kind::OriginalPress, button };
			return held ? RelayIntent{ Kind::Ignore } : RelayIntent{ Kind::Press, button };
		}
		if (held != DWORD(MAKELONG(button->down, button->data))) return { Kind::Ignore };
		return { report.originalButton ? Kind::OriginalRelease : Kind::Release, button };
	}
};

} // namespace Magpie::InputCore
