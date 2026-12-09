// SPDX-License-Identifier: GPL-3.0-only
#pragma once

namespace Magpie {

enum class VnPlayerLanguage { English, SimplifiedChinese, TraditionalChinese, Japanese, System };

constexpr const wchar_t* VnPlayerText(VnPlayerLanguage language, const wchar_t* english,
	const wchar_t* simplifiedChinese, const wchar_t* traditionalChinese, const wchar_t* japanese) noexcept {
	switch (language) {
	case VnPlayerLanguage::SimplifiedChinese: return simplifiedChinese;
	case VnPlayerLanguage::TraditionalChinese: return traditionalChinese;
	case VnPlayerLanguage::Japanese: return japanese;
	default: return english;
	}
}

}
