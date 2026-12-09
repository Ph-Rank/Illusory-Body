// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <thread>

namespace Magpie {
std::jthread WatchVnShortcutAppearance(HANDLE player, std::wstring_view applicationId) noexcept;
}
