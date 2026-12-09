// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <windows.h>
#include <algorithm>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Vn {

namespace PlayerVolumes {

inline DWORD CheckWriteDenial(const wchar_t* path) noexcept {
	// These opens request individual rights on an existing root and never modify it.
	constexpr DWORD rights[] = {FILE_ADD_FILE, FILE_ADD_SUBDIRECTORY, FILE_WRITE_EA, FILE_WRITE_ATTRIBUTES,
		FILE_DELETE_CHILD, DELETE, WRITE_DAC, WRITE_OWNER};
	for (DWORD right : rights) {
		const HANDLE directory = CreateFileW(path, right, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
		if (directory != INVALID_HANDLE_VALUE) {
			CloseHandle(directory);
			return ERROR_WRITE_PROTECT;
		}
		if (GetLastError() != ERROR_ACCESS_DENIED) return ERROR_UNRECOGNIZED_VOLUME;
	}
	return ERROR_SUCCESS;
}

inline DWORD CheckRoot(const wchar_t* path, bool installer, bool& hiddenBootVolume) noexcept {
	const UINT kind = GetDriveTypeW(path);
	if (kind == DRIVE_REMOTE) return ERROR_WRITE_PROTECT;
	if (kind == DRIVE_CDROM) return ERROR_SUCCESS;
	if (!installer && hiddenBootVolume) return CheckWriteDenial(path);

	wchar_t fileSystem[32]{};
	DWORD flags = 0;
	if (!GetVolumeInformationW(path, nullptr, 0, nullptr, nullptr, &flags, fileSystem, ARRAYSIZE(fileSystem))) {
		const DWORD error = GetLastError();
		if (error == ERROR_NOT_READY && kind == DRIVE_REMOVABLE) {
			hiddenBootVolume = false;
			return ERROR_SUCCESS;
		}
		// The installation has verified the volume behind this name. If isolation
		// hides its metadata, also require Windows to deny root write rights now.
		if (!installer && error == ERROR_ACCESS_DENIED) return CheckWriteDenial(path);
		return ERROR_UNRECOGNIZED_VOLUME;
	}
	if ((flags & FILE_PERSISTENT_ACLS) && _wcsicmp(fileSystem, L"NTFS") == 0) {
		hiddenBootVolume = false;
		return installer ? ERROR_SUCCESS : CheckWriteDenial(path);
	}
	if (installer && hiddenBootVolume && kind == DRIVE_FIXED && _wcsicmp(fileSystem, L"FAT32") == 0) {
		return CheckWriteDenial(path);
	}
	return ERROR_WRITE_PROTECT;
}

struct Topology {
	DWORD status = ERROR_UNRECOGNIZED_VOLUME;
	std::string text;
};

inline void AppendPath(std::string& text, std::wstring_view path) {
	constexpr char hex[] = "0123456789abcdef";
	for (wchar_t unit : path) {
		for (int shift = 12; shift >= 0; shift -= 4) text.push_back(hex[(unsigned(unit) >> shift) & 15u]);
	}
	text.push_back('\n');
}

inline Topology Describe(bool installer, std::string_view receipt = {}) {
	struct ThreadErrorMode {
		DWORD original = 0;
		bool set = SetThreadErrorMode(GetThreadErrorMode() | SEM_FAILCRITICALERRORS, &original) != FALSE;
		~ThreadErrorMode() { if (set) SetThreadErrorMode(original, nullptr); }
	} suppressDevicePrompt;
	if (!suppressDevicePrompt.set) return {};

	wchar_t volume[64]{};
	struct VolumeSearch {
		HANDLE handle;
		~VolumeSearch() { if (handle != INVALID_HANDLE_VALUE) FindVolumeClose(handle); }
	} search{FindFirstVolumeW(volume, ARRAYSIZE(volume))};
	if (search.handle == INVALID_HANDLE_VALUE) return {};
	std::vector<std::string> volumes;
	do {
		// The Windows optical device type is read-only. Inserting, ejecting or
		// replacing its media does not change the writable volume inventory.
		if (GetDriveTypeW(volume) == DRIVE_CDROM) continue;

		std::string entry = "volume ";
		AppendPath(entry, volume);
		std::string bootEntry = "boot ";
		AppendPath(bootEntry, volume);
		bool hiddenBootVolume = !installer && receipt.find('\n' + bootEntry) != std::string_view::npos;
		DWORD needed = 0;
		std::vector<wchar_t> buffer(128);
		bool knowPaths = true;
		if (!GetVolumePathNamesForVolumeNameW(volume, buffer.data(), DWORD(buffer.size()), &needed)) {
			const DWORD error = GetLastError();
			if (!installer && !hiddenBootVolume && error == ERROR_ACCESS_DENIED) {
				knowPaths = false;
			} else {
				if (error != ERROR_MORE_DATA || needed > 131072 || needed <= buffer.size()) return {};
				buffer.resize(needed);
				if (!GetVolumePathNamesForVolumeNameW(volume, buffer.data(), DWORD(buffer.size()), &needed)) return {};
			}
		}
		std::vector<std::wstring_view> paths;
		if (knowPaths) {
			for (const wchar_t* path = buffer.data(); *path;) {
				const auto& alias = paths.emplace_back(path);
				path += alias.size() + 1;
			}
		}
		if (!paths.empty() && std::ranges::all_of(paths, [](std::wstring_view path) {
			return GetDriveTypeW(path.data()) == DRIVE_CDROM;
		})) continue;

		if (installer && paths.empty()) hiddenBootVolume = true;
		if (paths.empty()) {
			if (const DWORD result = CheckRoot(volume, installer, hiddenBootVolume)) return {result, {}};
		} else {
			if (hiddenBootVolume) return {ERROR_WRITE_PROTECT, {}};
			for (std::wstring_view path : paths) {
				if (const DWORD result = CheckRoot(path.data(), installer, hiddenBootVolume)) return {result, {}};
			}
		}
		if (hiddenBootVolume) entry += bootEntry;
		volumes.push_back(std::move(entry));
	} while (FindNextVolumeW(search.handle, volume, ARRAYSIZE(volume)));
	if (GetLastError() != ERROR_NO_MORE_FILES) return {};
	std::sort(volumes.begin(), volumes.end());
	std::string topology = "VN-NTFS-VOLUMES-3\n";
	for (const auto& entry : volumes) topology += entry;

	// Mapped drives may have no local volume GUID.
	const DWORD letters = GetLogicalDrives();
	if (!letters) return {};
	wchar_t root[] = L"A:\\";
	for (unsigned i = 0; i < 26; ++i) {
		if (!(letters & (1u << i))) continue;
		root[0] = wchar_t(L'A' + i);
		if (GetDriveTypeW(root) == DRIVE_CDROM) continue;
		bool hiddenBootVolume = false;
		if (const DWORD result = CheckRoot(root, installer, hiddenBootVolume)) return {result, {}};
		topology += std::string("drive ") + char(root[0]) + '\n';
	}
	return {ERROR_SUCCESS, std::move(topology)};
}

inline DWORD CheckInstalled(const std::filesystem::path& directory) noexcept {
	try {
		std::ifstream verified(directory / L"NTFS-VOLUMES.txt", std::ios::binary | std::ios::ate);
		if (!verified) return ERROR_UNRECOGNIZED_VOLUME;
		const auto length = verified.tellg();
		if (length <= 0 || length > 1024 * 1024) return ERROR_UNRECOGNIZED_VOLUME;
		std::string expected(size_t(length), '\0');
		if (!verified.seekg(0).read(expected.data(), std::streamsize(length))) return ERROR_UNRECOGNIZED_VOLUME;
		const auto current = Describe(false, expected);
		if (current.status) return current.status;
		return expected == current.text ? ERROR_SUCCESS : ERROR_WRITE_PROTECT;
	} catch (const std::exception&) {
		return ERROR_UNRECOGNIZED_VOLUME;
	}
}

}
}
