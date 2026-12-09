// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "Presets.h"

namespace Vn {

bool SupportsExactPartial(Effect effect) noexcept {
	return effect == Effect::CuNNy || effect == Effect::DialogueClamp || effect == Effect::DialogueBilinear ||
		effect == Effect::RavuCuNNyDialogue;
}

std::vector<Magpie::EffectOption> MakeEffects(const Profile& profile) {
	std::vector<Magpie::EffectOption> effects;
	auto& shader = effects.emplace_back();
	switch (profile.effect) {
	case Vn::Effect::DialogueClamp:
	case Vn::Effect::DialogueBilinear:
		shader.name = "VisualNovel\\CuNNy-4x16-NVL-Dialogue";
		shader.parameters = {
			{ "dialogueLeft", profile.dialogue.bounds[0] },
			{ "dialogueTop", profile.dialogue.bounds[1] },
			{ "dialogueRight", profile.dialogue.bounds[2] },
			{ "dialogueBottom", profile.dialogue.bounds[3] },
			{ "dialogueFeather", profile.dialogue.feather },
			{ "dialogueStrength", profile.dialogue.strength },
			{ "dialogueMode", profile.effect == Vn::Effect::DialogueClamp ? 1.0f : 0.0f }
		};
		break;
	case Vn::Effect::CuNNyFast:
		shader.name = "CuNNy2\\CuNNy-fast-NVL";
		break;
	case Vn::Effect::Lanczos:
		shader.name = "Lanczos";
		shader.scalingType = Magpie::ScalingType::Fit;
		return effects;
	case Vn::Effect::PixelArt:
		shader.name = "VisualNovel\\PixelCoverage";
		shader.scalingType = Magpie::ScalingType::Fit;
		return effects;
	case Vn::Effect::FsrcnnxLineArt:
		shader.name = "FSRCNNX\\FSRCNNX_LineArt";
		break;
	case Vn::Effect::Anime4KSmall:
		shader.name = "Anime4K\\Anime4K_Upscale_S";
		break;
	case Vn::Effect::Anime4KDenoise:
		shader.name = "Anime4K\\Anime4K_Upscale_Denoise_L";
		return effects;
	case Vn::Effect::ArtCnn:
		shader.name = "VisualNovel\\ArtCNN_C4F16";
		break;
	case Vn::Effect::RavuLite:
	case Vn::Effect::RavuCuNNyDialogue:
		shader.name = "RAVU\\RAVU_Lite_AR_R3";
		break;
	default:
		shader.name = "CuNNy2\\CuNNy-4x16-NVL";
		break;
	}

	// These presets output a fixed 2× texture. Fit that texture to the output.
	auto& fit = effects.emplace_back();
	fit.name = "Bicubic";
	fit.scalingType = Magpie::ScalingType::Fit;
	return effects;
}

}
