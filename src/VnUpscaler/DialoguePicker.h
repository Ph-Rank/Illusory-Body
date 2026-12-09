// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "CaptureSnapshot.h"
#include <array>

namespace Vn {

using RegionCallback = std::function<void(std::array<float, 4>)>;

bool OpenDialoguePicker(HWND owner, std::unique_ptr<Magpie::CaptureSnapshot> frame,
	std::array<float, 4> current, bool captureCrop, RegionCallback callback);

}
