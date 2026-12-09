// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "VnPlayerLanguage.h"
#include <Windows.h>
#include <array>
#include <optional>
#include <string_view>
#include <utility>

namespace Vn {

using UiLanguage = Magpie::VnPlayerLanguage;
inline UiLanguage CurrentUiLanguage = UiLanguage::System;

inline constexpr std::array UiLanguageNames{
	std::pair{ L"system", UiLanguage::System },
	std::pair{ L"en", UiLanguage::English },
	std::pair{ L"zh-Hans", UiLanguage::SimplifiedChinese },
	std::pair{ L"zh-Hant", UiLanguage::TraditionalChinese },
	std::pair{ L"ja", UiLanguage::Japanese },
};

inline std::optional<UiLanguage> ParseUiLanguage(std::wstring_view name) noexcept {
	for (const auto& [code, language] : UiLanguageNames) {
		if (name == code) return language;
	}
	return std::nullopt;
}

inline UiLanguage ResolvedUiLanguage() noexcept {
	if (CurrentUiLanguage != UiLanguage::System) return CurrentUiLanguage;
	const auto language = GetUserDefaultUILanguage();
	if (PRIMARYLANGID(language) == LANG_JAPANESE) return UiLanguage::Japanese;
	if (PRIMARYLANGID(language) == LANG_CHINESE) {
		const auto region = SUBLANGID(language);
		return region == SUBLANG_CHINESE_TRADITIONAL || region == SUBLANG_CHINESE_HONGKONG ||
			region == SUBLANG_CHINESE_MACAU ? UiLanguage::TraditionalChinese : UiLanguage::SimplifiedChinese;
	}
	return UiLanguage::English;
}

inline const wchar_t* CurrentUiLanguageName() noexcept {
	for (const auto& [code, language] : UiLanguageNames) {
		if (language == CurrentUiLanguage) return code;
	}
	return L"en";
}

inline const wchar_t* UiText(const wchar_t* english, const wchar_t* simplifiedChinese,
	const wchar_t* traditionalChinese, const wchar_t* japanese) noexcept {
	return Magpie::VnPlayerText(ResolvedUiLanguage(), english, simplifiedChinese, traditionalChinese, japanese);
}

}
