// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Vn {

struct OutputDisplay {
	std::wstring device;
	std::wstring target;
	std::wstring friendlyName;
	long width = 0;
	long height = 0;
};

std::vector<OutputDisplay> EnumerateOutputDisplays();

// Use a saved monitor target when present. A legacy GDI name is sufficient
// only for a preference that did not have a target identity when it was saved.
const OutputDisplay* MatchOutputDisplay(std::span<const OutputDisplay> displays, std::wstring_view device,
	std::wstring_view target) noexcept;

}
