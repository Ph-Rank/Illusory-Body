// SPDX-License-Identifier: GPL-3.0-only
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include "OutputDisplays.h"

#include <algorithm>

namespace Vn {
namespace {

bool Equivalent(std::wstring_view left, std::wstring_view right) noexcept {
	return left.size() == right.size() && (left.empty() ||
		CompareStringOrdinal(left.data(), int(left.size()), right.data(), int(right.size()), TRUE) == CSTR_EQUAL);
}

std::vector<DISPLAYCONFIG_PATH_INFO> ActivePaths() {
	constexpr UINT flags = QDC_ONLY_ACTIVE_PATHS;
	for (unsigned retry = 0; retry < 3; ++retry) {
		UINT pathCount = 0, modeCount = 0;
		if (GetDisplayConfigBufferSizes(flags, &pathCount, &modeCount) != ERROR_SUCCESS || !pathCount || !modeCount) {
			break;
		}
		std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
		std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
		const LONG result = QueryDisplayConfig(flags, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
		if (result == ERROR_SUCCESS) {
			paths.resize(pathCount);
			return paths;
		}
		if (result != ERROR_INSUFFICIENT_BUFFER) {
			break;
		}
	}
	return {};
}

}

std::vector<OutputDisplay> EnumerateOutputDisplays() {
	std::vector<OutputDisplay> displays;
	EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
		MONITORINFOEXW info{};
		info.cbSize = sizeof(info);
		if (GetMonitorInfoW(monitor, &info)) {
			auto& displays = *reinterpret_cast<std::vector<OutputDisplay>*>(data);
			displays.push_back({ .device = info.szDevice, .width = info.rcMonitor.right - info.rcMonitor.left,
				.height = info.rcMonitor.bottom - info.rcMonitor.top });
		}
		return TRUE;
	}, reinterpret_cast<LPARAM>(&displays));
	std::vector<unsigned> targets(displays.size());
	for (const auto& path : ActivePaths()) {
		DISPLAYCONFIG_SOURCE_DEVICE_NAME source{ {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source),
			path.sourceInfo.adapterId, path.sourceInfo.id} };
		if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) {
			continue;
		}
		const auto display = std::ranges::find_if(displays, [&](const auto& candidate) {
			return Equivalent(candidate.device, source.viewGdiDeviceName);
		});
		if (display == displays.end()) {
			continue;
		}
		if (++targets[size_t(display - displays.begin())] > 1) {
			display->target.clear();
			display->friendlyName.clear();
			continue;
		}
		DISPLAYCONFIG_TARGET_DEVICE_NAME target{ {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof(target),
			path.targetInfo.adapterId, path.targetInfo.id} };
		if (DisplayConfigGetDeviceInfo(&target.header) == ERROR_SUCCESS) {
			display->target = target.monitorDevicePath;
			display->friendlyName = target.monitorFriendlyDeviceName;
		}
	}
	return displays;
}

const OutputDisplay* MatchOutputDisplay(std::span<const OutputDisplay> displays, std::wstring_view device,
	std::wstring_view target) noexcept {
	const auto key = target.empty() ? device : target;
	if (key.empty()) {
		return nullptr;
	}
	const OutputDisplay* match = nullptr;
	for (const auto& display : displays) {
		if (Equivalent(target.empty() ? display.device : display.target, key)) {
			if (match) {
				return nullptr;
			}
			match = &display;
		}
	}
	return match;
}

}
