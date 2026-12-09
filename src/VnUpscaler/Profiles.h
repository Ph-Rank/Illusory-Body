// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "ChildViewport.h"
#include <array>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace Vn {

enum class Effect {
	CuNNy, DialogueClamp, DialogueBilinear, Lanczos, CuNNyFast, FsrcnnxLineArt, Anime4KSmall,
	BitmapDialogue, ArtCnn, RavuLite, RavuCuNNyDialogue, PixelArt, Anime4KDenoise, Count
};
enum class Capture { Graphics, Gdi, Dwm, Automatic, Count };
enum class Gpu { Automatic, MinimumPower, HighPerformance, Count };

struct GpuDevice {
	uint32_t index = 0;
	uint32_t vendor = 0;
	uint32_t device = 0;

	bool IsValid() const noexcept {
		return index <= 0x7fffffffu && vendor > 0 && vendor <= 0xffffu && device > 0 && device <= 0xffffu;
	}
	bool operator==(const GpuDevice&) const = default;
};

struct Dialogue {
	std::array<float, 4> bounds = { 0.04f, 0.72f, 0.96f, 0.96f };
	float feather = 8.0f;
	float strength = 1.0f;
};

struct Profile {
	Effect effect = Effect::CuNNy;
	Capture capture = Capture::Automatic;
	Gpu gpu = Gpu::Automatic;
	std::optional<GpuDevice> gpuDevice;
	uint32_t maxEffectRate = 0;
	bool streaming = false;
	bool alignedInput = false;
	bool dirtyRegions = false;
	bool indirectRegions = false;
	bool windowed = false;
	std::wstring outputDisplay;
	std::wstring outputDisplayTarget;
	Dialogue dialogue;
	std::array<float, 4> captureBounds{ 0, 0, 1, 1 };
	std::optional<ChildViewportSelector> childViewport;
};

struct WindowProfileScope {
	// Lookups compare the trimmed title and class exactly within one executable path.
	std::wstring_view title;
	std::wstring_view windowClass;
	bool operator==(const WindowProfileScope&) const = default;
};

// The output views borrow the character storage of the input.
std::optional<WindowProfileScope> NormalizeWindowProfileScope(WindowProfileScope scope) noexcept;
std::optional<std::wstring_view> NormalizeWindowProfileKeyField(std::wstring_view text) noexcept;

class Profiles final {
public:
	explicit Profiles(std::filesystem::path file) : _file(std::move(file)) {}

	bool Load();
	Profile Find(const std::wstring& executable) const;
	Profile Find(const std::wstring& executable, WindowProfileScope scope, const Profile& defaults = {}) const;
	bool HasScoped(const std::wstring& executable, WindowProfileScope scope) const;
	bool Save(const std::wstring& executable, const Profile& profile);
	bool Save(const std::wstring& executable, const Profile& profile, WindowProfileScope scope);
	// Save the executable default and remove this one exact override in the same write.
	bool SaveDefaultForWindow(const std::wstring& executable, const Profile& profile, WindowProfileScope scope);

private:
	struct PathLess {
		bool operator()(const std::wstring& left, const std::wstring& right) const noexcept;
	};

	using WindowKey = std::pair<std::wstring, std::wstring>;
	struct GameProfiles {
		std::optional<Profile> fallback;
		std::map<WindowKey, Profile> windows;
	};
	using ProfileMap = std::map<std::wstring, GameProfiles, PathLess>;

	bool _Write(ProfileMap&& pending);

	std::filesystem::path _file;
	ProfileMap _titles;
	bool _loaded = false;
};

bool ValidBounds(const std::array<float, 4>& bounds) noexcept;
bool ValidDialogue(const Dialogue& dialogue) noexcept;

}
