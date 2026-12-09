// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "VnShortcutAppearance.h"
#include "Win32Helper.h"
#include <fstream>
#include <shlobj.h>

namespace Magpie {
namespace {

constexpr wchar_t ThemeKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";

std::filesystem::path InstalledShortcut(const std::filesystem::path& runtime) {
	std::ifstream record(runtime / L"ShellShortcut.path", std::ios::binary);
	std::array<char8_t, 4096> pathText{};
	if (!record) return {};
	record.read(reinterpret_cast<char*>(pathText.data()), pathText.size());
	const auto length = size_t(record.gcount());
	if (length == 0 || length == pathText.size()) return {};

	std::filesystem::path shortcut(std::u8string_view(pathText.data(), length));
	const auto& native = shortcut.native();
	if (!shortcut.is_absolute() || shortcut.root_name().native().size() != 2 ||
		native[1] != L':' || native.find(L':', 2) != std::wstring::npos ||
		shortcut != shortcut.lexically_normal() || shortcut.filename() != L"Illusory Body.lnk") return {};

	const UINT driveType = GetDriveTypeW(shortcut.root_path().c_str());
	if (driveType != DRIVE_FIXED && driveType != DRIVE_REMOVABLE) return {};
	return shortcut;
}

void UpdateShortcut(const std::filesystem::path& shortcut, const std::filesystem::path& icon,
	PCIDLIST_ABSOLUTE expectedTarget) {
	const DWORD attributes = GetFileAttributesW(shortcut.c_str());
	if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) return;

	const auto link = winrt::create_instance<IShellLinkW>(CLSID_ShellLink);
	const auto file = link.as<IPersistFile>();
	if (FAILED(file->Load(shortcut.c_str(), STGM_READ))) return;
	PIDLIST_ABSOLUTE target = nullptr;
	if (FAILED(link->GetIDList(&target)) || !target) return;
	const auto freeTarget = wil::scope_exit([&] { CoTaskMemFree(target); });
	if (!ILIsEqual(expectedTarget, target)) return;

	wchar_t current[32768]{};
	int index = 0;
	if (SUCCEEDED(link->GetIconLocation(current, ARRAYSIZE(current), &index)) && index == 0 &&
		CompareStringOrdinal(current, -1, icon.c_str(), -1, TRUE) == CSTR_EQUAL) return;
	if (FAILED(link->SetIconLocation(icon.c_str(), 0)) || FAILED(file->Save(shortcut.c_str(), TRUE))) return;
	SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, shortcut.c_str(), nullptr);
}

void Watch(std::stop_token stop, HANDLE player, const std::wstring& applicationId) noexcept {
	try {
		const auto runtime = Win32Helper::GetExePath().parent_path();
		const auto shortcut = InstalledShortcut(runtime);
		if (shortcut.empty()) return;

		winrt::init_apartment(winrt::apartment_type::single_threaded);
		const auto uninitialize = wil::scope_exit([] { winrt::uninit_apartment(); });
		PIDLIST_ABSOLUTE target = nullptr;
		const std::wstring app = L"shell:AppsFolder\\" + applicationId;
		if (FAILED(SHParseDisplayName(app.c_str(), nullptr, &target, 0, nullptr)) || !target) return;
		const auto freeTarget = wil::scope_exit([&] { CoTaskMemFree(target); });

		HKEY theme = nullptr;
		if (RegOpenKeyExW(HKEY_CURRENT_USER, ThemeKey, 0, KEY_QUERY_VALUE | KEY_NOTIFY, &theme) != ERROR_SUCCESS) return;
		const auto closeTheme = wil::scope_exit([&] { RegCloseKey(theme); });
		wil::unique_handle changed(CreateEventW(nullptr, FALSE, FALSE, nullptr));
		wil::unique_handle stopping(CreateEventW(nullptr, TRUE, FALSE, nullptr));
		if (!changed || !stopping) return;
		std::stop_callback cancel(stop, [&] { SetEvent(stopping.get()); });
		const HANDLE handles[] = { player, stopping.get(), changed.get() };

		// Explorer can cache each icon variant independently while the launch target stays the same.
		do {
			if (RegNotifyChangeKeyValue(theme, FALSE, REG_NOTIFY_CHANGE_LAST_SET, changed.get(), TRUE) != ERROR_SUCCESS) return;
			DWORD light = 0;
			DWORD size = sizeof(light);
			RegGetValueW(theme, nullptr, L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
			UpdateShortcut(shortcut, runtime / L"Brand" / (light ? L"AppIcon.light.ico" : L"AppIcon.dark.ico"), target);
		} while (WaitForMultipleObjects(ARRAYSIZE(handles), handles, FALSE, INFINITE) == WAIT_OBJECT_0 + 2);
	} catch (const winrt::hresult_error&) {
	} catch (const std::exception&) {
	}
}

}

std::jthread WatchVnShortcutAppearance(HANDLE player, std::wstring_view applicationId) noexcept {
	try {
		return std::jthread(Watch, player, std::wstring(applicationId));
	} catch (const std::exception&) {
		return {};
	}
}

}
