// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "EffectCompiler.h"
#include "EffectDesc.h"
#include "Logger.h"
#include <cstdio>
#include <cwchar>

int wmain(int argc, wchar_t** argv) {
	if (argc != 2) return ERROR_INVALID_PARAMETER;
	using namespace Magpie;
	namespace fs = std::filesystem;
	try {
		const auto payload = fs::canonical(argv[1]);
		if (payload.filename() != L"payload" || !payload.parent_path().filename().native().starts_with(L"package-") ||
			!fs::is_directory(payload / L"effects") || fs::exists(payload / L"cache") ||
			fs::exists(payload / L"compiled-effects")) return ERROR_INVALID_PARAMETER;
		fs::current_path(payload);
		if (!Logger::Get().Initialize(spdlog::level::info, L"effect-bake.log", 200000, 1)) return ERROR_OPEN_FAILED;
		winrt::init_apartment();
		auto apartment = wil::scope_exit([] { winrt::uninit_apartment(); });
		for (const char* name : {
			"Anime4K\\Anime4K_Upscale_Denoise_L",
			"Anime4K\\Anime4K_Upscale_Denoise_VL",
			"Anime4K\\Anime4K_Upscale_Denoise_UL",
			"Anime4K\\Anime4K_Upscale_S",
			"Bicubic",
			"Lanczos",
			"VisualNovel\\VnOutputFit"
		}) {
			for (const auto flags : { EffectCompilerFlags::None, EffectCompilerFlags::NoFP16 }) {
				EffectDesc effect{ .name = name };
				if (EffectCompiler::Compile(effect, flags)) return ERROR_INVALID_DATA;
			}
		}
		// A packaged player reads immutable shader variants. Bake the exact
		// source-verified dispatches that the automatic hardware path requests.
		for (const char* name : {
			"Anime4K\\Anime4K_Upscale_Denoise_L",
			"Anime4K\\Anime4K_Upscale_Denoise_VL",
			"Anime4K\\Anime4K_Upscale_Denoise_UL",
			"CuNNy2\\CuNNy-4x16-NVL",
			"Bicubic"
		}) {
			for (const auto precision : { EffectCompilerFlags::None, EffectCompilerFlags::NoFP16 }) {
				EffectDesc effect{ .name = name };
				std::string_view verified;
				if (EffectCompiler::Compile(effect, precision | EffectCompilerFlags::VnIndirectDispatch,
					nullptr, &verified) || verified.empty()) return ERROR_INVALID_DATA;
			}
		}
		const phmap::flat_hash_map<std::string, float> bicubicParameters{ {"paramB", 0.0f}, {"paramC", 0.5f} };
		for (const auto flags : { EffectCompilerFlags::None, EffectCompilerFlags::VnIndirectDispatch }) {
			EffectDesc bicubic{ .name = "Bicubic" };
			if (EffectCompiler::Compile(bicubic, EffectCompilerFlags::NoFP16 | EffectCompilerFlags::InlineParams | flags,
				&bicubicParameters)) return ERROR_INVALID_DATA;
		}
		EffectDesc fit{ .name = "VisualNovel\\VnOutputFit" };
		if (EffectCompiler::Compile(fit, EffectCompilerFlags::NoFP16 | EffectCompilerFlags::VnIndirectDispatch,
			nullptr)) return ERROR_INVALID_DATA;

		fs::rename(payload / L"cache", payload / L"compiled-effects");
		return ERROR_SUCCESS;
	} catch (const std::exception& error) {
		std::fprintf(stderr, "%s\n", error.what());
		return ERROR_INVALID_DATA;
	} catch (const winrt::hresult_error& error) {
		std::fwprintf(stderr, L"%ls\n", error.message().c_str());
		return ERROR_INVALID_DATA;
	}
}
