// SPDX-License-Identifier: GPL-3.0-only
#include "VnSharedViewport.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <memory>
#include <string_view>

namespace Magpie {
namespace {

constexpr std::string_view Header = "vn-shared-viewport 1";
const HRESULT Invalid = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
constexpr unsigned MaxDimension = D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION;

bool SameTextureName(std::string_view text, std::wstring_view name) noexcept {
	return std::ranges::equal(text, name, [](char a, wchar_t b) { return wchar_t(a) == b; });
}

bool Valid(const VnSharedTextureInfo& texture, const VnSharedViewportInfo& viewport) noexcept {
	const auto& [source, sourcePid, client, captured] = viewport;
	if (texture.name.empty() || texture.name.size() > 128 || !texture.width || texture.width > MaxDimension ||
		!texture.height || texture.height > MaxDimension ||
		!std::ranges::all_of(texture.name, [](wchar_t c) { return c >= L'!' && c <= L'~'; }) ||
		!source || !sourcePid || client.cx <= 0 || client.cy <= 0 ||
		unsigned(client.cx) > MaxDimension || unsigned(client.cy) > MaxDimension ||
		captured.left < 0 || captured.top < 0 || captured.right > client.cx || captured.bottom > client.cy ||
		captured.right <= captured.left || captured.bottom <= captured.top) {
		return false;
	}
	const LONG width = captured.right - captured.left;
	const LONG height = captured.bottom - captured.top;
	const auto difference = int64_t(width) * texture.height - int64_t(height) * texture.width;
	const auto tolerance = (std::max)(width, height);
	return difference >= -tolerance && difference <= tolerance;
}

template<class Integer>
bool Take(std::string_view& line, Integer& value) noexcept {
	if (line.empty()) {
		return false;
	}
	const auto end = line.data() + line.size();
	const auto [after, error] = std::from_chars(line.data(), end, value);
	if (error != std::errc{}) {
		return false;
	}
	if (after == end) {
		line = {};
		return true;
	}
	if (*after != ' ' || after + 1 == end) {
		return false;
	}
	line.remove_prefix(size_t(after + 1 - line.data()));
	return true;
}

}

VnSharedViewportManifest::~VnSharedViewportManifest() {
	if (_file != INVALID_HANDLE_VALUE) {
		CloseHandle(_file);
	}
}

HRESULT VnSharedViewportManifest::Create(const wchar_t* path) noexcept {
	if (!path || !*path || _file != INVALID_HANDLE_VALUE) {
		return E_INVALIDARG;
	}
	_file = CreateFileW(path, GENERIC_WRITE | DELETE, FILE_SHARE_READ, nullptr, CREATE_NEW,
		FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
	return _file == INVALID_HANDLE_VALUE ? HRESULT_FROM_WIN32(GetLastError()) : S_OK;
}

HRESULT VnSharedViewportManifest::Write(const VnSharedTextureInfo& texture, const VnSharedViewportInfo& viewport) noexcept {
	if (_file == INVALID_HANDLE_VALUE || !Valid(texture, viewport)) {
		return E_INVALIDARG;
	}
	try {
		const auto& [source, sourcePid, client, rect] = viewport;
		std::string bytes(Header);
		bytes.push_back('\n');
		for (wchar_t letter : texture.name) {
			bytes.push_back(static_cast<char>(letter));
		}
		bytes += '\n' +
			std::to_string(GetCurrentProcessId()) + ' ' + std::to_string(sourcePid) + ' ' +
			std::to_string(reinterpret_cast<UINT_PTR>(source)) + '\n' +
			std::to_string(client.cx) + ' ' + std::to_string(client.cy) + '\n' +
			std::to_string(rect.left) + ' ' + std::to_string(rect.top) + ' ' +
			std::to_string(rect.right) + ' ' + std::to_string(rect.bottom) + '\n' +
			std::to_string(texture.width) + ' ' + std::to_string(texture.height) + '\n';
		DWORD written = 0;
		if (!SetFilePointerEx(_file, {}, nullptr, FILE_BEGIN) ||
			!WriteFile(_file, bytes.data(), DWORD(bytes.size()), &written, nullptr) || !SetEndOfFile(_file)) {
			return HRESULT_FROM_WIN32(GetLastError());
		}
		return written == bytes.size() ? S_OK : HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
	} catch (const std::bad_alloc&) {
		return E_OUTOFMEMORY;
	}
}

void VnSharedViewportManifest::Clear() noexcept {
	if (_file != INVALID_HANDLE_VALUE && SetFilePointerEx(_file, {}, nullptr, FILE_BEGIN)) {
		SetEndOfFile(_file);
	}
}

HRESULT VnReadSharedViewport(const wchar_t* path, const VnSharedTextureInfo& texture,
	DWORD producerPid, VnSharedViewportInfo& viewport) noexcept {
	if (!path || !*path || !producerPid) {
		return E_INVALIDARG;
	}
	HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) {
		return HRESULT_FROM_WIN32(GetLastError());
	}
	const std::unique_ptr<void, decltype(&CloseHandle)> owned(file, CloseHandle);
	if (GetFileType(file) != FILE_TYPE_DISK) {
		return Invalid;
	}
	std::array<char, 512> buffer{};
	DWORD size = 0;
	if (!ReadFile(file, buffer.data(), DWORD(buffer.size()), &size, nullptr)) {
		return HRESULT_FROM_WIN32(GetLastError());
	}
	if (!size) {
		return E_PENDING;
	}
	if (size == buffer.size()) {
		return Invalid;
	}
	std::string_view text(buffer.data(), size);
	std::array<std::string_view, 6> lines{};
	for (auto& line : lines) {
		const size_t newline = text.find('\n');
		if (newline == std::string_view::npos) {
			return E_PENDING;
		}
		line = text.substr(0, newline);
		text.remove_prefix(newline + 1);
	}
	if (!text.empty() || lines[0] != Header || !SameTextureName(lines[1], texture.name)) {
		return Invalid;
	}
	VnSharedViewportInfo candidate;
	auto& rect = candidate.captured;
	DWORD owner = 0;
	UINT_PTR handle = 0;
	UINT width = 0, height = 0;
	if (!Take(lines[2], owner) || owner != producerPid || !Take(lines[2], candidate.sourcePid) ||
		!Take(lines[2], handle) || !lines[2].empty() || !Take(lines[3], candidate.client.cx) ||
		!Take(lines[3], candidate.client.cy) || !lines[3].empty() ||
		!Take(lines[4], rect.left) || !Take(lines[4], rect.top) || !Take(lines[4], rect.right) ||
		!Take(lines[4], rect.bottom) || !lines[4].empty() ||
		!Take(lines[5], width) || width != texture.width ||
		!Take(lines[5], height) || height != texture.height || !lines[5].empty()) {
		return Invalid;
	}
	candidate.source = reinterpret_cast<HWND>(handle);
	if (!Valid(texture, candidate)) {
		return Invalid;
	}
	viewport = candidate;
	return S_OK;
}

}
