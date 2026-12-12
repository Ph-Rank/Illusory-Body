// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>
#include <string_view>

namespace Magpie {

// These layouts describe the shipped shader sources after LF normalization.
// A changed model is still usable through the ordinary full-frame compiler.
struct VnAnimeModel {
	std::string_view name;
	std::string_view sha256;
	uint32_t passes;
};

inline constexpr VnAnimeModel VnAnimeModels[]{
	{"Anime4K\\Anime4K_Upscale_Denoise_L", "e750ed7d7fb606c9492aa2efa43a469d8d351969542a5027fe860d074b73ea09", 4},
	{"Anime4K\\Anime4K_Upscale_Denoise_VL", "3df1e8d46b340600df509471313b94f46513b783b020eef0a36abe6b0f355d25", 8},
	{"Anime4K\\Anime4K_Upscale_Denoise_UL", "256cadf9f9dae003f3563b95ba6f877af328b36e2c19f8a5e3524b7cd3c4b75a", 8}
};

constexpr const VnAnimeModel* FindVnAnimeModel(std::string_view name) noexcept {
	for (const auto& model : VnAnimeModels) {
		if (model.name == name) return &model;
	}
	return nullptr;
}

// UL samples all of t0..t15 in its final pass. Keep the CuNNy ABI at t15.
inline constexpr uint32_t VnAnimeOriginSlot = 16;
inline constexpr uint32_t VnCuNNyOriginSlot = 15;
constexpr uint32_t VnOriginSlot(std::string_view effect) noexcept {
	return FindVnAnimeModel(effect) ? VnAnimeOriginSlot : VnCuNNyOriginSlot;
}

} // namespace Magpie
