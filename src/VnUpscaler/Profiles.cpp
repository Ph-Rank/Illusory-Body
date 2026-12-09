// SPDX-License-Identifier: GPL-3.0-only

#include "pch.h"
#include "Profiles.h"
#include "StrHelper.h"
#include <cmath>
#include <fstream>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

namespace Vn {
namespace {

constexpr unsigned Version = 1;
constexpr uintmax_t MaxProfileFileBytes = 1024 * 1024;
using Writer = rapidjson::Writer<rapidjson::StringBuffer>;

bool IsStoredText(std::wstring_view value) noexcept {
	return !value.empty() && value.find(L'\0') == std::wstring_view::npos;
}

bool WindowSpace(wchar_t value) noexcept {
	WORD type = 0;
	return GetStringTypeW(CT_CTYPE1, &value, 1, &type) && (type & C1_SPACE);
}

std::wstring_view TrimWindowText(std::wstring_view text) noexcept {
	while (!text.empty() && WindowSpace(text.front())) {
		text.remove_prefix(1);
	}
	while (!text.empty() && WindowSpace(text.back())) {
		text.remove_suffix(1);
	}
	return text;
}

bool IsWindowKeyField(std::wstring_view text) noexcept {
	return IsStoredText(text) && text.size() <= MaxProfileFileBytes &&
		WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), int(text.size()),
			nullptr, 0, nullptr, nullptr) > 0;
}

std::optional<std::pair<std::wstring, std::wstring>> MakeWindowKey(WindowProfileScope scope) {
	if (const auto normalized = NormalizeWindowProfileScope(scope)) {
		return std::pair(std::wstring(normalized->title), std::wstring(normalized->windowClass));
	}
	return std::nullopt;
}

std::wstring ReadText(const rapidjson::Value& object, const char* key) {
	const auto entry = object.FindMember(key);
	if (entry == object.MemberEnd() || !entry->value.IsString()) {
		return {};
	}
	const auto& value = entry->value;
	return Magpie::StrHelper::UTF8ToUTF16(std::string_view(value.GetString(), value.GetStringLength()));
}

void WriteText(Writer& writer, const char* key, std::wstring_view value) {
	const std::string utf8 = Magpie::StrHelper::UTF16ToUTF8(value);
	writer.Key(key);
	writer.String(utf8.data(), rapidjson::SizeType(utf8.size()));
}

bool IsBound(float value) noexcept {
	return std::isfinite(value) && value >= 0.0f && value <= 1.0f;
}

template<class Enum>
Enum ReadEnum(const rapidjson::Value& object, const char* key, Enum fallback) {
	const auto value = object.FindMember(key);
	if (value == object.MemberEnd() || !value->value.IsUint() || value->value.GetUint() >= unsigned(Enum::Count)) {
		return fallback;
	}
	return Enum(value->value.GetUint());
}

bool ReadBool(const rapidjson::Value& object, const char* key) {
	const auto value = object.FindMember(key);
	return value != object.MemberEnd() && value->value.IsTrue();
}

std::optional<ChildViewportSelector> ReadChildViewport(const rapidjson::Value& object) {
	const auto entry = object.FindMember("childViewport");
	if (entry == object.MemberEnd() || !entry->value.IsObject()) {
		return std::nullopt;
	}
	const auto version = entry->value.FindMember("version");
	const auto path = entry->value.FindMember("path");
	if (version == entry->value.MemberEnd() || !version->value.IsUint() ||
		path == entry->value.MemberEnd() || !path->value.IsArray() || path->value.Size() > 32) {
		return std::nullopt;
	}
	ChildViewportSelector selector{ version->value.GetUint() };
	for (const auto& segment : path->value.GetArray()) {
		if (!segment.IsObject() || !segment.HasMember("class") || !segment["class"].IsString() ||
			!segment.HasMember("controlId") || !segment["controlId"].IsUint()) {
			return std::nullopt;
		}
		const auto& name = segment["class"];
		const auto converted = Magpie::StrHelper::UTF8ToUTF16(
			std::string_view(name.GetString(), name.GetStringLength()));
		selector.path.push_back({ converted, segment["controlId"].GetUint() });
	}
	return ValidChildViewportSelector(selector) ? std::optional(std::move(selector)) : std::nullopt;
}

Profile ReadProfile(const rapidjson::Value& object) {
	Profile profile;
	profile.childViewport = ReadChildViewport(object);
	profile.effect = ReadEnum(object, "effect", profile.effect);
	profile.capture = ReadEnum(object, "capture", profile.capture);
	profile.gpu = ReadEnum(object, "gpu", profile.gpu);
	const auto adapter = object.FindMember("gpuDevice");
	if (adapter != object.MemberEnd() && adapter->value.IsArray() && adapter->value.Size() == 3) {
		const auto values = adapter->value.GetArray();
		if (values[0].IsUint() && values[1].IsUint() && values[2].IsUint()) {
			const GpuDevice device{ values[0].GetUint(), values[1].GetUint(), values[2].GetUint() };
			if (device.IsValid()) profile.gpuDevice = device;
		}
	}
	const auto maxRate = object.FindMember("maxEffectRate");
	if (maxRate != object.MemberEnd() && maxRate->value.IsUint() && maxRate->value.GetUint() <= 1000) {
		profile.maxEffectRate = maxRate->value.GetUint();
	}
	profile.alignedInput = ReadBool(object, "alignedInput");
	profile.streaming = !profile.alignedInput && ReadBool(object, "streaming");
	profile.windowed = ReadBool(object, "windowed");
	profile.dirtyRegions = ReadBool(object, "dirtyRegions");
	profile.indirectRegions = ReadBool(object, "indirectRegions");
	const auto display = object.FindMember("outputDisplay");
	if (display != object.MemberEnd() && display->value.IsString() && display->value.GetStringLength() < 64) {
		profile.outputDisplay = Magpie::StrHelper::UTF8ToUTF16(
			std::string_view(display->value.GetString(), display->value.GetStringLength()));
	}
	const auto target = object.FindMember("outputDisplayTarget");
	if (target != object.MemberEnd() && target->value.IsString() && target->value.GetStringLength() < 512) {
		auto name = Magpie::StrHelper::UTF8ToUTF16(std::string_view(target->value.GetString(), target->value.GetStringLength()));
		if (name.size() < 128 && name.find(L'\0') == std::wstring::npos) {
			profile.outputDisplayTarget = std::move(name);
		}
	}

	const auto crop = object.FindMember("captureBounds");
	if (crop != object.MemberEnd() && crop->value.IsArray() && crop->value.Size() == 4) {
		const auto values = crop->value.GetArray();
		if (std::ranges::all_of(values, [](const auto& value) { return value.IsNumber(); })) {
			const std::array bounds{ values[0].GetFloat(), values[1].GetFloat(), values[2].GetFloat(), values[3].GetFloat() };
			if (ValidBounds(bounds)) {
				profile.captureBounds = bounds;
			}
		}
	}

	const auto mask = object.FindMember("dialogue");
	if (mask != object.MemberEnd() && mask->value.IsArray() && mask->value.Size() == 6) {
		const auto values = mask->value.GetArray();
		if (std::ranges::all_of(values, [](const auto& value) { return value.IsNumber(); })) {
			const Dialogue dialogue{
				.bounds = { values[0].GetFloat(), values[1].GetFloat(), values[2].GetFloat(), values[3].GetFloat() },
				.feather = values[4].GetFloat(),
				.strength = values[5].GetFloat()
			};
			if (ValidDialogue(dialogue)) {
				profile.dialogue = dialogue;
			}
		}
	}
	return profile;
}

bool IsValidProfile(const Profile& profile) noexcept {
	return profile.maxEffectRate <= 1000 && ValidDialogue(profile.dialogue) && ValidBounds(profile.captureBounds) &&
		(!profile.gpuDevice || profile.gpuDevice->IsValid()) &&
		(!profile.childViewport || (profile.childViewport->path.size() <= 32 &&
			ValidChildViewportSelector(*profile.childViewport)));
}

void WriteProfile(Writer& writer, const std::wstring& exe, const Profile& profile, WindowProfileScope scope = {}) {
	writer.StartObject();
	WriteText(writer, "executable", exe);
	if (!scope.title.empty()) {
		WriteText(writer, "windowTitle", scope.title);
		WriteText(writer, "windowClass", scope.windowClass);
	}
	writer.Key("effect");
	writer.Uint(unsigned(profile.effect));
	writer.Key("capture");
	writer.Uint(unsigned(profile.capture));
	writer.Key("gpu");
	writer.Uint(unsigned(profile.gpu));
	if (const auto& adapter = profile.gpuDevice; adapter && adapter->IsValid()) {
		writer.Key("gpuDevice");
		writer.StartArray();
		writer.Uint(adapter->index);
		writer.Uint(adapter->vendor);
		writer.Uint(adapter->device);
		writer.EndArray();
	}
	writer.Key("maxEffectRate");
	writer.Uint(profile.maxEffectRate);
	writer.Key("streaming");
	writer.Bool(profile.streaming);
	writer.Key("alignedInput");
	writer.Bool(profile.alignedInput);
	writer.Key("dirtyRegions");
	writer.Bool(profile.dirtyRegions);
	writer.Key("indirectRegions");
	writer.Bool(profile.indirectRegions);
	writer.Key("windowed");
	writer.Bool(profile.windowed);
	WriteText(writer, "outputDisplay", profile.outputDisplay);
	if (!profile.outputDisplayTarget.empty()) {
		WriteText(writer, "outputDisplayTarget", profile.outputDisplayTarget);
	}
	writer.Key("captureBounds");
	writer.StartArray();
	for (float bound : profile.captureBounds) {
		writer.Double(bound);
	}
	writer.EndArray();
	if (profile.childViewport) {
		writer.Key("childViewport");
		writer.StartObject();
		writer.Key("version");
		writer.Uint(profile.childViewport->version);
		writer.Key("path");
		writer.StartArray();
		for (const auto& segment : profile.childViewport->path) {
			writer.StartObject();
			WriteText(writer, "class", segment.className);
			writer.Key("controlId");
			writer.Uint(segment.controlId);
			writer.EndObject();
		}
		writer.EndArray();
		writer.EndObject();
	}
	writer.Key("dialogue");
	writer.StartArray();
	for (float bound : profile.dialogue.bounds) {
		writer.Double(bound);
	}
	writer.Double(profile.dialogue.feather);
	writer.Double(profile.dialogue.strength);
	writer.EndArray();
	writer.EndObject();
}

}

std::optional<std::wstring_view> NormalizeWindowProfileKeyField(std::wstring_view text) noexcept {
	text = TrimWindowText(text);
	return IsWindowKeyField(text) ? std::optional(text) : std::nullopt;
}

std::optional<WindowProfileScope> NormalizeWindowProfileScope(WindowProfileScope scope) noexcept {
	const auto title = NormalizeWindowProfileKeyField(scope.title);
	const auto windowClass = NormalizeWindowProfileKeyField(scope.windowClass);
	if (!title || !windowClass) {
		return std::nullopt;
	}
	return WindowProfileScope{ *title, *windowClass };
}

bool ValidBounds(const std::array<float, 4>& bounds) noexcept {
	return std::ranges::all_of(bounds, IsBound)
		&& bounds[0] < bounds[2] && bounds[1] < bounds[3];
}

bool ValidDialogue(const Dialogue& dialogue) noexcept {
	return ValidBounds(dialogue.bounds)
		&& std::isfinite(dialogue.feather) && dialogue.feather >= 0.0f && dialogue.feather <= 64.0f
		&& IsBound(dialogue.strength);
}

bool Profiles::PathLess::operator()(const std::wstring& left, const std::wstring& right) const noexcept {
	return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_LESS_THAN;
}

bool Profiles::Load() {
	std::error_code error;
	const bool exists = std::filesystem::exists(_file, error);
	if (error) {
		return false;
	}
	if (!exists) {
		_loaded = true;
		return true;
	}

	const auto length = std::filesystem::file_size(_file, error);
	if (error || !length || length > MaxProfileFileBytes) {
		return false;
	}

	std::string bytes(size_t(length), '\0');
	std::ifstream stream(_file, std::ios::binary);
	if (!stream.read(bytes.data(), std::streamsize(bytes.size()))) {
		return false;
	}

	rapidjson::Document root;
	root.Parse<rapidjson::kParseValidateEncodingFlag>(bytes.data(), bytes.size());
	if (!root.IsObject() || !root.HasMember("version") || !root["version"].IsUint()
		|| root["version"].GetUint() != Version || !root.HasMember("games") || !root["games"].IsArray()) {
		return false;
	}

	ProfileMap titles;
	for (const auto& game : root["games"].GetArray()) {
		if (!game.IsObject()) {
			continue;
		}
		auto path = ReadText(game, "executable");
		if (IsStoredText(path)) {
			titles[std::move(path)].fallback = ReadProfile(game);
		}
	}
	const auto windowProfiles = root.FindMember("windowProfiles");
	if (windowProfiles != root.MemberEnd() && windowProfiles->value.IsArray()) {
		for (const auto& game : windowProfiles->value.GetArray()) {
			if (!game.IsObject()) {
				continue;
			}
			auto path = ReadText(game, "executable");
			const auto title = ReadText(game, "windowTitle");
			const auto windowClass = ReadText(game, "windowClass");
			auto key = MakeWindowKey({ title, windowClass });
			if (IsStoredText(path) && key) {
				titles[std::move(path)].windows.insert_or_assign(std::move(*key), ReadProfile(game));
			}
		}
	}

	_titles = std::move(titles);
	_loaded = true;
	return true;
}

Profile Profiles::Find(const std::wstring& executable) const {
	return Find(executable, {});
}

Profile Profiles::Find(const std::wstring& executable, WindowProfileScope scope, const Profile& defaults) const {
	const auto found = _titles.find(executable);
	if (found == _titles.end()) {
		return defaults;
	}
	if (const auto key = MakeWindowKey(scope)) {
		const auto scoped = found->second.windows.find(*key);
		if (scoped != found->second.windows.end()) {
			return scoped->second;
		}
	}
	return found->second.fallback.value_or(defaults);
}

bool Profiles::HasScoped(const std::wstring& executable, WindowProfileScope scope) const {
	const auto found = _titles.find(executable);
	const auto key = MakeWindowKey(scope);
	return found != _titles.end() && key && found->second.windows.contains(*key);
}

bool Profiles::Save(const std::wstring& executable, const Profile& profile) {
	if (!_loaded || !IsStoredText(executable) || !IsValidProfile(profile)) {
		return false;
	}

	auto pending = _titles;
	pending[executable].fallback = profile;
	return _Write(std::move(pending));
}

bool Profiles::Save(const std::wstring& executable, const Profile& profile, WindowProfileScope scope) {
	auto key = MakeWindowKey(scope);
	if (!_loaded || !IsStoredText(executable) || !IsValidProfile(profile) || !key) {
		return false;
	}

	auto pending = _titles;
	pending[executable].windows.insert_or_assign(std::move(*key), profile);
	return _Write(std::move(pending));
}

bool Profiles::SaveDefaultForWindow(const std::wstring& executable, const Profile& profile, WindowProfileScope scope) {
	const auto key = MakeWindowKey(scope);
	if (!_loaded || !IsStoredText(executable) || !IsValidProfile(profile) || !key) {
		return false;
	}

	auto pending = _titles;
	auto& game = pending[executable];
	game.fallback = profile;
	game.windows.erase(*key);
	return _Write(std::move(pending));
}

bool Profiles::_Write(ProfileMap&& pending) {
	rapidjson::StringBuffer buffer;
	Writer writer(buffer);
	writer.StartObject();
	writer.Key("version");
	writer.Uint(Version);
	writer.Key("games");
	writer.StartArray();
	for (const auto& [path, game] : pending) {
		if (game.fallback) {
			WriteProfile(writer, path, *game.fallback);
		}
	}
	writer.EndArray();
	if (std::ranges::any_of(pending, [](const auto& item) { return !item.second.windows.empty(); })) {
		writer.Key("windowProfiles");
		writer.StartArray();
		for (const auto& [path, game] : pending) {
			for (const auto& [window, settings] : game.windows) {
				WriteProfile(writer, path, settings, { window.first, window.second });
			}
		}
		writer.EndArray();
	}
	writer.EndObject();
	if (buffer.GetSize() > MaxProfileFileBytes) {
		return false;
	}

	std::error_code error;
	std::filesystem::create_directories(_file.parent_path(), error);
	if (error) {
		return false;
	}
	const DWORD directory = GetFileAttributesW(_file.parent_path().c_str());
	if (directory == INVALID_FILE_ATTRIBUTES || (directory & FILE_ATTRIBUTE_REPARSE_POINT)) return false;

	GUID transaction{};
	wchar_t identifier[39]{};
	if (FAILED(CoCreateGuid(&transaction)) || !StringFromGUID2(transaction, identifier, ARRAYSIZE(identifier))) return false;
	auto temporary = _file;
	temporary += identifier;
	temporary += L".tmp";
	wil::unique_hfile staged(CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
	if (!staged) return false;
	auto cleanup = wil::scope_exit([&] {
		staged.reset();
		DeleteFileW(temporary.c_str());
	});
	DWORD written = 0;
	if (!WriteFile(staged.get(), buffer.GetString(), DWORD(buffer.GetSize()), &written, nullptr) ||
		written != buffer.GetSize() || !FlushFileBuffers(staged.get())) return false;
	staged.reset();

	if (!MoveFileExW(temporary.c_str(), _file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
		return false;
	}
	cleanup.release();
	_titles = std::move(pending);
	return true;
}

}
