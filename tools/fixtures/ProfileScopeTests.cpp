#include "Profiles.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <rapidjson/document.h>

namespace {

const std::wstring runtime = LR"(E:\Original Fixture\nw.exe)";
const std::wstring runtimeAlias = LR"(e:\original fixture\NW.EXE)";
constexpr auto chromiumClass = L"Chrome_WidgetWin_1";
constexpr Vn::WindowProfileScope tyrano{ L"Signal Room", chromiumClass };
constexpr Vn::WindowProfileScope mv{ L"Causeway Dispatch \u591c", chromiumClass };
constexpr Vn::WindowProfileScope otherClass{ mv.title, L"OtherFixtureClass" };

void Require(bool result, const char* message) {
	if (!result) {
		std::cerr << "FAIL: " << message << '\n';
		std::exit(1);
	}
}

void Write(const std::filesystem::path& path, const char* bytes) {
	std::ofstream file(path, std::ios::binary);
	file << bytes;
	file.close();
	Require(bool(file), "write the disposable profile file");
}

std::string Read(const std::filesystem::path& path) {
	std::ifstream file(path, std::ios::binary);
	Require(bool(file), "read the disposable profile file");
	return { std::istreambuf_iterator<char>(file), {} };
}

void ExpectStoredCount(const std::filesystem::path& path, unsigned defaults, unsigned scopes) {
	rapidjson::Document document;
	const std::string data = Read(path);
	document.Parse(data.data(), data.size());
	Require(document.IsObject() && document.HasMember("version") && document["version"].GetUint() == 1,
		"profile version remains readable by the original v1 loader");
	Require(document.HasMember("games") && document["games"].IsArray() && document["games"].Size() == defaults,
		"v1 games contain only executable-level defaults");
	if (scopes) {
		Require(document.HasMember("windowProfiles") && document["windowProfiles"].IsArray() &&
			document["windowProfiles"].Size() == scopes, "exact window overrides have their own optional array");
	} else {
		Require(!document.HasMember("windowProfiles"), "a file with no scopes uses the original v1 shape");
	}
}

void TestMigration(const std::filesystem::path& path) {
	Write(path, R"({"version":1,"games":[{"executable":"E:\\Original Fixture\\nw.exe","effect":3,"gpu":2,"maxEffectRate":28,
		"captureBounds":[0.1,0.2,0.9,0.8],"childViewport":{"version":1,"path":[{"class":"FixtureRender","controlId":7}]}}]})");
	Vn::Profiles profiles(path);
	Require(profiles.Load(), "load an existing v1 executable default");
	const auto fallback = profiles.Find(runtimeAlias);
	Require(fallback.gpu == Vn::Gpu::HighPerformance && !fallback.gpuDevice,
		"legacy GPU preferences load before a named device is selected");
	Vn::Profile artwork;
	artwork.effect = Vn::Effect::Anime4KDenoise;
	Require(profiles.Find(L"new game", tyrano, artwork).effect == Vn::Effect::Anime4KDenoise &&
		profiles.Find(runtimeAlias, tyrano, artwork).effect == Vn::Effect::Lanczos,
		"new player sessions use the artwork preset while old choices survive the upgrade");
	Require(fallback.effect == Vn::Effect::Lanczos && fallback.maxEffectRate == 28 &&
		fallback.captureBounds[1] == 0.2f && fallback.childViewport &&
		fallback.childViewport->path.front().controlId == 7, "legacy profile and crop are unchanged");
	Require(profiles.Find(runtimeAlias, tyrano).maxEffectRate == 28 && !profiles.HasScoped(runtimeAlias, tyrano),
		"v1 inheritance applies to an unsaved exact window");

	Vn::Profile first = fallback;
	first.maxEffectRate = 40;
	first.gpu = Vn::Gpu::Automatic;
	first.gpuDevice = Vn::GpuDevice{ 1, 0x10de, 0x2d18 };
	first.childViewport->path.front().controlId = 498;
	Require(profiles.Save(runtimeAlias, first, tyrano), "save a first title for the same executable");
	Vn::Profile second = fallback;
	second.maxEffectRate = 55;
	second.childViewport->path.front().controlId = 1008;
	constexpr Vn::WindowProfileScope padded{ L"\t\u3000Causeway Dispatch \u591c\u00a0 ", L"\rChrome_WidgetWin_1\t" };
	const auto normalized = Vn::NormalizeWindowProfileScope(padded);
	Require(normalized && *normalized == mv && normalized->title.data() == padded.title.data() + 2 &&
		normalized->windowClass.data() == padded.windowClass.data() + 1,
		"normalization borrows the trimmed title and class and exact equality accepts equivalent padding");
	Require(!Vn::NormalizeWindowProfileScope({ L" \u3000", chromiumClass }) &&
		normalized != Vn::NormalizeWindowProfileScope({ L"causeway Dispatch \u591c", chromiumClass }),
		"normalization rejects Unicode-only whitespace and preserves significant case");
	Require(profiles.Save(runtime, second, padded), "trim and save an exact Unicode window scope");
	Vn::Profile third = fallback;
	third.maxEffectRate = 65;
	Require(profiles.Save(runtime, third, otherClass), "keep a same-title window of another class independent");
	ExpectStoredCount(path, 1, 3);

	Vn::Profiles reloaded(path);
	Require(reloaded.Load(), "reopen scoped v1 profile data");
	Require(reloaded.Find(runtime, tyrano).gpuDevice == first.gpuDevice &&
		reloaded.Find(runtime, mv).gpu == Vn::Gpu::HighPerformance && !reloaded.Find(runtime, mv).gpuDevice,
		"the named GPU round trips without overwriting the inherited GPU preference");
	const auto scopedTyrano = reloaded.Find(runtime, tyrano).childViewport;
	const auto scopedMv = reloaded.Find(runtimeAlias, padded).childViewport;
	Require(scopedTyrano && scopedTyrano->path.front().controlId == 498 &&
		scopedMv && scopedMv->path.front().controlId == 1008 &&
		reloaded.Find(runtimeAlias, otherClass).maxEffectRate == 65,
		"the shared runtime resolves each independently persisted window crop");
	Require(reloaded.HasScoped(runtime, mv) && reloaded.Find(runtime).maxEffectRate == 28 &&
		reloaded.Find(runtime, { L"causeway Dispatch \u591c", chromiumClass }).maxEffectRate == 28 &&
		reloaded.Find(runtime, { mv.title, L"chrome_WidgetWin_1" }).maxEffectRate == 28 &&
		reloaded.Find(runtime, { L"Causeway  Dispatch \u591c", chromiumClass }).maxEffectRate == 28,
		"only the exact trimmed title and class select the override");

	Vn::Profile changed = fallback;
	changed.maxEffectRate = 73;
	Require(reloaded.Save(runtime, changed), "the original write API updates the executable default");
	Require(reloaded.Find(runtime, tyrano).maxEffectRate == 40 && reloaded.Find(runtime, mv).maxEffectRate == 55,
		"updating the default preserves both exact window profiles");
	const std::wstring_view embeddedNull(L"Si\0gnal", 7);
	const wchar_t invalidUtf16[] = { wchar_t(0xd800), 0 };
	Require(!Vn::NormalizeWindowProfileScope({ invalidUtf16, chromiumClass }) &&
		!reloaded.HasScoped(runtime, { embeddedNull, chromiumClass }) &&
		!reloaded.Save(runtime, changed, { L" \u3000", chromiumClass }) &&
		!reloaded.Save(runtime, changed, { invalidUtf16, chromiumClass }) &&
		!reloaded.SaveDefaultForWindow(runtime, changed, { embeddedNull, chromiumClass }),
		"invalid scope cannot silently write an executable default");
	Require(reloaded.Find(runtime, { L"", chromiumClass }).maxEffectRate == 73,
		"invalid or absent scope inherits the executable default");

	const auto beforeFailure = Read(path);
	auto oldScratch = path;
	oldScratch += L".tmp";
	Write(oldScratch, "retain an existing file at the historical temporary name");
	const HANDLE lock = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
	Require(lock != INVALID_HANDLE_VALUE, "pin the old profile to exercise a failed atomic replacement");
	changed.maxEffectRate = 81;
	const bool replaced = reloaded.SaveDefaultForWindow(runtime, changed, tyrano);
	CloseHandle(lock);
	Require(!replaced && Read(path) == beforeFailure && reloaded.HasScoped(runtime, tyrano) &&
		reloaded.Find(runtime).maxEffectRate == 73, "failed atomic replacement keeps old disk and memory state");
	Require(Read(oldScratch) == "retain an existing file at the historical temporary name" &&
		std::distance(std::filesystem::directory_iterator(path.parent_path()), std::filesystem::directory_iterator{}) == 2,
		"failed replacement preserves the pre-existing file and removes only the new temporary file");

	Require(reloaded.SaveDefaultForWindow(runtime, changed, tyrano), "revert only one override to the written default");
	Vn::Profiles inherited(path);
	Require(inherited.Load() && !inherited.HasScoped(runtimeAlias, tyrano) &&
		inherited.Find(runtimeAlias, tyrano).maxEffectRate == 81 && inherited.Find(runtime, mv).maxEffectRate == 55 &&
		inherited.Find(runtimeAlias, otherClass).maxEffectRate == 65,
		"reverting one scope persists executable inheritance and the other overrides");
	ExpectStoredCount(path, 1, 2);
}

void TestUnpairedAndInvalidEntries(const std::filesystem::path& directory) {
	const auto onlyOverride = directory / "scoped-only.json";
	Vn::Profiles standalone(onlyOverride);
	Require(standalone.Load(), "start an empty profile store");
	Vn::Profile scoped;
	scoped.maxEffectRate = 47;
	Require(standalone.Save(runtime, scoped, mv), "save a window scope before the executable has a default");
	ExpectStoredCount(onlyOverride, 0, 1);
	Vn::Profiles loaded(onlyOverride);
	Require(loaded.Load() && loaded.Find(runtime, mv).maxEffectRate == 47 &&
		loaded.Find(runtime).maxEffectRate == 0 && loaded.Find(runtime, tyrano).maxEffectRate == 0,
		"a scoped-only file remains usable and does not change the built-in fallback");
	Require(loaded.SaveDefaultForWindow(runtime, scoped, mv), "revert the last override");
	ExpectStoredCount(onlyOverride, 1, 0);

	const auto invalid = directory / "invalid-scopes.json";
	Write(invalid, R"({"version":1,"games":[{"executable":"E:\\Original Fixture\\nw.exe","maxEffectRate":15}],
		"windowProfiles":[
			false,
			{"executable":"E:\\Original Fixture\\nw.exe","windowTitle":"  ","windowClass":"Chrome_WidgetWin_1","maxEffectRate":100},
			{"executable":"E:\\Original Fixture\\nw.exe","windowTitle":"Signal Room","windowClass":42,"maxEffectRate":200},
			{"executable":"E:\\Original Fixture\\nw.exe","windowTitle":"Signal Room\u0000","windowClass":"Chrome_WidgetWin_1","maxEffectRate":300},
			{"executable":"E:\\Original Fixture\\nw.exe","windowTitle":"Signal Room","windowClass":"Chrome_WidgetWin_1","maxEffectRate":60}
		]})");
	Vn::Profiles withInvalid(invalid);
	Require(withInvalid.Load() && withInvalid.Find(runtime, tyrano).maxEffectRate == 60 &&
		withInvalid.Find(runtime, mv).maxEffectRate == 15, "malformed scopes are skipped alongside valid v1 entries");
}

}

int wmain(int argc, wchar_t** argv) {
	Require(argc == 2, "pass a new disposable work directory on E:");
	const std::filesystem::path work(argv[1]);
	Require(work.is_absolute() && _wcsicmp(work.root_name().c_str(), L"E:") == 0 &&
		std::filesystem::create_directory(work), "create a fresh dedicated evidence directory");
	TestMigration(work / "vn-profiles.json");
	TestUnpairedAndInvalidEntries(work);
	std::cout << "PASS: legacy v1, shared-executable window scopes, exact Unicode match, atomic failure and scoped reversion\n";
	return 0;
}
