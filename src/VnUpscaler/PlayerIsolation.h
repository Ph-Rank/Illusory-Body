// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <appmodel.h>
#include "Win32Helper.h"

namespace Vn {

// AppSilo is mandatory for the player, including direct and command-line launches.
// Checking the token also covers running an extracted copy of a packaged binary.
inline bool IsIsolatedPlayer() noexcept {
	DWORD container = 0, silo = 0, uiAccess = 0, size = 0;
	const HANDLE token = GetCurrentProcessToken();
	if (!GetTokenInformation(token, TokenIsAppContainer, &container, sizeof(container), &size) || !container ||
		!GetTokenInformation(token, TokenIsAppSilo, &silo, sizeof(silo), &size) || !silo ||
		!GetTokenInformation(token, TokenUIAccess, &uiAccess, sizeof(uiAccess), &size) || uiAccess) return false;
	wchar_t name[PACKAGE_FAMILY_NAME_MAX_LENGTH + 1]{};
	UINT32 length = ARRAYSIZE(name);
	return GetCurrentPackageFamilyName(&length, name) == ERROR_SUCCESS &&
		std::wstring_view(name) == L"VNUpscaler.Player_mr0h90p6xb9sy";
}

inline bool SupportsWin32Isolation() noexcept {
	return Magpie::Win32Helper::GetOSVersion() >= Magpie::Version(10, 0, VN_FILE_ISOLATION_MIN_BUILD);
}

}
