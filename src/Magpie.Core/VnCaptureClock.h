// SPDX-License-Identifier: GPL-3.0-only
#pragma once

namespace Magpie {

// Windows Graphics Capture uses QueryPerformanceCounter expressed as a 100 ns TimeSpan.
inline int64_t VnQpc100nsNow() noexcept {
	static const int64_t frequency = [] {
		LARGE_INTEGER value{};
		return QueryPerformanceFrequency(&value) ? value.QuadPart : 0;
	}();
	LARGE_INTEGER now{};
	if (!frequency || !QueryPerformanceCounter(&now)) {
		return 0;
	}
	constexpr int64_t ticksPerSecond = 10000000;
	const auto seconds = now.QuadPart / frequency;
	const auto remainder = now.QuadPart % frequency;
	return seconds * ticksPerSecond + int64_t(double(remainder) * ticksPerSecond / double(frequency));
}

}
