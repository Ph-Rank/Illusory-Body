// SPDX-License-Identifier: GPL-3.0-only
#include "Manifest.h"

namespace VnObs {

bool SameFeed(const FeedManifest& first, const FeedManifest& second) noexcept {
	const auto& a = first.texture;
	const auto& b = second.texture;
	return first.producerPid == second.producerPid && a.name == b.name &&
		a.adapter.LowPart == b.adapter.LowPart && a.adapter.HighPart == b.adapter.HighPart &&
		a.width == b.width && a.height == b.height && a.format == b.format;
}

std::optional<FeedManifest> ReadManifest(const std::wstring& path) {
	FeedManifest manifest;
	if (FAILED(Magpie::VnReadSharedTextureManifest(path.c_str(), manifest.texture, manifest.producerPid))) {
		return std::nullopt;
	}
	return manifest;
}

std::wstring ManifestPath(const char* utf8) {
	if (!utf8 || !*utf8) {
		return {};
	}
	const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, nullptr, 0);
	if (length <= 3) {
		return {};
	}
	std::wstring result(static_cast<size_t>(length), L'\0');
	if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, result.data(), length)) {
		return {};
	}
	result.pop_back();
	if (result[1] != L':' || (result[2] != L'\\' && result[2] != L'/')) {
		return {};
	}
	const wchar_t root[] = { result[0], L':', L'\\', 0 };
	const UINT kind = GetDriveTypeW(root);
	return kind == DRIVE_FIXED || kind == DRIVE_REMOVABLE ? result : std::wstring();
}

}
