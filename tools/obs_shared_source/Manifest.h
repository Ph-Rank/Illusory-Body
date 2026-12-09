// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "../../src/Magpie.Core/VnSharedTexture.h"

#include <optional>

namespace VnObs {

struct FeedManifest {
	Magpie::VnSharedTextureInfo texture;
	DWORD producerPid = 0;
};

bool SameFeed(const FeedManifest& first, const FeedManifest& second) noexcept;
std::optional<FeedManifest> ReadManifest(const std::wstring& path);
std::wstring ManifestPath(const char* utf8);

}
