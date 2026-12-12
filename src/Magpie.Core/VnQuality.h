// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "DeviceResources.h"
#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>
#include <vector>

namespace Magpie::VnQuality {

// The lab and the player share the model, precision, working-set and
// reconstruction decisions. Only the player is allowed to fall back if
// creating a selected graph fails.
enum class Anime4KQuality : uint8_t { Standard, VeryLarge, Ultra };

static constexpr Anime4KQuality SelectAnime4KQuality(
	uint64_t sourcePixels, uint64_t targetPixels, uint64_t availableBytes) noexcept {
	if (sourcePixels > 2560ull * 1440 || targetPixels > 3840ull * 2160) {
		return Anime4KQuality::Standard;
	}

	// Estimate the working set before allocating the graph. Allow for the 2x
	// result and a restored source in addition to the RGBA16F feature maps.
	// Reserve six target buffers for fitting, compositing and presentation.
	const uint64_t common = sourcePixels * (16 + 4) + targetPixels * (6 * 4) + (96ull << 20);
	if (sourcePixels <= 1920ull * 1080 && availableBytes >= common + sourcePixels * (21 * 8)) {
		return Anime4KQuality::Ultra;
	}
	if (availableBytes >= common + sourcePixels * (14 * 8)) {
		return Anime4KQuality::VeryLarge;
	}
	return Anime4KQuality::Standard;
}

static_assert(SelectAnime4KQuality(1920ull * 1080, 2880ull * 1620, 640ull << 20) == Anime4KQuality::Ultra);
static_assert(SelectAnime4KQuality(1920ull * 1080, 2880ull * 1620, 500ull << 20) == Anime4KQuality::VeryLarge);
static_assert(SelectAnime4KQuality(1920ull * 1080, 2880ull * 1620, 450ull << 20) == Anime4KQuality::Standard);
static_assert(SelectAnime4KQuality(2560ull * 1440, 3840ull * 2160, 1024ull << 20) == Anime4KQuality::VeryLarge);
static_assert(SelectAnime4KQuality(1920ull * 1080, 5120ull * 2880, 2048ull << 20) == Anime4KQuality::Standard);

inline constexpr std::pair<Anime4KQuality, const char*> EnhancedModels[]{
	{Anime4KQuality::Ultra, "Anime4K\\Anime4K_Upscale_Denoise_UL"},
	{Anime4KQuality::VeryLarge, "Anime4K\\Anime4K_Upscale_Denoise_VL"}
};

inline Anime4KQuality HardwareQuality(const DeviceResources& resources, ID3D11Texture2D* source,
	SIZE target, bool disableFP16, GraphicsPreference preference) noexcept {
	if (!resources.IsFP16Supported() || disableFP16 || preference == GraphicsPreference::MinimumPower)
		return Anime4KQuality::Standard;

	SYSTEM_POWER_STATUS power{};
	if (!GetSystemPowerStatus(&power) || power.ACLineStatus != 1 || power.SystemStatusFlag) {
		return Anime4KQuality::Standard;
	}

	constexpr uint64_t minDedicatedMemory = 4ull << 30;
	IDXGIAdapter4* adapter = resources.GetGraphicsAdapter();
	DXGI_ADAPTER_DESC1 adapterDesc{};
	DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
	if (target.cx <= 0 || target.cy <= 0 || FAILED(adapter->GetDesc1(&adapterDesc)) ||
		adapterDesc.DedicatedVideoMemory < minDedicatedMemory ||
		FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory)) ||
		memory.Budget <= memory.CurrentUsage) {
		return Anime4KQuality::Standard;
	}

	D3D11_TEXTURE2D_DESC input{};
	source->GetDesc(&input);
	return SelectAnime4KQuality(uint64_t(input.Width) * input.Height, uint64_t(target.cx) * target.cy,
		memory.Budget - memory.CurrentUsage);
}

struct OutputFit {
	bool detail;
	bool lanczos;
};

constexpr OutputFit PlanOutputFit(SIZE source, SIZE target, bool enhanced) noexcept {
	const bool fractional = source.cx > target.cx && source.cy > target.cy &&
		int64_t(target.cx) * 2 > source.cx && int64_t(target.cy) * 2 > source.cy;
	const bool enlarge = source.cx < target.cx && source.cy < target.cy;
	return {enhanced && (fractional || enlarge), enhanced && fractional};
}

static_assert(PlanOutputFit({3840, 2160}, {2880, 1620}, true).lanczos);
static_assert(PlanOutputFit({1920, 1080}, {2880, 1620}, true).detail);
static_assert(!PlanOutputFit({1920, 1080}, {2880, 1620}, true).lanczos);
static_assert(!PlanOutputFit({3840, 2160}, {1920, 1080}, true).detail);
static_assert(!PlanOutputFit({3840, 2160}, {2880, 1620}, false).detail);

inline EffectOption BicubicFit(ScalingType scalingType) {
	return {
		.name = "Bicubic",
		.parameters{ {"paramB", 0.0f}, {"paramC", 0.5f} },
		.scalingType = scalingType
	};
}

inline std::optional<EffectOption> CuNNyFit(const std::vector<EffectOption>& effects, ID3D11Texture2D* input, SIZE target) {
	if (effects.size() != 2 ||
		effects.front().name != "CuNNy2\\CuNNy-4x16-NVL" || effects.back().name != "Bicubic" ||
		!effects.back().parameters.empty()) {
		return std::nullopt;
	}

	D3D11_TEXTURE2D_DESC source{};
	input->GetDesc(&source);
	const float scale = std::min(float(target.cx) / float(source.Width), float(target.cy) / float(source.Height));
	if (scale <= 1.0f) return std::nullopt;

	// CuNNy outputs a fixed 2x image. Smooth that image for small enlargements
	// to limit aliasing, then taper toward interpolation near the model size.
	// The existing Bicubic sampling footprint still covers partial updates.
	const float modelProgress = std::clamp((scale * 0.5f - 0.60f) / 0.30f, 0.0f, 1.0f);
	const float remaining = 1.0f - modelProgress;
	const float enlargement = std::clamp((scale - 1.0f) / 0.17f, 0.0f, 1.0f);
	const float smooth = std::lerp(0.33f, 0.65f * remaining, enlargement);
	const float sharp = std::lerp(0.33f, 0.55f, enlargement * (1.0f - remaining * remaining * remaining));
	EffectOption fit = effects.back();
	fit.parameters = {{"paramB", smooth}, {"paramC", sharp}};
	return fit;
}

} // namespace Magpie::VnQuality
