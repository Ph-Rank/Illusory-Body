// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <Windows.h>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace Magpie {

struct CaptureSnapshot {
	HWND source = nullptr;
	DWORD process = 0;
	std::array<float, 4> captureBounds{ 0, 0, 1, 1 };
	uint32_t width = 0;
	uint32_t height = 0;
	std::vector<uint32_t> bgra;
};

// Called once, potentially on a scaling thread. Empty on an unavailable frame.
using CaptureSnapshotCallback = std::function<void(std::unique_ptr<CaptureSnapshot>)>;

}
