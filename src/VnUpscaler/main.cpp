// SPDX-License-Identifier: GPL-3.0-only

#include "pch.h"
#include "BlackBorders.h"
#include "ChildViewportMonitor.h"
#include "LocalizationService.h"
#include "DialoguePicker.h"
#include "DirectXHelper.h"
#include "Logger.h"
#include "PanelLayout.h"
#include "PlaybackSession.h"
#include "PlayerIsolation.h"
#include "PlayerVolumes.h"
#include "OutputDisplays.h"
#include "Profiles.h"
#include "Presets.h"
#include "RemoteInputCheck.h"
#include "ScalingOptions.h"
#include "ScalingRuntime.h"
#include "StrHelper.h"
#include "UiLanguage.h"
#include "UiSession.h"
#include "VnSharedTexture.h"
#include "../Magpie.Core/VnPointerRelay.h"
#include "VnSharedViewport.h"
#include "Win32Helper.h"
#include "WindowHelper.h"
#include <dbt.h>
#include <dxgi1_4.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <winrt/Windows.Security.Authorization.AppCapabilityAccess.h>
#include <winrt/Windows.Storage.h>
#include <cerrno>
#include <cmath>
#include <cwchar>
#include <mutex>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

namespace {

using namespace Magpie;

constexpr wchar_t WindowClass[] = L"VN_Upscaler_Control";
constexpr UINT PlaybackChangedMessage = WM_APP + 1;
constexpr UINT SnapshotReadyMessage = WM_APP + 2;
constexpr UINT ComparisonReadyMessage = WM_APP + 3;
constexpr UINT UiRequestMessage = WM_APP + 5;
constexpr wchar_t UiRuntimeChangedMessage[] = L"VNUpscaler.Player.RuntimeChanged";
constexpr int RefreshId = 100;
constexpr int StartId = 101;
constexpr int StopId = 102;
constexpr int SaveId = 103;
constexpr int GameWindowId = 104;
constexpr int PickRegionId = 105;
constexpr int InputModeId = 106;
constexpr int CropSourceId = 107;
constexpr int ResetCropId = 108;
constexpr int ComparisonId = 109;
constexpr int ChildViewportId = 110;
constexpr int RefreshViewportsId = 111;
constexpr int EffectId = 112;
constexpr int ExactPartialId = 113;
constexpr int OutputDisplayId = 114;
constexpr int WindowProfileScopeId = 115;
constexpr int BackgroundPublicationId = 116;
constexpr int BackgroundCoordinatesId = 117;
constexpr int StreamingCanvasId = 118;
constexpr int RemoteInputCheckId = 119;
constexpr int FullscreenHotkeyId = 200;
constexpr int WindowedHotkeyId = 201;
constexpr int PickRegionHotkeyId = 202;
constexpr int ComparisonHotkeyId = 203;
constexpr UINT_PTR StatusTimerId = 300;
constexpr SIZE PanelContent{ 607, 690 };
constexpr std::array StreamCanvases{ SIZE{1280, 720}, SIZE{1600, 900}, SIZE{1920, 1080}, SIZE{2560, 1440} };
constexpr std::array<float, 4> FullBounds{ 0, 0, 1, 1 };
using Clock = std::chrono::steady_clock;
constexpr auto VolumeTopologyInterval = std::chrono::seconds(2);

enum class RegionPurpose { Dialogue, CaptureCrop };
enum class ProfileField {
	Effect, Capture, Gpu, Rate, Input, WindowMode, Dirty, Indirect, Crop, Dialogue, Display, Count
};

using Vn::UiText;

struct LaunchOptions {
	HWND source = nullptr;
	std::wstring attachPath;
	std::wstring attachTitle;
	std::wstring attachClass;
	unsigned attachWait = 25;
	Vn::Profile profile;
	std::array<bool, size_t(ProfileField::Count)> supplied{};
	bool hidden = false;
	bool openMainUi = false;
	DWORD uiClientPid = 0;
	Vn::UiLanguage language = Vn::UiLanguage::System;
	bool measure = false;
	bool remoteInputCheck = false;
	std::filesystem::path textureManifest;
	std::filesystem::path viewportManifest;
	std::filesystem::path gpuInventory;
	std::optional<SIZE> detachedOutput;
	std::optional<VnScRgbMapping> scRgbMapping;
	std::optional<POINT> bitmapGridPhase;
	std::optional<LUID> requiredGraphicsAdapter;
	bool captureSecondaryWindows = false;

	void Mark(ProfileField field) noexcept { supplied[size_t(field)] = true; }
	bool Has(ProfileField field) const noexcept { return supplied[size_t(field)]; }
	bool CanAttachInBackground() const noexcept {
		return detachedOutput || (Has(ProfileField::Input) && profile.alignedInput);
	}

	Vn::Profile ApplyTo(Vn::Profile saved) const {
		if (Has(ProfileField::Effect)) saved.effect = profile.effect;
		if (Has(ProfileField::Capture)) saved.capture = profile.capture;
		if (Has(ProfileField::Gpu)) {
			saved.gpu = profile.gpu;
			saved.gpuDevice.reset();
		}
		if (Has(ProfileField::Rate)) saved.maxEffectRate = profile.maxEffectRate;
		if (Has(ProfileField::Input)) {
			saved.alignedInput = profile.alignedInput;
			saved.streaming = profile.streaming;
		}
		if (Has(ProfileField::WindowMode)) saved.windowed = profile.windowed;
		if (Has(ProfileField::Dirty)) saved.dirtyRegions = profile.dirtyRegions;
		if (Has(ProfileField::Indirect)) saved.indirectRegions = profile.indirectRegions;
		if (Has(ProfileField::Crop)) saved.captureBounds = profile.captureBounds;
		if (Has(ProfileField::Dialogue)) saved.dialogue.bounds = profile.dialogue.bounds;
		if (Has(ProfileField::Display)) {
			saved.outputDisplay = profile.outputDisplay;
			saved.outputDisplayTarget.clear();
		}
		return saved;
	}
};

std::optional<unsigned long> ParseUnsignedOption(const wchar_t* raw, unsigned long maximum) noexcept {
	wchar_t* end = nullptr;
	errno = 0;
	const unsigned long value = std::wcstoul(raw, &end, 10);
	if (end == raw || *end || *raw < L'0' || *raw > L'9' || errno == ERANGE || value > maximum) {
		return std::nullopt;
	}
	return value;
}

std::optional<LUID> ParseAdapterLuid(const wchar_t* value) noexcept {
	if (*value < L'0' || *value > L'9') {
		return std::nullopt;
	}
	wchar_t* comma = nullptr;
	errno = 0;
	const DWORD low = std::wcstoul(value, &comma, 10);
	if (*comma != L',' || errno == ERANGE) {
		return std::nullopt;
	}
	const wchar_t* highValue = comma + 1;
	const wchar_t firstDigit = *highValue == L'-' ? highValue[1] : highValue[0];
	if (firstDigit < L'0' || firstDigit > L'9') {
		return std::nullopt;
	}
	wchar_t* end = nullptr;
	const LONG high = std::wcstol(highValue, &end, 10);
	if (*end || errno == ERANGE) {
		return std::nullopt;
	}
	return LUID{ low, high };
}

std::optional<LaunchOptions> ParseLaunchOptions() {
	int count = 0;
	wil::unique_hlocal_ptr<wchar_t*> args(CommandLineToArgvW(GetCommandLineW(), &count));
	if (!args) {
		return std::nullopt;
	}

	LaunchOptions options;
	options.openMainUi = count == 1;
	if (count > 1 && std::wstring_view(args.get()[1]) == L"--ui-session") {
		if (count != 4) return std::nullopt;
		const auto pid = ParseUnsignedOption(args.get()[2], MAXDWORD);
		const auto language = Vn::ParseUiLanguage(args.get()[3]);
		if (!pid || !*pid || !language) return std::nullopt;
		options.uiClientPid = *pid;
		options.language = *language;
		options.hidden = true;
		return options;
	}
	if (Win32Helper::IsAppSilo()) return std::nullopt;
	if (count > 1 && std::wstring_view(args.get()[1]) == L"--remote-input-check") {
		if (count == 4 && std::wstring_view(args.get()[2]) == L"--language") {
			const auto language = Vn::ParseUiLanguage(args.get()[3]);
			if (!language) return std::nullopt;
			options.language = *language;
		} else if (count != 2) {
			return std::nullopt;
		}
		options.remoteInputCheck = true;
		return options;
	}
	if (count > 1 && std::wstring_view(args.get()[1]) == L"--list-gpus") {
		if (count != 3) {
			return std::nullopt;
		}
		options.gpuInventory = args.get()[2];
		return options.gpuInventory.is_absolute() && options.gpuInventory.has_filename()
			? std::optional(std::move(options)) : std::nullopt;
	}
	bool explicitAttachWait = false;
	bool bitmapGrid = false;
	std::optional<bool> scRgbShoulder;
	const auto argv = args.get();
	for (int i = 1; i < count; ++i) {
		const std::wstring_view arg = argv[i];
		if (arg == L"--classic" && count >= 2 && i == 1) {
			continue;
		} else if (arg == L"--language" && i + 1 < count) {
			const auto language = Vn::ParseUiLanguage(argv[++i]);
			if (!language) return std::nullopt;
			options.language = *language;
		} else if (arg == L"--window" && i + 1 < count) {
			const wchar_t* raw = argv[++i];
			wchar_t* end = nullptr;
			errno = 0;
			const uint64_t value = std::wcstoull(raw, &end, 0);
			if (raw == end || *end || !value || *raw == L'-' || errno == ERANGE ||
				value > std::numeric_limits<uintptr_t>::max()) {
				return std::nullopt;
			}
			options.source = reinterpret_cast<HWND>(uintptr_t(value));
		} else if (arg == L"--attach" && i + 1 < count) {
			std::filesystem::path path(argv[++i]);
			std::error_code error;
			if (!path.is_absolute() || !std::filesystem::is_regular_file(path, error)) {
				return std::nullopt;
			}
			options.attachPath = path.make_preferred().lexically_normal().native();
			options.hidden = true;
		} else if ((arg == L"--attach-title" || arg == L"--attach-class") && i + 1 < count) {
			const auto key = Vn::NormalizeWindowProfileKeyField(argv[++i]);
			if (!key) {
				return std::nullopt;
			}
			auto& target = arg == L"--attach-title" ? options.attachTitle : options.attachClass;
			target = *key;
		} else if (arg == L"--wait-seconds" && i + 1 < count) {
			const auto value = ParseUnsignedOption(argv[++i], 300);
			if (!value || !*value) {
				return std::nullopt;
			}
			options.attachWait = unsigned(*value);
			explicitAttachWait = true;
		} else if (arg == L"--stream" || arg == L"--aligned" || arg == L"--uu-remote" || arg == L"--native-mouse") {
			options.profile.streaming = arg == L"--stream";
			options.profile.alignedInput = arg == L"--aligned" || arg == L"--uu-remote";
			options.Mark(ProfileField::Input);
		} else if (arg == L"--windowed" || arg == L"--fullscreen") {
			options.profile.windowed = arg == L"--windowed";
			options.Mark(ProfileField::WindowMode);
		} else if (arg == L"--measure") {
			options.measure = true;
		} else if (arg == L"--partial") {
			options.profile.dirtyRegions = true;
			options.Mark(ProfileField::Dirty);
		} else if (arg == L"--partial-gpu") {
			options.profile.indirectRegions = true;
			options.Mark(ProfileField::Indirect);
		} else if (arg == L"--no-partial") {
			options.profile.dirtyRegions = false;
			options.profile.indirectRegions = false;
			options.Mark(ProfileField::Dirty);
			options.Mark(ProfileField::Indirect);
		} else if (arg == L"--gdi") {
			options.profile.capture = Vn::Capture::Gdi;
			options.Mark(ProfileField::Capture);
		} else if (arg == L"--dwm") {
			options.profile.capture = Vn::Capture::Dwm;
			options.Mark(ProfileField::Capture);
		} else if (arg == L"--wgc" || arg == L"--capture-auto") {
			options.profile.capture = arg == L"--wgc" ? Vn::Capture::Graphics : Vn::Capture::Automatic;
			options.Mark(ProfileField::Capture);
		} else if (arg == L"--cunny") {
			options.profile.effect = Vn::Effect::CuNNy;
			options.Mark(ProfileField::Effect);
		} else if (arg == L"--dialogue") {
			options.profile.effect = Vn::Effect::DialogueClamp;
			options.Mark(ProfileField::Effect);
		} else if (arg == L"--dialogue-bilinear") {
			options.profile.effect = Vn::Effect::DialogueBilinear;
			options.Mark(ProfileField::Effect);
		} else if (arg == L"--bitmap-dialogue") {
			options.profile.effect = Vn::Effect::BitmapDialogue;
			options.Mark(ProfileField::Effect);
		} else if (arg == L"--bitmap-grid" && i + 1 < count) {
			if (bitmapGrid || std::wstring_view(argv[++i]) != L"2") {
				return std::nullopt;
			}
			bitmapGrid = true;
		} else if (arg == L"--bitmap-grid-phase" && i + 1 < count) {
			const std::wstring_view phase = argv[++i];
			if (options.bitmapGridPhase || phase.size() != 3 || phase[1] != L',' ||
				(phase[0] != L'0' && phase[0] != L'1') || (phase[2] != L'0' && phase[2] != L'1')) {
				return std::nullopt;
			}
			options.bitmapGridPhase = POINT{phase[0] - L'0', phase[2] - L'0'};
		} else if (arg == L"--lanczos" || arg == L"--pixel-art") {
			options.profile.effect = arg == L"--pixel-art" ? Vn::Effect::PixelArt : Vn::Effect::Lanczos;
			options.Mark(ProfileField::Effect);
		} else if (arg == L"--fast") {
			options.profile.effect = Vn::Effect::CuNNyFast;
			options.Mark(ProfileField::Effect);
		} else if (arg == L"--fsrcnnx-lineart") {
			options.profile.effect = Vn::Effect::FsrcnnxLineArt;
			options.Mark(ProfileField::Effect);
		} else if (arg == L"--anime4k-small") {
			options.profile.effect = Vn::Effect::Anime4KSmall;
			options.Mark(ProfileField::Effect);
		} else if (arg == L"--anime4k-denoise") {
			options.profile.effect = Vn::Effect::Anime4KDenoise;
			options.Mark(ProfileField::Effect);
		} else if (arg == L"--artcnn" || arg == L"--ravu-lite") {
			options.profile.effect = arg == L"--artcnn" ? Vn::Effect::ArtCnn : Vn::Effect::RavuLite;
			options.Mark(ProfileField::Effect);
		} else if (arg == L"--ravu-cunny-dialogue") {
			options.profile.effect = Vn::Effect::RavuCuNNyDialogue;
			options.Mark(ProfileField::Effect);
		} else if (arg == L"--gpu" && i + 1 < count) {
			const std::wstring_view value = argv[++i];
			if (value == L"min-power") {
				options.profile.gpu = Vn::Gpu::MinimumPower;
			} else if (value == L"high-performance") {
				options.profile.gpu = Vn::Gpu::HighPerformance;
			} else if (value == L"auto") {
				options.profile.gpu = Vn::Gpu::Automatic;
			} else {
				return std::nullopt;
			}
			options.Mark(ProfileField::Gpu);
		} else if (arg == L"--gpu-luid" && i + 1 < count) {
			options.requiredGraphicsAdapter = ParseAdapterLuid(argv[++i]);
			if (!options.requiredGraphicsAdapter) {
				return std::nullopt;
			}
		} else if ((arg == L"--crop" || arg == L"--dialogue-rect") && i + 1 < count) {
			auto& bounds = arg == L"--crop" ? options.profile.captureBounds : options.profile.dialogue.bounds;
			const wchar_t* value = argv[++i];
			for (size_t field = 0; field < bounds.size(); ++field) {
				wchar_t* end = nullptr;
				bounds[field] = std::wcstof(value, &end);
				const wchar_t delimiter = field + 1 < bounds.size() ? L',' : L'\0';
				if (end == value || *end != delimiter) {
					return std::nullopt;
				}
				value = end + 1;
			}
			if (!Vn::ValidBounds(bounds)) {
				return std::nullopt;
			}
			options.Mark(arg == L"--crop" ? ProfileField::Crop : ProfileField::Dialogue);
		} else if (arg == L"--max-fps" && i + 1 < count) {
			const auto rate = ParseUnsignedOption(argv[++i], 1000);
			if (!rate) {
				return std::nullopt;
			}
			options.profile.maxEffectRate = uint32_t(*rate);
			options.Mark(ProfileField::Rate);
		} else if (arg == L"--scrgb-white" && i + 1 < count) {
			const auto nits = ParseUnsignedOption(argv[++i], 1000);
			if (!nits || *nits < 40) {
				return std::nullopt;
			}
			options.scRgbMapping = VnScRgbMapping{ float(*nits), true };
		} else if (arg == L"--scrgb-curve" && i + 1 < count) {
			const std::wstring_view value = argv[++i];
			if (value != L"clip" && value != L"shoulder") {
				return std::nullopt;
			}
			scRgbShoulder = value == L"shoulder";
		} else if (arg == L"--capture-popups") {
			options.captureSecondaryWindows = true;
		} else if (arg == L"--share-texture" && i + 1 < count) {
			options.textureManifest = argv[++i];
			if (options.textureManifest.empty()) {
				return std::nullopt;
			}
		} else if (arg == L"--share-viewport" && i + 1 < count) {
			if (!options.viewportManifest.empty()) {
				return std::nullopt;
			}
			options.viewportManifest = argv[++i];
			if (options.viewportManifest.empty()) {
				return std::nullopt;
			}
		} else if (arg == L"--render-only" && i + 1 < count) {
			const std::wstring_view size = argv[++i];
			const size_t separator = size.find_first_of(L"xX");
			if (separator == std::wstring_view::npos) {
				return std::nullopt;
			}
			const std::wstring widthText(size.substr(0, separator));
			const auto width = ParseUnsignedOption(widthText.c_str(), 8192);
			const auto height = ParseUnsignedOption(size.data() + separator + 1, 8192);
			if (!width || !height || *width < 64 || *height < 64) {
				return std::nullopt;
			}
			options.detachedOutput = SIZE{ LONG(*width), LONG(*height) };
		} else if (arg == L"--display" && i + 1 < count) {
			options.profile.outputDisplay = argv[++i];
			if (options.profile.outputDisplay.empty() || options.profile.outputDisplay.size() >= CCHDEVICENAME) {
				return std::nullopt;
			}
			options.Mark(ProfileField::Display);
		} else if (arg == L"--hidden") {
			options.hidden = true;
		} else {
			return std::nullopt;
		}
	}
	const bool hasAttachmentOptions = explicitAttachWait || !options.attachTitle.empty() || !options.attachClass.empty();
	if ((!options.attachPath.empty() && options.source) ||
		(options.attachPath.empty() && (hasAttachmentOptions || (options.hidden && !options.source))) ||
		(options.detachedOutput && options.textureManifest.empty()) ||
		(!options.viewportManifest.empty() && (!options.detachedOutput ||
			(!options.source && options.attachPath.empty()) || options.captureSecondaryWindows)) ||
		(options.captureSecondaryWindows && !options.detachedOutput) ||
		(options.requiredGraphicsAdapter && options.Has(ProfileField::Gpu)) ||
		(!bitmapGrid && options.bitmapGridPhase) ||
		(bitmapGrid && options.Has(ProfileField::Effect) && options.profile.effect != Vn::Effect::BitmapDialogue) ||
		((options.scRgbMapping || options.captureSecondaryWindows) &&
			(options.profile.capture == Vn::Capture::Gdi || options.profile.capture == Vn::Capture::Dwm))) {
		return std::nullopt;
	}
	if (options.source && options.detachedOutput) {
		options.hidden = true;
	}
	if (bitmapGrid) {
		options.profile.effect = Vn::Effect::BitmapDialogue;
		options.Mark(ProfileField::Effect);
		options.bitmapGridPhase = options.bitmapGridPhase.value_or(POINT{});
	}
	if (options.scRgbMapping) {
		options.scRgbMapping->keepHighlights = scRgbShoulder.value_or(true);
	} else if (scRgbShoulder.has_value()) {
		return std::nullopt;
	}
	return options;
}

struct GpuAdapter {
	uint32_t index;
	DXGI_ADAPTER_DESC1 description;

	Vn::GpuDevice Device() const noexcept { return { index, description.VendorId, description.DeviceId }; }
	std::string Id() const {
		return fmt::format("{}:{:x}:{:x}", index, description.VendorId, description.DeviceId);
	}
};

HRESULT EnumerateGpuAdapters(std::vector<GpuAdapter>& result) {
	winrt::com_ptr<IDXGIFactory1> factory;
	HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(factory.put()));
	if (FAILED(hr)) return hr;
	for (UINT index = 0; ; ++index) {
		winrt::com_ptr<IDXGIAdapter1> adapter;
		hr = factory->EnumAdapters1(index, adapter.put());
		if (hr == DXGI_ERROR_NOT_FOUND) return S_OK;
		DXGI_ADAPTER_DESC1 desc{};
		if (FAILED(hr) || FAILED(hr = adapter->GetDesc1(&desc))) return hr;
		result.push_back({ index, desc });
	}
}

bool IsSoftwareGraphicsAdapter(const DXGI_ADAPTER_DESC1& desc) noexcept {
	return (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || DirectXHelper::IsWARP(desc);
}

std::vector<GpuAdapter> HardwareGpuAdapters() {
	std::vector<GpuAdapter> result;
	if (FAILED(EnumerateGpuAdapters(result))) return {};
	std::erase_if(result, [](const GpuAdapter& adapter) {
		return IsSoftwareGraphicsAdapter(adapter.description) || !adapter.Device().IsValid();
	});
	return result;
}

size_t SelectedGpuIndex(const Vn::Profile& profile, const std::vector<GpuAdapter>& adapters) {
	if (const auto& saved = profile.gpuDevice) {
		const auto exact = std::ranges::find(adapters, *saved, &GpuAdapter::Device);
		if (exact != adapters.end()) return size_t(exact - adapters.begin()) + 1;
		const auto sameModel = std::ranges::find_if(adapters, [&](const GpuAdapter& candidate) {
			return candidate.description.VendorId == saved->vendor && candidate.description.DeviceId == saved->device;
		});
		return sameModel == adapters.end() ? 0 : size_t(sameModel - adapters.begin()) + 1;
	}
	if (profile.gpu == Vn::Gpu::Automatic || adapters.empty()) return 0;

	// Preserve the visible choice for profiles saved before named adapters.
	winrt::com_ptr<IDXGIFactory6> factory;
	if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())))) return 0;
	const auto preference = profile.gpu == Vn::Gpu::MinimumPower
		? DXGI_GPU_PREFERENCE_MINIMUM_POWER : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
	for (UINT index = 0; ; ++index) {
		winrt::com_ptr<IDXGIAdapter1> adapter;
		if (FAILED(factory->EnumAdapterByGpuPreference(index, preference, IID_PPV_ARGS(adapter.put())))) return 0;
		DXGI_ADAPTER_DESC1 desc{};
		if (FAILED(adapter->GetDesc1(&desc))) continue;
		const auto match = std::ranges::find_if(adapters, [&](const GpuAdapter& candidate) {
			const auto luid = candidate.description.AdapterLuid;
			return luid.LowPart == desc.AdapterLuid.LowPart && luid.HighPart == desc.AdapterLuid.HighPart;
		});
		if (match != adapters.end()) return size_t(match - adapters.begin()) + 1;
	}
}

std::wstring GpuAdapterLabel(const GpuAdapter& adapter, const std::vector<GpuAdapter>& adapters) {
	const std::wstring_view name = adapter.description.Description;
	const auto matching = std::ranges::count_if(adapters, [&](const GpuAdapter& other) {
		return name == other.description.Description;
	});
	return matching > 1 ? fmt::format(L"{} ({})", name, adapter.index + 1) : std::wstring(name);
}

void SetGpuDevice(Vn::Profile& profile, const GpuAdapter* adapter) noexcept {
	profile.gpu = Vn::Gpu::Automatic;
	profile.gpuDevice = adapter ? std::optional(adapter->Device()) : std::nullopt;
}

HRESULT WriteGpuInventory(const std::filesystem::path& path) {
	std::vector<GpuAdapter> adapters;
	const HRESULT result = EnumerateGpuAdapters(adapters);
	if (FAILED(result)) return result;
	std::string report = "LUID\tDXGI index\tVendor\tDevice\tType\tName\n";
	for (const auto& [index, desc] : adapters) {
		std::string label = StrHelper::UTF16ToUTF8(desc.Description);
		std::replace_if(label.begin(), label.end(), [](char c) { return c == '\t' || c == '\n' || c == '\r'; }, ' ');
		report += fmt::format("{},{}\t{}\t{:04x}\t{:04x}\t{}\t{}\n", desc.AdapterLuid.LowPart,
			desc.AdapterLuid.HighPart, index, desc.VendorId, desc.DeviceId,
			IsSoftwareGraphicsAdapter(desc) ? "software" : "hardware", label);
	}

	wil::unique_hfile file(CreateFileW(path.c_str(), GENERIC_WRITE | DELETE, FILE_SHARE_READ,
		nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
	if (!file) {
		return HRESULT_FROM_WIN32(GetLastError());
	}
	if (GetFileType(file.get()) != FILE_TYPE_DISK) {
		return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
	}
	DWORD written = 0;
	if (!WriteFile(file.get(), report.data(), DWORD(report.size()), &written, nullptr) || written != report.size()) {
		FILE_DISPOSITION_INFO remove{ TRUE };
		SetFileInformationByHandle(file.get(), FileDispositionInfo, &remove, sizeof(remove));
		return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
	}
	return S_OK;
}

struct WindowIdentity {
	std::wstring title;
	std::wstring windowClass;
	bool completeTitle = false;

	std::optional<Vn::WindowProfileScope> NormalizedScope() const noexcept {
		return completeTitle ? Vn::NormalizeWindowProfileScope({ title, windowClass }) : std::nullopt;
	}
	Vn::WindowProfileScope Scope() const noexcept { return NormalizedScope().value_or(Vn::WindowProfileScope{}); }
};

WindowIdentity ReadWindowIdentity(HWND window) {
	wchar_t title[4097]{};
	wchar_t windowClass[257]{};
	const int length = GetWindowTextW(window, title, int(std::size(title)));
	const int classLength = GetClassNameW(window, windowClass, int(std::size(windowClass)));
	return {
		length > 0 ? std::wstring(title, length) : std::wstring{},
		classLength > 0 && classLength < int(std::size(windowClass) - 1) ? std::wstring(windowClass, classLength) : std::wstring{},
		length > 0 && length < int(std::size(title) - 1)
	};
}

struct WindowChoice {
	HWND handle;
	DWORD process;
	std::wstring executable;
	std::wstring label;
	WindowIdentity identity;
};

struct StartAttempt {
	HWND source;
	Vn::Profile profile;
	std::optional<bool> windowedOverride;
	std::shared_ptr<ScalingFeedback> feedback;
	bool reportedBlackOpening = false;
};

struct Attachment {
	LaunchOptions launch;
	Clock::time_point deadline;
	wil::unique_process_handle process;
	HWND source = nullptr;
	HWND candidate = nullptr;
	Clock::time_point candidateSince{};
	std::optional<Clock::time_point> replacementDeadline;
	bool paused = false;
};

struct DetachedTarget {
	HWND source;
	DWORD pid;
	wil::unique_process_handle owner;
	Clock::time_point startupDeadline;
	bool interactive = false;
};

struct Controls {
	HWND windows = nullptr;
	HWND effect = nullptr;
	HWND capture = nullptr;
	HWND gpu = nullptr;
	std::vector<GpuAdapter> gpuAdapters;
	HWND effectRate = nullptr;
	HWND exactPartial = nullptr;
	std::vector<uint32_t> rates;
	HWND inputMode = nullptr;
	HWND windowed = nullptr;
	bool automaticPlay = false;
	HWND display = nullptr;
	std::vector<Vn::OutputDisplay> displays;
	std::array<HWND, 4> bounds{};
	std::array<float, 4> captureBounds = FullBounds;
	HWND cropDescription = nullptr;
	HWND pickCrop = nullptr;
	HWND resetCrop = nullptr;
	HWND viewport = nullptr;
	std::vector<std::optional<Vn::ChildViewportSelector>> viewports;
	HWND status = nullptr;
	HWND windowProfileScope = nullptr;
	HWND streamCanvas = nullptr;
	HWND streamViewport = nullptr;
	std::vector<WindowChoice> choices;
	Vn::PanelLayout layout{ PanelContent };
	Vn::PlaybackSession playback;
	VnPlayerView lastView = VnPlayerView::None;
	bool choosingPublication = false;
	UINT_PTR comparisonTicket = 0;
	std::optional<StartAttempt> attempt;
	void RetirePlayback() noexcept {
		if (attempt) attempt->feedback->Cancel();
		attempt.reset();
		playback.Stop();
	}
	std::optional<Attachment> attachment;
	std::optional<DetachedTarget> detachedTarget;
	std::unique_ptr<Vn::UiSession> uiSession;
	struct ForegroundCountdown {
		Clock::time_point deadline;
		std::optional<bool> windowed;
	};
	std::optional<ForegroundCountdown> foregroundCountdown;
	struct ShortcutCapture {
		HWND source;
		DWORD pid;
		bool windowed;
	};
	std::optional<ShortcutCapture> shortcutCapture;
	UINT fullscreenShortcutKey = 0;
	UINT windowedShortcutKey = 0;
	bool comparisonShortcut = false;
	bool darkPlayerTheme = true;
	DWORD uiClientPid = 0;
	HWND uiClientWindow = nullptr;
	UINT uiRuntimeChanged = 0;
	uint64_t uiRevision = 0;
	DWORD mountedDrives = 0;
	Clock::time_point nextVolumeTopologyCheck{};
	int exitCode = 0;
};

std::unique_ptr<ScalingRuntime> runtime;
std::atomic<HWND> controlWindow = nullptr;
Controls controls;
std::mutex snapshotMutex;
std::unique_ptr<CaptureSnapshot> pendingSnapshot;
std::optional<RegionPurpose> requestedRegion;
bool measure = false;
std::shared_ptr<VnSharedTextureManifest> textureManifest;
std::shared_ptr<VnSharedViewportManifest> viewportManifest;
std::optional<SIZE> detachedOutput;
std::optional<VnScRgbMapping> scRgbMapping;
std::optional<POINT> bitmapGridPhase;
std::optional<LUID> requiredGraphicsAdapter;
bool captureSecondaryWindows = false;
Vn::Profiles profiles(L"config\\vn-profiles.json");
const std::wstring IsolatedProfileGroup = L"isolated-window-titles";
const std::wstring GlobalPlayerSettings = L"global-player-settings";

Vn::Profile DefaultProfile() {
	Vn::Profile profile;
	if (controls.automaticPlay && Win32Helper::IsAppSilo()) profile.effect = Vn::Effect::Anime4KDenoise;
	return profile;
}
Vn::Profile FindWindowProfile(HWND window, const std::wstring& executable) {
	return profiles.Find(Win32Helper::IsAppSilo() ? IsolatedProfileGroup : executable, ReadWindowIdentity(window).Scope(), DefaultProfile());
}

void NotifyUiRuntimeChanged() noexcept {
	if (!controls.uiRuntimeChanged || !controls.uiClientWindow) return;
	DWORD pid = 0;
	GetWindowThreadProcessId(controls.uiClientWindow, &pid);
	if (pid != controls.uiClientPid || !PostMessageW(controls.uiClientWindow, controls.uiRuntimeChanged, GetCurrentProcessId(), 0))
		controls.uiRuntimeChanged = 0;
}

void SetStatus(const wchar_t* value) noexcept {
	if (controls.status && SetWindowTextW(controls.status, value)) NotifyUiRuntimeChanged();
}

const wchar_t* ErrorText(ScalingError error) noexcept {
	switch (error) {
	case ScalingError::InvalidSourceWindow: return UiText(L"That window is unavailable. Bring the game forward and try again.",
		L"该窗口当前不可用。请切到游戏后重试。",
		L"該視窗目前無法使用。請切回遊戲再試一次。",
		L"このウィンドウは利用できません。ゲームを最前面にしてもう一度お試しください。");
	case ScalingError::Maximized: return UiText(L"Restore the game window and try again.",
		L"请先还原游戏窗口，再试一次。",
		L"請先還原遊戲視窗，再試一次。",
		L"ゲームのウィンドウを元のサイズに戻してから、もう一度お試しください。");
	case ScalingError::BannedInWindowedMode: return UiText(L"This game does not support windowed upscaling.",
		L"这个游戏不支持窗口放大。",
		L"這款遊戲不支援視窗放大。",
		L"このゲームはウィンドウでの拡大に対応していません。");
	case ScalingError::LowIntegrityLevel: return UiText(L"Illusory Body has fewer permissions than the game.",
		L"Illusory Body 的权限低于游戏，无法读取窗口。",
		L"Illusory Body 的權限低於遊戲，無法讀取視窗。",
		L"Illusory Body の権限がゲームより低いため、ウィンドウを読み取れません。");
	case ScalingError::CaptureFailed:
		if (Win32Helper::IsAppSilo()) return UiText(L"Windows could not capture the game. Bring it to the front and try again.",
			L"Windows 未能读取游戏画面。请切回游戏后重试。",
			L"Windows 無法擷取遊戲畫面。請切回遊戲再試一次。",
			L"Windows がゲーム画面をキャプチャできませんでした。ゲームを最前面にしてもう一度お試しください。");
		return UiText(L"Could not read the game image. Try a different capture method.",
			L"读不到游戏画面。请换一种读取方式。",
			L"無法擷取遊戲畫面。請改用其他擷取方式。",
			L"ゲーム画面を読み取れませんでした。別のキャプチャ方法をお試しください。");
	case ScalingError::InvalidCropping: return UiText(L"The crop is too small. Restore the full image or resize the game.",
		L"裁剪范围太小。请恢复完整画面，或调大游戏窗口。",
		L"裁切範圍太小。請還原完整畫面，或放大遊戲視窗。",
		L"切り抜き範囲が小さすぎます。画面全体に戻すか、ゲームウィンドウを大きくしてください。");
	case ScalingError::SourceViewportUnavailable: return UiText(L"The saved child area is unavailable. Refresh the source areas or choose the whole window.",
		L"已保存的子窗口区域不可用。请刷新区域或选择整个窗口。",
		L"儲存的子視窗區域無法使用。請重新整理區域，或選取整個視窗。",
		L"保存した子ウィンドウの範囲を使えません。範囲の一覧を更新するか、ウィンドウ全体を選んでください。");
	case ScalingError::SourceWindowCannotBeHidden: return UiText(L"The original window cannot be hidden. Try fullscreen upscaling.",
		L"无法隐藏原游戏窗口。可尝试全屏放大。",
		L"無法隱藏原遊戲視窗。可嘗試全螢幕放大。",
		L"元のゲームウィンドウを隠せません。全画面拡大をお試しください。");
	case ScalingError::OutputDisplayUnavailable: return UiText(L"The selected output display is unavailable.",
		L"所选输出屏幕当前不可用。",
		L"目前無法使用所選的輸出螢幕。",
		L"選択した出力先のディスプレイを利用できません。");
	default: return UiText(L"Scaling could not start. Check logs/vn-upscaler.log.",
		L"无法开始放大。请查看 logs/vn-upscaler.log。",
		L"無法開始放大。請查看 logs/vn-upscaler.log。",
		L"拡大を開始できませんでした。logs/vn-upscaler.log を確認してください。");
	}
}

void ReportError(HWND, ScalingError error) noexcept {
	Logger::Get().Error(fmt::format("Scaling error {}", int(error)));
}

void NotifyPlayback(uint64_t ticket) noexcept {
	static_assert(sizeof(ticket) <= sizeof(WPARAM));
	if (HWND panel = controlWindow.load())
		PostMessageW(panel, PlaybackChangedMessage, WPARAM(ticket), 0);
}

void ReportStatus(HWND, std::wstring_view heading, std::wstring_view message) noexcept {
	Logger::Get().Info(fmt::format("{} {}", StrHelper::UTF16ToUTF8(heading), StrHelper::UTF16ToUTF8(message)));
}

bool IsSource(HWND window) noexcept {
	DWORD process = 0;
	GetWindowThreadProcessId(window, &process);
	const auto style = GetWindowLongPtrW(window, GWL_EXSTYLE);
	if (window == GetShellWindow() || window == GetDesktopWindow() ||
		((style & WS_EX_NOACTIVATE) && (style & (WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT)))) return false;
	DWORD cloaked = 0;
	if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return false;
	return process && process != GetCurrentProcessId() && process != controls.uiClientPid && IsWindowVisible(window)
		&& !IsIconic(window) && !WindowHelper::IsForbiddenSystemWindow(window);
}

const WindowChoice* SelectedWindow() noexcept {
	const LRESULT index = SendMessageW(controls.windows, CB_GETCURSEL, 0, 0);
	if (index == CB_ERR || size_t(index) >= controls.choices.size()) {
		return nullptr;
	}
	return &controls.choices[size_t(index)];
}

void SetDialogueBounds(const std::array<float, 4>& bounds) {
	for (size_t i = 0; i < controls.bounds.size(); ++i) {
		SetWindowTextW(controls.bounds[i], fmt::format(L"{:.3f}", bounds[i] * 100.0f).c_str());
	}
	++controls.uiRevision;
}

std::optional<Vn::ChildViewportSelector> SelectedViewport() {
	const LRESULT index = SendMessageW(controls.viewport, CB_GETCURSEL, 0, 0);
	return index >= 0 && size_t(index) < controls.viewports.size() ? controls.viewports[size_t(index)] : std::nullopt;
}

void UpdateCropControls() {
	const auto& bounds = controls.captureBounds;
	const bool childSelected = SendMessageW(controls.viewport, CB_GETCURSEL, 0, 0) > 0;
	const bool cropped = bounds != FullBounds;
	EnableWindow(controls.pickCrop, !childSelected);
	EnableWindow(controls.resetCrop, cropped && !childSelected);
	if (childSelected) {
		SetWindowTextW(controls.cropDescription, UiText(L"Using child area", L"使用子窗口区域", L"使用子視窗區域", L"子ウィンドウの範囲を使用"));
	} else if (cropped) {
		const auto description = fmt::format(L"{:.1f}, {:.1f}  ·  {:.1f}, {:.1f}%",
			bounds[0] * 100, bounds[1] * 100, bounds[2] * 100, bounds[3] * 100);
		SetWindowTextW(controls.cropDescription, description.c_str());
	} else {
		SetWindowTextW(controls.cropDescription, UiText(L"Whole image", L"完整画面", L"完整畫面", L"画面全体"));
	}
}

void SetCaptureBounds(const std::array<float, 4>& bounds) {
	controls.captureBounds = bounds;
	UpdateCropControls();
	++controls.uiRevision;
}

std::wstring ViewportLabel(const Vn::ChildViewportSelector& viewport) {
	std::wstring label;
	for (size_t index = viewport.path.size() > 3 ? viewport.path.size() - 3 : 0;
		 index < viewport.path.size(); ++index) {
		if (!label.empty()) {
			label += L" / ";
		}
		const auto& item = viewport.path[index];
		label += item.className.substr(0, 56);
		if (item.controlId) {
			label += fmt::format(L" #{}", item.controlId);
		}
	}
	return label;
}

void LoadViewports(HWND source, const std::optional<Vn::ChildViewportSelector>& selected) {
	SendMessageW(controls.viewport, CB_RESETCONTENT, 0, 0);
	controls.viewports = { std::nullopt };
	SendMessageW(controls.viewport, CB_ADDSTRING, 0, LPARAM(UiText(L"Whole window or manual crop",
		L"整个窗口或手动裁剪",
		L"整個視窗或手動裁切",
		L"ウィンドウ全体または手動切り抜き")));
	LRESULT selectedIndex = 0;
	if (source) {
		const auto windows = Vn::EnumerateChildViewports(source);
		for (size_t index : Vn::RankChildViewports(windows)) {
			const auto& candidate = windows.candidates[index];
			if (candidate.selector.path.size() > 32) {
				continue;
			}
			const auto& bounds = *candidate.bounds;
			auto label = fmt::format(L"{}   ({} × {})", ViewportLabel(candidate.selector),
				bounds.right - bounds.left, bounds.bottom - bounds.top);
			const auto inserted = SendMessageW(controls.viewport, CB_ADDSTRING, 0, LPARAM(label.c_str()));
			if (inserted < 0) {
				break;
			}
			controls.viewports.push_back(candidate.selector);
			if (selected && Vn::SameChildViewportSelector(*selected, candidate.selector)) {
				selectedIndex = inserted;
			}
		}
	}
	if (selected && !selectedIndex) {
		const auto label = fmt::format(L"{}  ({})", UiText(L"Unavailable", L"不可用", L"無法使用", L"利用不可"), ViewportLabel(*selected));
		const auto inserted = SendMessageW(controls.viewport, CB_ADDSTRING, 0, LPARAM(label.c_str()));
		if (inserted >= 0) {
			controls.viewports.push_back(selected);
			selectedIndex = inserted;
		}
	}
	SendMessageW(controls.viewport, CB_SETCURSEL, WPARAM(selectedIndex), 0);
	UpdateCropControls();
}

void LoadDisplays(std::wstring device, std::wstring target = {}) {
	SendMessageW(controls.display, CB_RESETCONTENT, 0, 0);
	controls.displays = Vn::EnumerateOutputDisplays();
	controls.displays.insert(controls.displays.begin(), Vn::OutputDisplay{});
	SendMessageW(controls.display, CB_ADDSTRING, 0, LPARAM(UiText(L"Same display as the game",
		L"游戏所在的屏幕",
		L"遊戲所在的螢幕",
		L"ゲームを表示しているディスプレイ")));
	for (size_t i = 1; i < controls.displays.size(); ++i) {
		const auto& display = controls.displays[i];
		const auto label = display.friendlyName.empty() ? fmt::format(L"{}  ({} × {})", display.device, display.width, display.height)
			: fmt::format(L"{}  ({} × {}, {})", display.friendlyName, display.width, display.height, display.device);
		SendMessageW(controls.display, CB_ADDSTRING, 0, LPARAM(label.c_str()));
	}

	size_t index = 0;
	if (!device.empty() || !target.empty()) {
		if (const auto* found = Vn::MatchOutputDisplay(controls.displays, device, target)) {
			index = size_t(found - controls.displays.data());
		} else {
			index = controls.displays.size();
			const auto label = fmt::format(L"{}  ({})", UiText(L"Saved display unavailable",
				L"已保存的屏幕不可用",
				L"無法使用儲存的螢幕",
				L"保存したディスプレイを利用不可"), device);
			controls.displays.push_back({ .device = std::move(device), .target = std::move(target) });
			SendMessageW(controls.display, CB_ADDSTRING, 0, LPARAM(label.c_str()));
		}
	}
	SendMessageW(controls.display, CB_SETCURSEL, WPARAM(index), 0);
}

bool AlignedSelected() noexcept {
	return SendMessageW(controls.inputMode, CB_GETCURSEL, 0, 0) == 2;
}

const wchar_t* ReadyStatus() noexcept {
	if (controls.uiSession) return UiText(L"Ready to upscale the foreground game.",
		L"可以放大前台游戏。",
		L"可以放大前景遊戲。",
		L"最前面のゲームを拡大できます。");
	if (!SelectedWindow()) return UiText(L"Open a game, then choose its window.",
		L"请先打开游戏，再选择窗口。",
		L"請先開啟遊戲，再選取視窗。",
		L"ゲームを起動してからウィンドウを選んでください。");
	return !controls.automaticPlay && AlignedSelected()
		? UiText(L"UU Remote keeps the original game window. Connect to the screen showing it.",
			L"UU 远程沿用游戏窗口。接收端请选择游戏所在屏幕。",
			L"UU 遠端沿用原本的遊戲視窗。請在接收端選取顯示遊戲的螢幕。",
			L"UU Remote では元のゲームウィンドウを使います。クライアントでゲームが表示されている画面を選んでください。")
		: UiText(L"Ready to start upscaling.", L"可以开始放大了。", L"可以開始放大了。", L"拡大を開始できます。");
}

HWND SelectedSourceWindow() noexcept {
	const WindowChoice* selected = SelectedWindow();
	DWORD process = 0;
	return selected && GetWindowThreadProcessId(selected->handle, &process) && process == selected->process
		? selected->handle : nullptr;
}

void UpdateInputControls() noexcept {
	const bool aligned = AlignedSelected();
	EnableWindow(controls.windowed, controls.automaticPlay || !aligned);
	EnableWindow(controls.display, !aligned);
}

void UpdateEffectControls() noexcept {
	const auto selected = SendMessageW(controls.effect, CB_GETCURSEL, 0, 0);
	EnableWindow(controls.exactPartial, selected >= 0 && selected < int(Vn::Effect::Count) &&
		Vn::SupportsExactPartial(Vn::Effect(selected)));
}

void LoadEffectRates(uint32_t saved) {
	controls.rates = { 0, 24, 30, 60, 120 };
	if (std::ranges::find(controls.rates, saved) == controls.rates.end()) {
		controls.rates.push_back(saved);
	}
	SendMessageW(controls.effectRate, CB_RESETCONTENT, 0, 0);
	for (uint32_t rate : controls.rates) {
		const std::wstring label = rate ? fmt::format(L"{} fps", rate)
			: UiText(L"Follow display refresh", L"跟随屏幕刷新率", L"配合螢幕更新率", L"ディスプレイの更新頻度に合わせる");
		SendMessageW(controls.effectRate, CB_ADDSTRING, 0, LPARAM(label.c_str()));
	}
	const auto index = std::distance(controls.rates.begin(), std::ranges::find(controls.rates, saved));
	SendMessageW(controls.effectRate, CB_SETCURSEL, WPARAM(index), 0);
}

void ApplyPlayDefaults(Vn::Profile& profile) noexcept {
	if (!controls.automaticPlay) return;
	profile.alignedInput = true;
	profile.streaming = false;
	switch (profile.effect) {
	case Vn::Effect::DialogueClamp:
	case Vn::Effect::DialogueBilinear:
	case Vn::Effect::BitmapDialogue: profile.effect = Vn::Effect::CuNNy; break;
	case Vn::Effect::RavuCuNNyDialogue: profile.effect = Vn::Effect::RavuLite; break;
	default: break;
	}
}

Vn::Effect PlayerEffect(Vn::Effect effect) noexcept {
	switch (effect) {
	case Vn::Effect::Anime4KDenoise:
	case Vn::Effect::CuNNy:
	case Vn::Effect::RavuLite:
	case Vn::Effect::PixelArt:
		return effect;
	case Vn::Effect::Lanczos:
	case Vn::Effect::CuNNyFast:
	case Vn::Effect::Anime4KSmall:
	case Vn::Effect::RavuCuNNyDialogue:
		return Vn::Effect::RavuLite;
	default:
		return Vn::Effect::CuNNy;
	}
}

Vn::Profile GlobalPlayerProfile() {
	// Older versions stored a default next to the title-specific profiles.
	// Reuse that default when present without treating any one title as global.
	const auto defaults = profiles.Find(IsolatedProfileGroup, {}, DefaultProfile());
	auto profile = profiles.Find(GlobalPlayerSettings, {}, defaults);
	profile.effect = PlayerEffect(profile.effect);
	ApplyPlayDefaults(profile);
	profile.captureBounds = FullBounds;
	profile.childViewport.reset();
	return profile;
}

void LoadControls(Vn::Profile profile) {
	ApplyPlayDefaults(profile);
	SendMessageW(controls.effect, CB_SETCURSEL, WPARAM(profile.effect), 0);
	SendMessageW(controls.capture, CB_SETCURSEL, WPARAM(profile.capture), 0);
	controls.gpuAdapters = HardwareGpuAdapters();
	SendMessageW(controls.gpu, CB_RESETCONTENT, 0, 0);
	SendMessageW(controls.gpu, CB_ADDSTRING, 0, LPARAM(UiText(L"Automatic", L"自动", L"自動", L"自動")));
	for (const auto& adapter : controls.gpuAdapters) {
		const auto label = GpuAdapterLabel(adapter, controls.gpuAdapters);
		SendMessageW(controls.gpu, CB_ADDSTRING, 0, LPARAM(label.c_str()));
	}
	SendMessageW(controls.gpu, CB_SETCURSEL, SelectedGpuIndex(profile, controls.gpuAdapters), 0);
	LoadEffectRates(profile.maxEffectRate);
	SendMessageW(controls.inputMode, CB_SETCURSEL, profile.alignedInput ? 2 : profile.streaming ? 1 : 0, 0);
	SendMessageW(controls.windowed, BM_SETCHECK, profile.windowed ? BST_CHECKED : BST_UNCHECKED, 0);
	SendMessageW(controls.exactPartial, BM_SETCHECK, profile.indirectRegions ? BST_CHECKED : BST_UNCHECKED, 0);
	SetDialogueBounds(profile.dialogue.bounds);
	SetCaptureBounds(profile.captureBounds);
	LoadDisplays(profile.outputDisplay, profile.outputDisplayTarget);
	UpdateInputControls();
	UpdateEffectControls();
}

void LoadSelectedProfile() {
	const WindowChoice* target = SelectedWindow();
	const auto defaults = DefaultProfile();
	const auto profile = target ? profiles.Find(target->executable, target->identity.Scope(), defaults) : defaults;
	const bool canScope = target && !target->executable.empty() && target->identity.NormalizedScope().has_value();
	EnableWindow(controls.windowProfileScope, canScope);
	const bool scoped = canScope && profiles.HasScoped(target->executable, target->identity.Scope());
	SendMessageW(controls.windowProfileScope, BM_SETCHECK, scoped ? BST_CHECKED : BST_UNCHECKED, 0);
	LoadViewports(target ? target->handle : nullptr, profile.childViewport);
	LoadControls(profile);
}

std::optional<Vn::Profile> ReadControls();

std::optional<WindowChoice> ReadWindowChoice(HWND window) {
	DWORD pid = 0;
	RECT client{};
	if (!GetWindowThreadProcessId(window, &pid) || !IsSource(window) || GetAncestor(window, GA_ROOT) != window ||
		!GetClientRect(window, &client) || client.right < 64 || client.bottom < 48 || !IsWindowEnabled(window))
		return std::nullopt;
	auto identity = ReadWindowIdentity(window);
	static constexpr std::array<std::wstring_view, 11> shellClasses{L"Progman", L"WorkerW", L"#32768", L"Shell_TrayWnd",
		L"Shell_SecondaryTrayWnd", L"NotifyIconOverflowWindow", L"TopLevelWindowForOverflowXamlIsland", L"ForegroundStaging",
		L"MultitaskingViewFrame", L"XamlExplorerHostIslandWindow", L"tooltips_class32"};
	if (identity.title == L"GameViewerPrivacyMonitorWindowName" || identity.title == L"RzMonitorForegroundWindow" ||
		identity.title == L"NVIDIA GeForce Overlay" || std::ranges::find(shellClasses, identity.windowClass) != shellClasses.end() ||
		(identity.windowClass == L"#32770" && GetWindow(window, GW_OWNER))) return std::nullopt;
	std::wstring label = identity.title.empty() ? identity.windowClass : identity.title.substr(0, 255);
	if (label.empty()) return std::nullopt;
	std::wstring executable;
	if (Win32Helper::IsAppSilo()) {
		executable = IsolatedProfileGroup;
	} else {
		executable = Win32Helper::GetWindowExePath(window);
		if (!executable.empty()) label += L"  [" + std::filesystem::path(executable).filename().native() + L"]";
	}
	DWORD currentPid = 0;
	if (!GetWindowThreadProcessId(window, &currentPid) || currentPid != pid) return std::nullopt;
	return WindowChoice{ window, pid, std::move(executable), std::move(label), std::move(identity) };
}

void RefreshWindows() {
	const WindowChoice* selected = SelectedWindow();
	const HWND previous = selected ? selected->handle : nullptr;
	const DWORD previousProcess = selected ? selected->process : 0;
	const auto draft = selected && controls.uiSession ? ReadControls() : std::nullopt;
	const auto previousIdentity = draft ? selected->identity : WindowIdentity{};
	const bool scoped = draft && SendMessageW(controls.windowProfileScope, BM_GETCHECK, 0, 0) == BST_CHECKED;
	SendMessageW(controls.windows, CB_RESETCONTENT, 0, 0);
	controls.choices.clear();
	EnumWindows([](HWND window, LPARAM) -> BOOL {
		if (auto choice = ReadWindowChoice(window)) controls.choices.push_back(std::move(*choice));
		return TRUE;
	}, 0);

	std::ranges::sort(controls.choices, {}, &WindowChoice::label);
	for (const WindowChoice& choice : controls.choices) {
		SendMessageW(controls.windows, CB_ADDSTRING, 0, LPARAM(choice.label.c_str()));
	}
	if (!controls.choices.empty()) {
		const auto old = std::ranges::find_if(controls.choices, [&](const WindowChoice& choice) {
			return choice.handle == previous && (!controls.uiSession || choice.process == previousProcess);
		});
		const auto index = old == controls.choices.end() ? (controls.uiSession ? -1 : 0) : std::distance(controls.choices.begin(), old);
		SendMessageW(controls.windows, CB_SETCURSEL, WPARAM(index), 0);
	}
	const auto* current = SelectedWindow();
	if (draft && current && current->handle == previous && current->process == previousProcess &&
		current->identity.Scope() == previousIdentity.Scope()) {
		SendMessageW(controls.windowProfileScope, BM_SETCHECK, scoped ? BST_CHECKED : BST_UNCHECKED, 0);
		LoadViewports(current->handle, draft->childViewport);
		LoadControls(*draft);
	} else {
		LoadSelectedProfile();
	}
}

// The protected player only keeps the game the player actually brought forward.
// Reading the full desktop's window list is unnecessary for this entry point.
void BindForegroundChoice(WindowChoice choice) {
	const auto* previous = SelectedWindow();
	if (previous && previous->handle == choice.handle && previous->process == choice.process &&
		previous->identity.Scope() == choice.identity.Scope()) return;
	SendMessageW(controls.windows, CB_RESETCONTENT, 0, 0);
	controls.choices.clear();
	controls.choices.push_back(std::move(choice));
	SendMessageW(controls.windows, CB_ADDSTRING, 0, LPARAM(controls.choices.front().label.c_str()));
	SendMessageW(controls.windows, CB_SETCURSEL, 0, 0);
}

HWND DialogOwner(HWND panel) noexcept {
	DWORD process = 0;
	GetWindowThreadProcessId(controls.uiClientWindow, &process);
	return process && process == controls.uiClientPid ? controls.uiClientWindow : panel;
}

ScalingOptions MakeOptions(const Vn::Profile& profile, std::optional<bool> windowedOverride) {
	ScalingOptions options;
	options.preserveSourcePlacement = true;
	options.isolatedCapture = Vn::IsIsolatedPlayer();
	options.autoProtectDialogue = controls.automaticPlay && profile.effect != Vn::Effect::PixelArt;
	options.preferIntegerPlayerSize = profile.effect == Vn::Effect::PixelArt;
	options.fitFramedEffectOutput = profile.effect == Vn::Effect::Anime4KDenoise;
	// Some games take several frames to answer messages while a capture session starts.
	if (controls.automaticPlay) options.sourceStartupTimeoutMs = 2500;
	options.effects = Vn::MakeEffects(profile);
	if (options.isolatedCapture && controls.automaticPlay && profile.effect == Vn::Effect::Anime4KDenoise) {
		Vn::Profile softwareProfile;
		softwareProfile.effect = Vn::Effect::Anime4KSmall;
		options.warpEffects = Vn::MakeEffects(softwareProfile);
	}
	options.sharedTextureOutput = textureManifest;
	options.sharedViewportOutput = viewportManifest;
	options.firstCaptureTimeoutMs = 8000;
	if (profile.effect == Vn::Effect::BitmapDialogue) {
		options.bitmapDialogueRegion = profile.dialogue.bounds;
		options.bitmapDialogueGridPhase = bitmapGridPhase;
	} else if (profile.effect == Vn::Effect::RavuCuNNyDialogue) {
		options.hybridDialogueRegion = VnHybridRegion{ profile.dialogue.bounds, profile.dialogue.feather };
	}

	switch (profile.capture) {
	case Vn::Capture::Gdi: options.captureMethod = CaptureMethod::GDI; break;
	case Vn::Capture::Dwm: options.captureMethod = CaptureMethod::DwmSharedSurface; break;
	default: options.captureMethod = CaptureMethod::GraphicsCapture; break;
	}
	if (scRgbMapping || captureSecondaryWindows) {
		options.captureMethod = CaptureMethod::GraphicsCapture;
		options.scRgbMapping = scRgbMapping;
		options.captureSecondaryWindows = captureSecondaryWindows;
	}
	if (const auto& adapter = profile.gpuDevice) {
		options.graphicsCardId = { int(adapter->index), adapter->vendor, adapter->device };
	} else {
		switch (profile.gpu) {
		case Vn::Gpu::MinimumPower: options.graphicsPreference = GraphicsPreference::MinimumPower; break;
		case Vn::Gpu::HighPerformance: options.graphicsPreference = GraphicsPreference::HighPerformance; break;
		default: break;
		}
	}
	options.requiredGraphicsAdapter = requiredGraphicsAdapter;
	if (profile.maxEffectRate) {
		options.maxFrameRate = float(profile.maxEffectRate);
	}
	const auto& bounds = profile.captureBounds;
	options.relativeCropping = { bounds[0], bounds[1], 1 - bounds[2], 1 - bounds[3] };
	if (profile.childViewport) {
		options.resolveSourceViewport = [monitor = Vn::ChildViewportMonitor(*profile.childViewport)](HWND source) mutable noexcept
			-> SourceViewport {
			try {
				const auto windows = Vn::EnumerateChildViewports(source);
				const bool modal = Vn::HasOwnedViewportModal(source);
				const auto region = monitor.Observe(Vn::ChildViewportMonitor::Clock::now(), windows, modal);
				if (region.state != Vn::ChildViewportMonitorState::Fallback) {
					const auto state = !modal && region.state == Vn::ChildViewportMonitorState::Live
						? SourceViewportState::Live : SourceViewportState::Holding;
					return { state, region.physicalBounds, region.dpi, false, region.window };
				}
			} catch (const std::exception&) {
				// The caller surfaces the same unavailable-region error.
			}
			return {};
		};
	} else if (options.isolatedCapture && !detachedOutput && bounds == FullBounds) {
		options.resolveSourceViewport = [nextDiscovery = Clock::time_point{}](HWND source) mutable noexcept -> SourceViewport {
			const auto now = Clock::now();
			if (now >= nextDiscovery) {
				try {
					const auto area = Vn::ReadPlayerRenderArea(source);
					if (area.bounds) {
						const auto state = Vn::HasOwnedViewportModal(source) ? SourceViewportState::Holding : SourceViewportState::Live;
						return { state, area.bounds, area.dpi, true, area.window };
					}
				} catch (const std::exception&) {
					// An unrecognized or changing hierarchy can still use the original client.
				}
				nextDiscovery = now + std::chrono::milliseconds(400);
			}
			return { SourceViewportState::WholeClient };
		};
	}
	options.IsStreamingInput(profile.streaming);
	options.IsAlignedInput(profile.alignedInput);
	options.IsVnDirtyRegionsEnabled(profile.dirtyRegions && !options.bitmapDialogueRegion);
	const bool standardPlayer = options.isolatedCapture && controls.automaticPlay && !detachedOutput &&
		(profile.effect == Vn::Effect::CuNNy || profile.effect == Vn::Effect::Anime4KDenoise);
	options.IsVnIndirectEnabled(standardPlayer || (profile.indirectRegions && Vn::SupportsExactPartial(profile.effect)));
	options.IsVnMeasureEnabled(measure);
	options.IsWindowedMode(profile.windowed && !profile.alignedInput);
	if (!profile.windowed && !profile.alignedInput && !detachedOutput) {
		options.outputDisplay = profile.outputDisplay;
		if (!profile.outputDisplayTarget.empty()) {
			options.resolveOutputDisplay = [target = profile.outputDisplayTarget]() noexcept -> std::wstring {
				try {
					const auto all = Vn::EnumerateOutputDisplays();
					if (const auto* found = Vn::MatchOutputDisplay(all, {}, target)) {
						return found->device;
					}
				} catch (const std::exception&) {
				}
				return {};
			};
		}
	}
	if (detachedOutput) {
		options.detachedOutput = detachedOutput;
		options.IsStreamingInput(false);
		options.IsAlignedInput(false);
		options.IsWindowedMode(false);
		options.IsAllowScalingMaximized(true);
	}
	options.fullscreenInitialToolbarState = ToolbarState::Off;
	options.windowedInitialToolbarState = ToolbarState::Off;
	options.overlayOptions.scaleShortcut = "Alt+Shift+F9";
	options.overlayOptions.windowedModeScaleShortcut = "Alt+Shift+F10";
	options.overlayOptions.takeScreenshotShortcut = "Alt+Shift+F12";
	options.showError = ReportError;
	options.showToast = ReportStatus;
	if (options.isolatedCapture) {
		options.playerAppearance = { Vn::ResolvedUiLanguage(), controls.darkPlayerTheme };
		if (!detachedOutput) {
			// The isolated worker's working directory is its own LocalState.
			std::error_code error;
			auto dataRoot = std::filesystem::current_path(error);
			if (!error) options.screenshotsDir = std::move(dataRoot) / L"Screenshots";
			options.screenshotFilenameTemplate = "Illusory Body %Y%-%m%-%D% %H%-%M%-%S%-%MS%";
		}
		// Windows routes pointer input directly to the original game in its own security context.
		// In the separate reading view, the game continues to receive the player's keyboard.
		if (!detachedOutput) {
			// Pre-0.6 profiles used "windowed" for the native-size pointer view.
			options.playerView = windowedOverride ? (*windowedOverride ? VnPlayerView::Window : VnPlayerView::Fullscreen)
				: profile.windowed ? VnPlayerView::Native : VnPlayerView::Window;
			options.followSourceFullscreen = !windowedOverride.has_value() && !profile.windowed;
			options.waitForOpeningPicture = true;
		}
		options.IsStreamingInput(false);
		options.IsAlignedInput(options.playerView == VnPlayerView::Native);
		options.IsWindowedMode(false);
		// Protected presentations only sample the desktop client's content.
		// A maximized or borderless game can keep its original display mode.
		options.IsAllowScalingMaximized(true);
		options.captureMethod = CaptureMethod::GraphicsCapture;
	}
	options.save = [](const ScalingOptions&, HWND) noexcept {};
	return options;
}

bool CheckBox(HWND button) noexcept {
	return SendMessageW(button, BM_GETCHECK, 0, 0) == BST_CHECKED;
}

std::optional<Vn::Profile> ReadControls() {
	const WindowChoice* target = SelectedWindow();
	const auto defaults = DefaultProfile();
	Vn::Profile profile = target ? profiles.Find(target->executable, target->identity.Scope(), defaults) : defaults;
	const auto effect = SendMessageW(controls.effect, CB_GETCURSEL, 0, 0);
	const auto capture = SendMessageW(controls.capture, CB_GETCURSEL, 0, 0);
	const auto gpu = SendMessageW(controls.gpu, CB_GETCURSEL, 0, 0);
	const auto effectRate = SendMessageW(controls.effectRate, CB_GETCURSEL, 0, 0);
	if (effect < 0 || effect >= int(Vn::Effect::Count) || capture < 0 || capture >= int(Vn::Capture::Count)
		|| gpu < 0 || size_t(gpu) > controls.gpuAdapters.size() || effectRate < 0 || size_t(effectRate) >= controls.rates.size()) {
		return std::nullopt;
	}
	profile.effect = Vn::Effect(effect);
	profile.capture = Vn::Capture(capture);
	if (size_t(gpu) != SelectedGpuIndex(profile, controls.gpuAdapters)) {
		SetGpuDevice(profile, gpu == 0 ? nullptr : &controls.gpuAdapters[size_t(gpu - 1)]);
	}
	profile.maxEffectRate = controls.rates[size_t(effectRate)];
	profile.indirectRegions = CheckBox(controls.exactPartial);
	profile.alignedInput = AlignedSelected();
	profile.streaming = SendMessageW(controls.inputMode, CB_GETCURSEL, 0, 0) == 1;
	profile.windowed = CheckBox(controls.windowed);
	profile.captureBounds = controls.captureBounds;
	profile.childViewport = SelectedViewport();
	const LRESULT display = SendMessageW(controls.display, CB_GETCURSEL, 0, 0);
	if (display >= 0 && size_t(display) < controls.displays.size()) {
		const auto& choice = controls.displays[size_t(display)];
		profile.outputDisplay = choice.device;
		profile.outputDisplayTarget = choice.target;
	}

	if (controls.automaticPlay) {
		ApplyPlayDefaults(profile);
		return profile;
	}
	for (size_t i = 0; i < controls.bounds.size(); ++i) {
		wchar_t value[32] = {};
		GetWindowTextW(controls.bounds[i], value, int(std::size(value)));
		wchar_t* end = nullptr;
		const float percent = std::wcstof(value, &end);
		if (end == value || *end) {
			return std::nullopt;
		}
		profile.dialogue.bounds[i] = percent / 100.0f;
	}
	return Vn::ValidDialogue(profile.dialogue) ? std::optional(profile) : std::nullopt;
}

DWORD SourcePid(HWND source) noexcept {
	DWORD pid = 0;
	GetWindowThreadProcessId(source, &pid);
	return pid;
}

bool PreferFastPlayerAdapter(const Vn::Profile& profile, const ScalingOptions& options) noexcept {
	if (!options.isolatedCapture || options.playerView == VnPlayerView::None || options.requiredGraphicsAdapter ||
		profile.gpuDevice || options.graphicsPreference != GraphicsPreference::Automatic || profile.effect == Vn::Effect::Lanczos ||
		profile.effect == Vn::Effect::PixelArt ||
		profile.effect == Vn::Effect::CuNNyFast || profile.effect == Vn::Effect::Anime4KSmall ||
		profile.effect == Vn::Effect::RavuLite) return false;
	// The expensive passes in these effects still run for a small source.
	// Prefer the faster adapter for them on AC power.
	SYSTEM_POWER_STATUS power{};
	return GetSystemPowerStatus(&power) && power.ACLineStatus == 1 && power.SystemStatusFlag == 0;
}

bool StartAttemptFor(HWND source, const Vn::Profile& profile, bool force,
	std::optional<bool> windowedOverride = std::nullopt,
	Vn::PlaybackSession::Action reason = Vn::PlaybackSession::Action::Queue) {
	using Action = Vn::PlaybackSession::Action;
	DWORD process = 0;
	const DWORD thread = GetWindowThreadProcessId(source, &process);
	if (!process || !thread) return false;
	const bool retry = reason == Action::RetryOnDisplay || reason == Action::RetryWithGdi;
	if (retry && (!controls.attempt || !controls.attempt->feedback->MatchesSource(source))) return false;
	auto options = MakeOptions(profile, windowedOverride);
	const bool preferFast = !retry && PreferFastPlayerAdapter(profile, options);
	if (preferFast) {
		options.graphicsPreference = GraphicsPreference::HighPerformance;
		Logger::Get().Info("Automatic GPU selection prefers the high-performance adapter for this effect");
	}

	if (!retry && !controls.playback.Begin(preferFast)) return false;
	const auto ticket = controls.playback.Ticket();
	++controls.comparisonTicket;
	if (controls.attempt) controls.attempt->feedback->Cancel();
	options.feedback = std::make_shared<ScalingFeedback>(ticket, source, process, thread, NotifyPlayback);
	controls.attempt = StartAttempt{ source, profile, windowedOverride, options.feedback };
	if (!runtime->Start(source, std::move(options), force)) {
		controls.RetirePlayback();
		return false;
	}
	if (controls.attachment) {
		auto& attachment = *controls.attachment;
		attachment.deadline = Clock::now() + std::chrono::seconds(30);
		attachment.source = source;
		attachment.candidate = nullptr;
		attachment.replacementDeadline.reset();
		attachment.paused = false;
	}
	return true;
}

bool IsAttachmentWindow(HWND source) noexcept {
	if (!IsSource(source) || source != GetAncestor(source, GA_ROOT) ||
		(GetWindowLongPtrW(source, GWL_EXSTYLE) & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE))) {
		return false;
	}
	const HWND owner = GetWindow(source, GW_OWNER);
	RECT ownerBounds{};
	const bool visibleOwner = owner && IsWindowVisible(owner) &&
		(!GetWindowRect(owner, &ownerBounds) || ownerBounds.left != ownerBounds.right || ownerBounds.top != ownerBounds.bottom);
	RECT client{};
	return !visibleOwner && GetClientRect(source, &client) &&
		client.right - client.left >= 64 && client.bottom - client.top >= 64;
}

bool IsStableAttachment(Attachment& attachment, HWND source, Clock::time_point now) noexcept {
	if (attachment.candidate != source) {
		attachment.candidate = source;
		attachment.candidateSince = now;
	}
	return source && now - attachment.candidateSince >= std::chrono::milliseconds(200);
}

struct AttachmentWindowMatch {
	HWND window = nullptr;
	DWORD pid = 0;
	wil::unique_process_handle process;
};

bool MatchesAttachmentFilter(const LaunchOptions& launch, HWND window) {
	if (launch.attachTitle.empty() && launch.attachClass.empty()) {
		return true;
	}
	const auto identity = ReadWindowIdentity(window);
	if (!launch.attachTitle.empty() && (!identity.completeTitle ||
		Vn::NormalizeWindowProfileKeyField(identity.title) != std::wstring_view(launch.attachTitle))) {
		return false;
	}
	return launch.attachClass.empty() ||
		Vn::NormalizeWindowProfileKeyField(identity.windowClass) == std::wstring_view(launch.attachClass);
}

AttachmentWindowMatch MatchAttachmentWindow(HWND window, const LaunchOptions& launch, DWORD exactPid) {
	if (!IsAttachmentWindow(window)) {
		return {};
	}
	const DWORD pid = SourcePid(window);
	if (!pid || (exactPid && pid != exactPid)) {
		return {};
	}
	wil::unique_process_handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid));
	std::wstring image;
	if (!process || FAILED(wil::QueryFullProcessImageNameW(process.get(), 0, image)) ||
		CompareStringOrdinal(image.c_str(), -1, launch.attachPath.c_str(), -1, TRUE) != CSTR_EQUAL ||
		!MatchesAttachmentFilter(launch, window)) {
		return {};
	}
	return { window, pid, std::move(process) };
}

AttachmentWindowMatch FindAttachmentWindow(const LaunchOptions& launch, DWORD exactPid = 0) {
	auto front = MatchAttachmentWindow(GetForegroundWindow(), launch, exactPid);
	if (front.window || !launch.CanAttachInBackground()) {
		return front;
	}
	struct Search {
		const LaunchOptions& launch;
		DWORD exactPid;
		AttachmentWindowMatch unique;
	};
	Search search{ launch, exactPid, {} };
	EnumWindows([](HWND window, LPARAM data) -> BOOL {
		auto& search = *reinterpret_cast<Search*>(data);
		auto matched = MatchAttachmentWindow(window, search.launch, search.exactPid);
		if (!matched.window) {
			return TRUE;
		}
		if (search.unique.window) {
			search.unique = {};
			return FALSE;
		}
		search.unique = std::move(matched);
		return TRUE;
	}, reinterpret_cast<LPARAM>(&search));
	return std::move(search.unique);
}

bool RevalidateAttachment(const LaunchOptions& launch, const AttachmentWindowMatch& match) {
	return IsAttachmentWindow(match.window) && SourcePid(match.window) == match.pid &&
		WaitForSingleObject(match.process.get(), 0) == WAIT_TIMEOUT &&
		MatchesAttachmentFilter(launch, match.window) &&
		(launch.CanAttachInBackground() || GetForegroundWindow() == match.window);
}

void ClosePanelWithCode(HWND panel, int exitCode) noexcept {
	controls.exitCode = exitCode;
	DestroyWindow(panel);
}

bool CheckPlayerVolumes(HWND panel) noexcept {
	const DWORD driveMask = GetLogicalDrives();
	if (const DWORD status = Vn::PlayerVolumes::CheckInstalled(Win32Helper::GetExePath().parent_path())) {
		ClosePanelWithCode(panel, int(status));
		return false;
	}
	controls.mountedDrives = driveMask;
	controls.nextVolumeTopologyCheck = Clock::now() + VolumeTopologyInterval;
	return true;
}

void EndInteractivePublication(const wchar_t* status) noexcept {
	++controls.comparisonTicket;
	controls.RetirePlayback();
	controls.detachedTarget.reset();
	runtime->Stop();
	detachedOutput.reset();
	viewportManifest.reset();
	textureManifest.reset();
	SetStatus(status);
}

bool PollDetachedTarget(HWND panel) noexcept {
	const auto& target = *controls.detachedTarget;
	const auto end = [&](const wchar_t* message, int exitCode) {
		if (target.interactive) {
			EndInteractivePublication(message);
		} else {
			ClosePanelWithCode(panel, exitCode);
		}
		return false;
	};
	const DWORD state = WaitForSingleObject(target.owner.get(), 0);
	if (state == WAIT_OBJECT_0 || SourcePid(target.source) != target.pid) {
		Logger::Get().Info("The exact detached source ended");
		return end(UiText(L"The source window closed. Background publishing stopped.",
			L"源窗口已关闭，后台发布已停止。",
			L"來源視窗已關閉，背景傳送已停止。",
			L"入力元のウィンドウが閉じたため、バックグラウンド出力を停止しました。"),
			controls.playback.Starting() ? 6 : 0);
	}
	if (state != WAIT_TIMEOUT) {
		Logger::Get().Win32Error("Could not monitor the detached source process");
		return end(UiText(L"Could not keep track of the source window.",
			L"无法继续跟踪源窗口。",
			L"無法繼續追蹤來源視窗。",
			L"入力元のウィンドウを追跡できなくなりました。"), 6);
	}
	if (controls.playback.Starting() && Clock::now() >= target.startupDeadline) {
		Logger::Get().Error("The detached source did not produce a first frame within the startup limit");
		return end(UiText(L"The source did not produce a first frame.",
			L"源窗口未提供首帧。",
			L"來源視窗未提供第一幀畫面。",
			L"入力元のウィンドウから最初のフレームを取得できませんでした。"), 6);
	}
	return true;
}

bool PollReplacementWindow(HWND panel, Attachment& attachment, DWORD exactPid, Clock::time_point now) {
	if (attachment.paused || SourcePid(attachment.source) == exactPid) {
		return true;
	}
	if (!attachment.replacementDeadline) {
		attachment.replacementDeadline = now + std::chrono::seconds(attachment.launch.attachWait);
	}
	if (now >= *attachment.replacementDeadline) {
		Logger::Get().Info("The attached game did not expose an eligible replacement window");
		ClosePanelWithCode(panel, 5);
		return false;
	}
	if (runtime->State() != ScalingState::Idle) {
		return true;
	}

	const auto match = FindAttachmentWindow(attachment.launch, exactPid);
	if (!IsStableAttachment(attachment, match.window, now) || !RevalidateAttachment(attachment.launch, match)) {
		return true;
	}
	const auto profile = attachment.launch.ApplyTo(FindWindowProfile(match.window, attachment.launch.attachPath));
	if (!StartAttemptFor(match.window, profile, false)) {
		Logger::Get().Error("Could not schedule the replacement game window");
		ClosePanelWithCode(panel, 6);
		return false;
	}
	Logger::Get().Info(fmt::format("Followed a replacement window owned by PID {}", exactPid));
	return true;
}

bool PollAttachment(HWND panel) {
	auto& attachment = *controls.attachment;
	const auto now = Clock::now();
	if (attachment.process) {
		const DWORD state = WaitForSingleObject(attachment.process.get(), 0);
		if (state == WAIT_OBJECT_0) {
			Logger::Get().Info("The attached game process ended");
			ClosePanelWithCode(panel, 0);
			return false;
		}
		const DWORD exactPid = GetProcessId(attachment.process.get());
		if (state != WAIT_TIMEOUT || !exactPid) {
			Logger::Get().Win32Error("Could not monitor the attached game process");
			ClosePanelWithCode(panel, 6);
			return false;
		}
		if (controls.playback.Starting() && now >= attachment.deadline &&
			SourcePid(attachment.source) == exactPid) {
			Logger::Get().Error("The attached game did not produce a first frame within the startup limit");
			ClosePanelWithCode(panel, 6);
			return false;
		}
		return PollReplacementWindow(panel, attachment, exactPid, now);
	}

	if (now >= attachment.deadline) {
		Logger::Get().Info("Timed out waiting for an eligible window of the requested executable");
		ClosePanelWithCode(panel, 5);
		return false;
	}
	auto match = FindAttachmentWindow(attachment.launch);
	if (!IsStableAttachment(attachment, match.window, now) || !RevalidateAttachment(attachment.launch, match)) {
		return false;
	}
	const auto profile = attachment.launch.ApplyTo(FindWindowProfile(match.window, attachment.launch.attachPath));
	if (!StartAttemptFor(match.window, profile, false)) {
		Logger::Get().Error("Could not schedule the attached game's scaling worker");
		ClosePanelWithCode(panel, 6);
		return false;
	}
	attachment.process = std::move(match.process);
	Logger::Get().Info(fmt::format("Attached to the requested process (PID {})", match.pid));
	return true;
}

void BeginScaling(HWND source, std::optional<bool> windowed) {
	if (controls.detachedTarget || controls.choosingPublication) {
		return;
	}
	if (controls.attachment) {
		const auto& attachment = *controls.attachment;
		const DWORD pid = attachment.process ? GetProcessId(attachment.process.get()) : 0;
		if (!pid || WaitForSingleObject(attachment.process.get(), 0) != WAIT_TIMEOUT) {
			return;
		}
		const auto& launch = attachment.launch;
		const auto eligible = [&](HWND window) {
			return IsAttachmentWindow(window) && SourcePid(window) == pid && MatchesAttachmentFilter(launch, window);
		};
		if (launch.CanAttachInBackground() && !eligible(source)) {
			source = eligible(attachment.source) ? attachment.source : FindAttachmentWindow(launch, pid).window;
		}
		if (eligible(source) && (launch.CanAttachInBackground() || source == GetForegroundWindow())) {
			auto profile = launch.ApplyTo(FindWindowProfile(source, launch.attachPath));
			if (windowed) {
				profile.windowed = *windowed;
			}
			if (!StartAttemptFor(source, profile, true)) {
				SetStatus(UiText(L"The scaling worker could not start.", L"缩放线程启动失败。", L"無法啟動放大程序。", L"拡大処理を起動できませんでした。"));
			}
		}
		return;
	}
	if (!IsSource(source)) {
		SetStatus(UiText(L"Bring the game to the front and try again.",
			L"请切到游戏，再开始放大。",
			L"請切換到遊戲，再試一次。",
			L"ゲームを最前面にしてもう一度お試しください。"));
		return;
	}
	std::optional<Vn::Profile> profile;
	if (controls.uiSession) {
		profile = GlobalPlayerProfile();
	} else if (const auto* selected = SelectedWindow();
		selected && selected->handle == source && selected->process == SourcePid(source)) {
		const auto identity = ReadWindowIdentity(source);
		const auto liveScope = identity.Scope();
		const auto displayedScope = selected->identity.Scope();
		const bool titleScopeChanged = liveScope != displayedScope && (
			SendMessageW(controls.windowProfileScope, BM_GETCHECK, 0, 0) == BST_CHECKED ||
			profiles.HasScoped(selected->executable, displayedScope) || profiles.HasScoped(selected->executable, liveScope));
		profile = titleScopeChanged ? std::optional(profiles.Find(selected->executable, liveScope, DefaultProfile())) : ReadControls();
	} else {
		const auto gameKey = Win32Helper::IsAppSilo() ? IsolatedProfileGroup : Win32Helper::GetWindowExePath(source);
		profile = FindWindowProfile(source, gameKey);
	}
	if (!profile) {
		SetStatus(UiText(L"Use percentages in order: left < right and top < bottom.",
			L"请输入 0 到 100 的百分比。左边界须小于右边界，上边界须小于下边界。",
			L"請輸入 0 到 100 的百分比。左側須小於右側，上方須小於下方。",
			L"0 から 100 の割合を入力してください。左は右より、上は下より小さい値にしてください。"));
		return;
	}
	ApplyPlayDefaults(*profile);
	if (GetForegroundWindow() != source) {
		if (controls.uiSession && Win32Helper::IsAppSilo()) {
			SetStatus(UiText(L"The foreground window changed. Try again.",
				L"前台窗口已变化，请重试。",
				L"前景視窗已變更，請再試一次。",
				L"最前面のウィンドウが変わりました。もう一度お試しください。"));
			return;
		}
		if (!profile->alignedInput && !SetForegroundWindow(source)) {
			SetStatus(UiText(L"Bring the game to front and press Alt+Shift+F9 or F10.",
				L"请先切到游戏，再按 Alt+Shift+F9 或 F10。",
				L"請切回遊戲，再按 Alt+Shift+F9 或 F10。",
				L"ゲームに戻り、Alt+Shift+F9 または F10 を押してください。"));
			return;
		}
	}
	if (windowed && !controls.uiSession) {
		profile->windowed = *windowed;
	}

	if (controls.automaticPlay && !controls.uiSession && GetForegroundWindow() == controls.uiClientWindow) SetForegroundWindow(source);
	if (StartAttemptFor(source, *profile, true, windowed)) {
		SetStatus(UiText(L"Starting upscaling…", L"正在开始放大…", L"正在開始放大…", L"拡大を開始しています…"));
	} else {
		SetStatus(UiText(L"Could not start upscaling.", L"无法开始放大。", L"無法開始放大。", L"拡大を開始できませんでした。"));
	}
}

void StartForegroundGame(std::optional<bool> windowed) {
	if (!CheckPlayerVolumes(controlWindow.load())) return;
	const HWND foreground = GetForegroundWindow();
	auto choice = ReadWindowChoice(foreground);
	if (!choice || GetForegroundWindow() != foreground) {
		SetStatus(UiText(L"Switch to the game during the countdown and try again.",
			L"请重新开始，并在倒计时结束前切到游戏。",
			L"請重新開始，並在倒數結束前切換到遊戲。",
			L"やり直して、カウントダウンが終わる前にゲームに切り替えてください。"));
		return;
	}
	const DWORD pid = choice->process;
	BindForegroundChoice(std::move(*choice));
	if (GetForegroundWindow() != foreground || SourcePid(foreground) != pid) {
		SetStatus(UiText(L"The foreground window changed. Try again.",
			L"前台窗口已变化，请重试。",
			L"前景視窗已變更，請再試一次。",
			L"最前面のウィンドウが変わりました。もう一度お試しください。"));
		return;
	}
	BeginScaling(foreground, windowed);
}

bool CompleteShortcutCapture(bool allowed) {
	const auto request = std::exchange(controls.shortcutCapture, std::nullopt);
	if (!request) return false;
	if (!allowed) {
		SetStatus(UiText(L"Allow Illusory Body to capture windows in Windows screenshot privacy settings.",
			L"请在 Windows 的屏幕截图隐私设置中允许 Illusory Body 捕获窗口。",
			L"請在 Windows 的螢幕擷取隱私權設定中，允許 Illusory Body 擷取視窗。",
			L"Windows の画面キャプチャに関するプライバシー設定で、Illusory Body にウィンドウのキャプチャを許可してください。"));
	} else if (GetForegroundWindow() != request->source || SourcePid(request->source) != request->pid) {
		SetStatus(UiText(L"Bring the game forward and press the shortcut again.",
			L"请切回游戏，再按一次放大快捷键。",
			L"請切回遊戲，再按一次放大快速鍵。",
			L"ゲームに戻り、拡大のショートカットをもう一度押してください。"));
	} else if (runtime->State() == ScalingState::Idle && !controls.playback.Starting() && !controls.foregroundCountdown) {
		StartForegroundGame(request->windowed);
	}
	return true;
}

void StartForegroundShortcut(bool windowed) {
	if (controls.shortcutCapture) return;
	using namespace winrt::Windows::Security::Authorization::AppCapabilityAccess;
	try {
		if (AppCapability::Create(L"graphicsCaptureProgrammatic").CheckAccess() == AppCapabilityAccessStatus::Allowed) {
			StartForegroundGame(windowed);
			return;
		}
	} catch (const winrt::hresult_error&) {}
	const HWND source = GetForegroundWindow();
	if (const auto game = ReadWindowChoice(source)) {
		controls.shortcutCapture = Controls::ShortcutCapture{ source, game->process, windowed };
		SetStatus(UiText(L"Waiting for Windows to allow screen capture…",
			L"正在等待 Windows 确认画面捕获权限…",
			L"正在等待 Windows 確認畫面擷取權限…",
			L"Windows の画面キャプチャ許可を待っています…"));
	} else {
		StartForegroundGame(windowed);
	}
}

void UpdatePlayerViewStatus(HWND output) {
	const auto view = VnPlayerView(reinterpret_cast<uintptr_t>(GetPropW(output, L"VN.PlayerView")));
	if (view == VnPlayerView::None || view == controls.lastView) return;
	controls.lastView = view;
	switch (view) {
	case VnPlayerView::Window:
		SetStatus(UiText(L"Upscaling in a window. Move to the top centre for controls.",
			L"正在窗口中放大。将鼠标移到画面顶部中央可打开工具栏。",
			L"正在視窗中放大。將滑鼠移到畫面上緣中央可開啟工具列。",
			L"ウィンドウで拡大中です。画面上端の中央にマウスを移動するとツールバーが表示されます。"));
		break;
	case VnPlayerView::Fullscreen:
		SetStatus(UiText(L"Upscaling full screen. Move to the top centre for controls.",
			L"正在全屏放大。将鼠标移到画面顶部中央可打开工具栏。",
			L"正在全螢幕放大。將滑鼠移到畫面上緣中央可開啟工具列。",
			L"全画面で拡大中です。画面上端の中央にマウスを移動するとツールバーが表示されます。"));
		break;
	case VnPlayerView::Native:
		SetStatus(UiText(L"Native mouse input. Use the top toolbar to enlarge the picture again.",
			L"可在游戏原位使用鼠标。通过顶部工具栏可再次放大画面。",
			L"可在原本的遊戲視窗使用滑鼠。透過上方工具列可再次放大。",
			L"元のゲームウィンドウでマウスを操作できます。上部のツールバーから再び拡大できます。"));
		break;
	case VnPlayerView::Companion:
		SetStatus(UiText(L"Use the mouse in the game. The larger picture beside it follows your cursor.",
			L"在原游戏窗口操作鼠标，旁边的放大画面会显示对应的光标。",
			L"請在原本的遊戲視窗操作滑鼠。旁邊的放大畫面會顯示對應的游標。",
			L"元のゲームウィンドウでマウスを操作してください。隣の拡大画面にカーソルの位置が表示されます。"));
		break;
	}
}

bool ArmForegroundCountdown(std::optional<bool> windowed = std::nullopt) noexcept {
	if (controls.shortcutCapture || controls.foregroundCountdown || controls.playback.Starting() ||
		runtime->State() != ScalingState::Idle) return false;
	controls.foregroundCountdown.emplace(Controls::ForegroundCountdown{Clock::now() + std::chrono::seconds(3), windowed});
	return true;
}

std::optional<std::filesystem::path> ChoosePublicationPath(HWND panel) {
	if (Win32Helper::IsAppSilo()) return std::nullopt;
	auto dialog = winrt::try_create_instance<IFileSaveDialog>(__uuidof(FileSaveDialog));
	DWORD flags = 0;
	const COMDLG_FILTERSPEC types[] = {{UiText(L"VN shared texture", L"VN 共享纹理", L"VN 共用紋理", L"VN 共有テクスチャ"), L"*.vns"}};
	if (!dialog || FAILED(dialog->GetOptions(&flags)) ||
		FAILED(dialog->SetOptions((flags & ~FOS_OVERWRITEPROMPT) |
			FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_DONTADDTORECENT | FOS_NOCHANGEDIR | FOS_STRICTFILETYPES)) ||
		FAILED(dialog->SetFileTypes(1, types)) || FAILED(dialog->SetDefaultExtension(L"vns")) ||
		FAILED(dialog->SetFileName(L"vn-background.vns")) ||
		FAILED(dialog->SetTitle(UiText(L"Publish background video to a new file",
			L"将后台画面发布到新文件",
			L"將背景畫面傳送到新檔案",
			L"バックグラウンド映像を新しいファイルに出力")))) {
		return std::nullopt;
	}
	const HRESULT selected = dialog->Show(DialogOwner(panel));
	if (selected == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
		return std::filesystem::path{};
	}
	winrt::com_ptr<IShellItem> item;
	wil::unique_cotaskmem_string path;
	if (FAILED(selected) || FAILED(dialog->GetResult(item.put())) ||
		FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, path.put()))) {
		return std::nullopt;
	}
	return std::filesystem::path(path.get());
}

void StartInteractivePublication(HWND panel) {
	if (Win32Helper::IsAppSilo()) {
		SetStatus(UiText(L"Use Display Capture or Window Capture in OBS.",
			L"请在 OBS 中使用显示器采集或窗口采集。",
			L"請在 OBS 使用顯示器擷取或視窗擷取。",
			L"OBS で画面キャプチャまたはウィンドウキャプチャを使ってください。"));
		return;
	}
	if (controls.choosingPublication || controls.detachedTarget || controls.attachment ||
		textureManifest || runtime->State() != ScalingState::Idle || controls.playback.Starting()) {
		SetStatus(UiText(L"Stop the current scaling session before publishing background video.",
			L"请先停止当前放大，再发布后台画面。",
			L"請先停止放大，再傳送背景畫面。",
			L"バックグラウンド映像を出力する前に拡大を終了してください。"));
		return;
	}
	const auto* target = SelectedWindow();
	const auto profile = ReadControls();
	const LRESULT canvas = SendMessageW(controls.streamCanvas, CB_GETCURSEL, 0, 0);
	if (!target || !profile || !IsSource(target->handle) || canvas < 0 || size_t(canvas) >= StreamCanvases.size() ||
		SourcePid(target->handle) != target->process) {
		SetStatus(UiText(L"Choose a visible game window and check the profile settings.",
			L"请选择可见的游戏窗口并检查作品配置。",
			L"請選取可見的遊戲視窗並檢查設定。",
			L"表示されているゲームウィンドウを選び、設定を確認してください。"));
		return;
	}
	const HWND source = target->handle;
	const DWORD pid = target->process;
	const bool withGeometry = SendMessageW(controls.streamViewport, BM_GETCHECK, 0, 0) == BST_CHECKED;
	controls.choosingPublication = true;
	const auto finishChoosing = wil::scope_exit([] { controls.choosingPublication = false; });
	const auto path = ChoosePublicationPath(panel);
	if (!path) {
		SetStatus(UiText(L"Could not open the publication file picker.",
			L"无法打开后台发布文件对话框。",
			L"無法開啟背景傳送的檔案選擇視窗。",
			L"バックグラウンド出力のファイル選択画面を開けませんでした。"));
		return;
	}
	if (path->empty()) {
		return;
	}
	if (CompareStringOrdinal(path->extension().c_str(), -1, L".vns", -1, TRUE) != CSTR_EQUAL) {
		SetStatus(UiText(L"Use the .vns extension for background video.",
			L"请给后台画面文件使用 .vns 扩展名。",
			L"請使用 .vns 副檔名儲存背景畫面。",
			L"バックグラウンド映像には .vns の拡張子を使ってください。"));
		return;
	}
	wil::unique_process_handle owner(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
	if (!owner || !IsSource(source) || SourcePid(source) != pid || WaitForSingleObject(owner.get(), 0) != WAIT_TIMEOUT) {
		SetStatus(UiText(L"The selected game window closed. Refresh the list.",
			L"所选游戏窗口已关闭，请刷新列表。",
			L"所選的遊戲視窗已關閉，請重新整理清單。",
			L"選択したゲームウィンドウが閉じました。一覧を更新してください。"));
		return;
	}
	auto texture = std::make_shared<VnSharedTextureManifest>();
	std::shared_ptr<VnSharedViewportManifest> viewport;
	HRESULT opened = texture->Create(path->c_str());
	if (SUCCEEDED(opened) && withGeometry) {
		auto geometryPath = *path;
		geometryPath.replace_extension(L".vnv");
		viewport = std::make_shared<VnSharedViewportManifest>();
		opened = viewport->Create(geometryPath.c_str());
	}
	if (FAILED(opened)) {
		Logger::Get().ComError("Could not reserve the selected background publication", opened);
		SetStatus(UiText(L"Could not create the publication files. Choose a new filename in a writable folder.",
			L"无法创建发布文件。请选择可写目录中的新文件名。",
			L"無法建立輸出檔案。請在可寫入的資料夾使用新的檔名。",
			L"出力ファイルを作成できませんでした。書き込み可能なフォルダーで別のファイル名を選んでください。"));
		return;
	}
	textureManifest = std::move(texture);
	viewportManifest = std::move(viewport);
	detachedOutput = StreamCanvases[size_t(canvas)];
	controls.detachedTarget.emplace(DetachedTarget{
		source, pid, std::move(owner), Clock::now() + std::chrono::seconds(30), true
	});
	if (!StartAttemptFor(source, *profile, false)) {
		EndInteractivePublication(UiText(L"The background publishing worker could not start.",
			L"后台发布线程启动失败。",
			L"無法啟動背景傳送程序。",
			L"バックグラウンド出力を開始できませんでした。"));
		return;
	}
	SetStatus(UiText(L"Opening the selected background game window…",
		L"正在打开所选游戏窗口的后台捕获…",
		L"正在擷取所選遊戲視窗的背景畫面…",
		L"選択したゲームのバックグラウンド映像を取得しています…"));
}

void StopScaling() {
	if (controls.foregroundCountdown) {
		controls.foregroundCountdown.reset();
		SetStatus(ReadyStatus());
		return;
	}
	if (controls.detachedTarget && controls.detachedTarget->interactive) {
		EndInteractivePublication(UiText(L"Background publishing stopped.",
			L"后台发布已停止。",
			L"背景傳送已停止。",
			L"バックグラウンド出力を停止しました。"));
		return;
	}
	++controls.comparisonTicket;
	controls.RetirePlayback();
	if (controls.attachment) {
		controls.attachment->paused = true;
	}
	runtime->Stop();
	SetStatus(UiText(L"Scaling stopped.", L"放大已停止。", L"放大已停止。", L"拡大を終了しました。"));
}

void RequestRegionSnapshot(RegionPurpose purpose) {
	if (runtime->State() != ScalingState::Scaling) {
		SetStatus(UiText(L"Start scaling to open a preview of the source image.",
			L"请先放大游戏，再打开源画面预览。",
			L"請先放大遊戲，再開啟原畫面預覽。",
			L"元の画面をプレビューするには、先にゲームを拡大してください。"));
		return;
	}
	if (requestedRegion) {
		return;
	}

	requestedRegion = purpose;
	runtime->CaptureSourceSnapshot([](std::unique_ptr<CaptureSnapshot> frame) {
		std::lock_guard lock(snapshotMutex);
		if (HWND panel = controlWindow.load()) {
			pendingSnapshot = std::move(frame);
			if (!PostMessageW(panel, SnapshotReadyMessage, 0, 0)) {
				pendingSnapshot.reset();
			}
		}
	});
}

bool ApplyScalingShortcut(bool windowed) {
	if (controls.detachedTarget || controls.choosingPublication) return false;
	controls.foregroundCountdown.reset();
	if (controls.uiSession && !controls.playback.Starting() && runtime->State() == ScalingState::Scaling) {
		runtime->ToggleScaling(windowed);
	} else if (controls.playback.Starting() || runtime->State() != ScalingState::Idle) {
		StopScaling();
	} else if (controls.uiSession) {
		StartForegroundShortcut(windowed);
	} else {
		const HWND focus = GetForegroundWindow();
		BeginScaling(controls.automaticPlay && focus == controls.uiClientWindow ? SelectedSourceWindow() : focus, windowed);
	}
	return true;
}

void ToggleComparison() {
	if (runtime->State() != ScalingState::Scaling) {
		SetStatus(UiText(L"Start scaling to compare with bilinear.",
			L"请先放大，再与双线性插值比较。",
			L"請先放大，再與雙線性插值比較。",
			L"バイリニア補間と比較するには、先に拡大を開始してください。"));
		return;
	}
	const auto ticket = ++controls.comparisonTicket;
	runtime->ToggleComparison([ticket](ComparisonView view) {
		if (HWND panel = controlWindow.load()) {
			PostMessageW(panel, ComparisonReadyMessage, WPARAM(view), LPARAM(ticket));
		}
	});
}

void HandleRegionSnapshot(HWND panel) {
	const auto purpose = std::exchange(requestedRegion, std::nullopt);
	std::unique_ptr<CaptureSnapshot> frame;
	{
		std::lock_guard lock(snapshotMutex);
		frame = std::move(pendingSnapshot);
	}

	if (!purpose || !frame) {
		SetStatus(UiText(L"Could not read the current game frame. Try again after it displays.",
			L"读不到当前游戏帧。请等待放大画面显示后重试。",
			L"無法讀取目前的遊戲畫面。請等畫面顯示後再試一次。",
			L"現在のゲーム画面を読み取れませんでした。拡大画面が表示されてからもう一度お試しください。"));
		return;
	}
	const HWND source = frame->source;
	const DWORD process = frame->process;
	DWORD actualProcess = 0;
	GetWindowThreadProcessId(source, &actualProcess);
	if (!IsSource(source) || process != actualProcess) {
		SetStatus(UiText(L"The game window closed before the capture completed.",
			L"游戏窗口在完成捕获前已关闭。",
			L"遊戲視窗在擷取完成前已關閉。",
			L"キャプチャが完了する前にゲームウィンドウが閉じました。"));
		return;
	}
	const std::wstring executable = Win32Helper::IsAppSilo() ? IsolatedProfileGroup : Win32Helper::GetWindowExePath(source);
	if (executable.empty()) {
		SetStatus(UiText(L"The selected game's executable could not be identified.",
			L"无法识别所选游戏的可执行文件。",
			L"無法識別所選遊戲的執行檔。",
			L"選択したゲームの実行ファイルを特定できませんでした。"));
		return;
	}

	const WindowChoice* selected = SelectedWindow();
	const auto current = selected && selected->handle == source ? ReadControls() : std::nullopt;
	const bool crop = purpose == RegionPurpose::CaptureCrop;
	const auto bounds = crop ? FullBounds
		: (current ? current->dialogue.bounds : FindWindowProfile(source, executable).dialogue.bounds);
	const auto capturedBounds = frame->captureBounds;
	const auto width = frame->width;
	const auto height = frame->height;

	if (!Vn::OpenDialoguePicker(DialogOwner(panel), std::move(frame), bounds, crop,
		[source, process, executable, crop, capturedBounds, width, height](std::array<float, 4> value) {
		if (crop && ((value[2] - value[0]) * width < 64 || (value[3] - value[1]) * height < 64)) {
			SetStatus(UiText(L"Select at least 64 × 64 source pixels.",
				L"请至少选中原画面的 64 × 64 个像素。",
				L"請選取原畫面中至少 64 × 64 像素的範圍。",
				L"元の画面で 64 × 64 ピクセル以上の範囲を選んでください。"));
			return;
		}
		DWORD currentProcess = 0;
		GetWindowThreadProcessId(source, &currentProcess);
		if (currentProcess != process || !IsSource(source)) {
			SetStatus(UiText(L"The source window closed.", L"源窗口已关闭。", L"來源視窗已關閉。", L"入力元のウィンドウが閉じました。"));
			return;
		}
		const WindowChoice* game = SelectedWindow();
		if (!game || game->handle != source || game->executable != executable) {
			if (controls.uiSession) {
				SetStatus(UiText(L"The game changed. Open its picture preview again.",
					L"游戏窗口已变化，请重新打开画面预览。",
					L"遊戲已變更，請重新開啟畫面預覽。",
					L"ゲームが変わりました。プレビューを開き直してください。"));
				return;
			}
			RefreshWindows();
			const auto match = std::ranges::find_if(controls.choices, [&](const WindowChoice& candidate) {
				return candidate.handle == source && candidate.process == process && candidate.executable == executable;
			});
			if (match == controls.choices.end()) {
				SetStatus(UiText(L"The game window closed. The rectangle was discarded.",
					L"游戏窗口已关闭，未应用框选区域。",
					L"遊戲視窗已關閉，未套用所選區域。",
					L"ゲームウィンドウが閉じたため、選択した範囲を適用できませんでした。"));
				return;
			}
			SendMessageW(controls.windows, CB_SETCURSEL, WPARAM(std::distance(controls.choices.begin(), match)), 0);
			LoadSelectedProfile();
		}
		if (crop) {
			value = {
				std::lerp(capturedBounds[0], capturedBounds[2], value[0]),
				std::lerp(capturedBounds[1], capturedBounds[3], value[1]),
				std::lerp(capturedBounds[0], capturedBounds[2], value[2]),
				std::lerp(capturedBounds[1], capturedBounds[3], value[3])
			};
			if (Vn::ValidBounds(value)) {
				SetCaptureBounds(value);
				SetStatus(UiText(L"Crop selected. Restart scaling to apply it.",
					L"已框选裁剪区域。重新开始放大即可应用。",
					L"已選取裁切區域。重新開始放大即可套用。",
					L"切り抜き範囲を選択しました。拡大をやり直すと反映されます。"));
			}
		} else {
			SetDialogueBounds(value);
			SetStatus(UiText(L"Dialogue area selected. Restart scaling to apply it.",
				L"已框选对白区域。重新开始放大即可应用。",
				L"已選取對話區域。重新開始放大即可套用。",
				L"セリフの範囲を選択しました。拡大をやり直すと反映されます。"));
		}
	})) {
		SetStatus(UiText(L"Could not open the source preview.", L"无法打开源画面预览。", L"無法開啟原畫面預覽。", L"元の画面のプレビューを開けませんでした。"));
	}
}

HWND AddControl(HWND parent, const wchar_t* kind, const wchar_t* label,
	DWORD style, int x, int y, int width, int height, int id = 0)
{
	const UINT dpi = GetDpiForWindow(parent);
	HWND window = CreateWindowW(kind, label, style | WS_CHILD | WS_VISIBLE,
		MulDiv(x, dpi, USER_DEFAULT_SCREEN_DPI), MulDiv(y, dpi, USER_DEFAULT_SCREEN_DPI),
		MulDiv(width, dpi, USER_DEFAULT_SCREEN_DPI), MulDiv(height, dpi, USER_DEFAULT_SCREEN_DPI),
		parent, HMENU(INT_PTR(id)), GetModuleHandleW(nullptr), nullptr);
	if (window) {
		controls.layout.Add(window, { x, y, x + width, y + height });
	}
	return window;
}

void AdjustControlDpi(HWND panel) {
	const UINT dpi = GetDpiForWindow(panel);
	controls.layout.ChangeDpi(panel);
	SendMessageW(controls.viewport, CB_SETDROPPEDWIDTH, WPARAM(MulDiv(442, dpi, USER_DEFAULT_SCREEN_DPI)), 0);
}

void MakeControls(HWND panel) {
	AddControl(panel, L"STATIC", UiText(L"Game window", L"游戏窗口", L"遊戲視窗", L"ゲームウィンドウ"), 0, 18, 19, 110, 24);
	controls.windows = AddControl(panel, L"COMBOBOX", nullptr, CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
		126, 14, 365, 216, GameWindowId);
	AddControl(panel, L"BUTTON", UiText(L"Refresh", L"刷新", L"重新整理", L"更新"), WS_TABSTOP, 505, 14, 82, 27, RefreshId);
	AddControl(panel, L"STATIC", UiText(L"Upscaling", L"放大方式", L"放大方式", L"拡大方式"), 0, 18, 65, 110, 24);
	controls.effect = AddControl(panel, L"COMBOBOX", nullptr, CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
		126, 61, 365, 192, EffectId);
	for (const wchar_t* label : {L"CuNNy 4x16 NVL", UiText(L"Dialogue protection (edge clamp)",
		L"对白保护（局部限幅）",
		L"保護對話（限制邊緣）",
		L"セリフを保護（輪郭の強調を抑える）"), UiText(L"Dialogue protection (bilinear)",
		L"对白保护（双线性）",
		L"保護對話（雙線性）",
		L"セリフを保護（バイリニア補間）"),
		L"Lanczos", L"CuNNy Fast NVL", L"FSRCNNX LineArt", L"Anime4K CNN Small",
		UiText(L"Bitmap dialogue (2× / 3×)", L"点阵对白（2 倍或 3 倍）", L"點陣對話（2 倍或 3 倍）", L"ドット文字（2 倍または 3 倍）"), L"ArtCNN C4F16", L"RAVU Lite-AR R3",
		UiText(L"RAVU backgrounds + CuNNy dialogue", L"RAVU 背景 + CuNNy 对白", L"RAVU 背景 + CuNNy 對話", L"RAVU で背景、CuNNy でセリフ"),
		UiText(L"Original pixels", L"点阵原貌", L"像素原貌", L"ドット絵を保持"), L"Anime4K Upscale Denoise L"}) {
		SendMessageW(controls.effect, CB_ADDSTRING, 0, LPARAM(label));
	}
	SendMessageW(controls.effect, CB_SETCURSEL, WPARAM(DefaultProfile().effect), 0);
	AddControl(panel, L"STATIC", UiText(L"Capture", L"捕获方式", L"擷取方式", L"キャプチャ方式"), 0, 18, 111, 110, 24);
	controls.capture = AddControl(panel, L"COMBOBOX", nullptr, CBS_DROPDOWNLIST | WS_TABSTOP, 126, 107, 365, 140);
	SendMessageW(controls.capture, CB_ADDSTRING, 0, LPARAM(UiText(L"Windows Graphics Capture",
		L"Windows 图形捕获",
		L"Windows 圖形擷取",
		L"Windows グラフィックス キャプチャ")));
	SendMessageW(controls.capture, CB_ADDSTRING, 0, LPARAM(UiText(L"GDI (older 2D games)",
		L"GDI（旧版 2D 游戏）",
		L"GDI（舊版 2D 遊戲）",
		L"GDI（古い 2D ゲーム）")));
	SendMessageW(controls.capture, CB_ADDSTRING, 0, LPARAM(UiText(L"DWM shared surface (legacy fallback)",
		L"DWM 共享表面（旧版捕获备选）",
		L"DWM 共用表面（舊版擷取備用）",
		L"DWM 共有サーフェス（旧方式）")));
	SendMessageW(controls.capture, CB_ADDSTRING, 0, LPARAM(UiText(L"Automatic (WGC, then GDI)",
		L"自动（图形捕获失败时尝试 GDI）",
		L"自動（WGC 失敗時改用 GDI）",
		L"自動（WGC が使えないときは GDI）")));
	SendMessageW(controls.capture, CB_SETCURSEL, WPARAM(Vn::Capture::Automatic), 0);
	AddControl(panel, L"STATIC", UiText(L"Mouse input", L"鼠标模式", L"滑鼠模式", L"マウス入力"), 0, 18, 155, 110, 24);
	controls.inputMode = AddControl(panel, L"COMBOBOX", nullptr, CBS_DROPDOWNLIST | WS_TABSTOP,
		126, 151, 365, 140, InputModeId);
	SendMessageW(controls.inputMode, CB_ADDSTRING, 0, LPARAM(UiText(L"Native (game compatibility)",
		L"原生鼠标（游戏兼容）",
		L"原生滑鼠（遊戲相容）",
		L"通常のマウス入力（互換性優先）")));
	SendMessageW(controls.inputMode, CB_ADDSTRING, 0, LPARAM(UiText(L"Streaming (mapped mouse messages)",
		L"串流（映射鼠标消息）",
		L"遠端串流（對應滑鼠訊息）",
		L"ストリーミング（マウスの座標を変換）")));
	SendMessageW(controls.inputMode, CB_ADDSTRING, 0, LPARAM(UiText(L"Same position (for UU Remote / desktop)",
		L"同坐标（UU 远程／远程桌面）",
		L"相同座標（UU 遠端／遠端桌面）",
		L"座標を維持（UU Remote／リモートデスクトップ）")));
	AddControl(panel, L"BUTTON", UiText(L"Test mouse…", L"鼠标检查…", L"測試滑鼠…", L"マウステスト…"), WS_TABSTOP, 502, 151, 85, 27, RemoteInputCheckId);
	controls.windowed = AddControl(panel, L"BUTTON", UiText(L"Scale in a window", L"窗口化放大", L"在視窗中放大", L"ウィンドウで拡大"), BS_AUTOCHECKBOX | WS_TABSTOP, 126, 183, 151, 23);
	AddControl(panel, L"BUTTON", UiText(L"Compare with bilinear", L"比较双线性", L"與雙線性比較", L"バイリニア補間と比較"), WS_TABSTOP, 409, 181, 156, 28, ComparisonId);
	AddControl(panel, L"STATIC", UiText(L"Dialogue rectangle (% of game image)",
		L"对白矩形（占原画面百分比）",
		L"對話區域（占遊戲畫面的百分比）",
		L"セリフの範囲（ゲーム画面に対する割合）"), 0, 18, 224, 490, 22);
	const wchar_t* names[] = { UiText(L"Left", L"左", L"左", L"左"), UiText(L"Top", L"上", L"上", L"上"), UiText(L"Right", L"右", L"右", L"右"), UiText(L"Bottom",
		L"下",
		L"下",
		L"下") };
	for (int i = 0; i < int(std::size(names)); ++i) {
		const int x = 18 + i * 137;
		AddControl(panel, L"STATIC", names[i], 0, x, 255, 55, 22);
		controls.bounds[i] = AddControl(panel, L"EDIT", nullptr, WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP,
			x + 55, 251, 60, 27);
		SendMessageW(controls.bounds[i], EM_SETLIMITTEXT, 15, 0);
	}

	AddControl(panel, L"STATIC", UiText(L"Fullscreen display", L"全屏输出屏幕", L"全螢幕輸出螢幕", L"全画面の出力先"), 0, 18, 298, 135, 24);
	controls.display = AddControl(panel, L"COMBOBOX", nullptr, CBS_DROPDOWNLIST | WS_TABSTOP,
		155, 294, 365, 140, OutputDisplayId);

	AddControl(panel, L"STATIC", UiText(L"Scaling GPU", L"缩放显卡", L"放大用顯示卡", L"拡大用グラフィックスカード"), 0, 18, 338, 135, 24);
	controls.gpu = AddControl(panel, L"COMBOBOX", nullptr, CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 155, 334, 365, 130);

	AddControl(panel, L"STATIC", UiText(L"Effect update limit", L"效果刷新上限", L"畫質處理更新率上限", L"拡大処理の更新頻度の上限"), 0, 18, 378, 135, 24);
	controls.effectRate = AddControl(panel, L"COMBOBOX", nullptr, CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
		155, 374, 365, 157);
	controls.exactPartial = AddControl(panel, L"BUTTON", UiText(L"Recompute only changed areas (CuNNy)",
		L"只重绘变化区域（CuNNy）",
		L"只重繪變更的區域（CuNNy）",
		L"変化した範囲だけを再計算（CuNNy）"),
		BS_AUTOCHECKBOX | WS_TABSTOP, 155, 410, 396, 24, ExactPartialId);

	AddControl(panel, L"STATIC", UiText(L"Source area", L"源窗口区域", L"來源視窗區域", L"キャプチャ範囲"), 0, 18, 448, 135, 24);
	controls.viewport = AddControl(panel, L"COMBOBOX", nullptr, CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
		155, 444, 294, 192, ChildViewportId);
	AddControl(panel, L"BUTTON", UiText(L"Refresh areas", L"刷新区域", L"重新整理區域", L"範囲を更新"), WS_TABSTOP, 459, 444, 106, 27, RefreshViewportsId);
	AddControl(panel, L"STATIC", UiText(L"Source crop", L"源画面裁剪", L"裁切原畫面", L"元の画面の切り抜き"), 0, 18, 488, 135, 24);
	controls.cropDescription = AddControl(panel, L"STATIC", nullptr, 0, 155, 488, 180, 24);
	controls.pickCrop = AddControl(panel, L"BUTTON", UiText(L"Pick crop", L"框选裁剪", L"選取裁切區域", L"切り抜き範囲を選択"), WS_TABSTOP, 343, 484, 106, 27, CropSourceId);
	controls.resetCrop = AddControl(panel, L"BUTTON", UiText(L"Reset crop", L"重置裁剪", L"重設裁切", L"切り抜きをリセット"), WS_TABSTOP, 459, 484, 106, 27, ResetCropId);

	controls.windowProfileScope = AddControl(panel, L"BUTTON", UiText(L"Save only for this window title",
		L"仅为当前窗口标题保存",
		L"只為目前的視窗標題儲存",
		L"現在のウィンドウタイトルにのみ保存"),
		BS_AUTOCHECKBOX | WS_TABSTOP, 155, 518, 365, 25, WindowProfileScopeId);
	AddControl(panel, L"BUTTON", UiText(L"Start scaling", L"开始放大", L"開始放大", L"拡大を開始"), BS_DEFPUSHBUTTON | WS_TABSTOP, 18, 557, 125, 30, StartId);
	AddControl(panel, L"BUTTON", UiText(L"Stop", L"停止", L"停止", L"停止"), WS_TABSTOP, 152, 557, 86, 30, StopId);
	AddControl(panel, L"BUTTON", UiText(L"Save for this game", L"保存此游戏配置", L"儲存這款遊戲的設定", L"このゲームの設定を保存"), WS_TABSTOP, 248, 557, 151, 30, SaveId);
	AddControl(panel, L"BUTTON", UiText(L"Pick dialogue area", L"框选对白区域", L"選取對話區域", L"セリフの範囲を選択"), WS_TABSTOP, 409, 557, 156, 30, PickRegionId);
	AddControl(panel, L"STATIC", UiText(L"Streaming canvas", L"串流画布", L"串流畫面大小", L"配信画面のサイズ"), 0, 18, 606, 133, 24);
	controls.streamCanvas = AddControl(panel, L"COMBOBOX", nullptr, CBS_DROPDOWNLIST | WS_TABSTOP,
		148, 602, 134, 128, StreamingCanvasId);
	for (const SIZE canvas : StreamCanvases) {
		const auto label = fmt::format(L"{} × {}", canvas.cx, canvas.cy);
		SendMessageW(controls.streamCanvas, CB_ADDSTRING, 0, LPARAM(label.c_str()));
	}
	SendMessageW(controls.streamCanvas, CB_SETCURSEL, 2, 0);
	controls.streamViewport = AddControl(panel, L"BUTTON", UiText(L"Share coordinates", L"同时发布坐标", L"一併傳送座標", L"座標も共有"),
		BS_AUTOCHECKBOX | WS_TABSTOP, 293, 603, 129, 24, BackgroundCoordinatesId);
	AddControl(panel, L"BUTTON", UiText(L"Publish to OBS…", L"发布到 OBS…", L"傳送至 OBS…", L"OBS に出力…"), WS_TABSTOP,
		429, 599, 136, 30, BackgroundPublicationId);
	controls.status = AddControl(panel, L"STATIC", UiText(L"Alt+Shift+F9 fullscreen  ·  Alt+Shift+F10 windowed",
		L"Alt+Shift+F9 全屏　Alt+Shift+F10 窗口　Alt+Shift+F11 框选",
		L"Alt+Shift+F9 全螢幕　Alt+Shift+F10 視窗　Alt+Shift+F11 選取區域",
		L"Alt+Shift+F9 全画面　Alt+Shift+F10 ウィンドウ"),
		0, 18, 645, 565, 34);
	AdjustControlDpi(panel);
	if (controls.uiSession) {
		LoadEffectRates(GlobalPlayerProfile().maxEffectRate);
		SetStatus(ReadyStatus());
	} else {
		RefreshWindows();
	}
}

using UiWriter = rapidjson::Writer<rapidjson::StringBuffer>;

void WriteUiText(UiWriter& writer, std::wstring_view value) {
	const auto text = StrHelper::UTF16ToUTF8(value);
	writer.String(text.data(), rapidjson::SizeType(text.size()));
}

std::wstring ReadControlText(HWND control) {
	std::wstring value(size_t(GetWindowTextLengthW(control)) + 1, L'\0');
	value.resize(GetWindowTextW(control, value.data(), int(value.size())));
	return value;
}

void WriteUiState(UiWriter& writer, bool full) {
	const WindowChoice* selected = SelectedWindow();
	const auto state = runtime->State();
	writer.Key("runtime"); writer.StartObject();
	writer.Key("revision"); writer.Uint64(controls.uiRevision);
	writer.Key("status"); WriteUiText(writer, ReadControlText(controls.status));
	writer.Key("state"); writer.String(controls.shortcutCapture ? "permission" :
		controls.foregroundCountdown ? "countdown" : controls.playback.Starting() ? "starting"
		: state == ScalingState::Idle ? "idle" : controls.playback.Playing() ? "active" : "starting");
	writer.Key("secondsLeft"); writer.Int(controls.foregroundCountdown ? int(std::max<int64_t>(0,
		std::chrono::ceil<std::chrono::seconds>(controls.foregroundCountdown->deadline - Clock::now()).count())) : 0);
	writer.Key("fullscreenShortcut"); writer.Bool(controls.fullscreenShortcutKey != 0);
	writer.Key("windowedShortcut"); writer.Bool(controls.windowedShortcutKey != 0);
	writer.Key("fullscreenShortcutKey"); writer.Uint(controls.fullscreenShortcutKey);
	writer.Key("windowedShortcutKey"); writer.Uint(controls.windowedShortcutKey);
	writer.Key("comparisonShortcut"); writer.Bool(controls.comparisonShortcut);
	writer.Key("publishing"); writer.Bool(controls.detachedTarget && controls.detachedTarget->interactive);
	writer.EndObject();
	if (!full) return;

	writer.Key("selected"); writer.Uint64(selected ? reinterpret_cast<uintptr_t>(selected->handle) : 0);
	writer.Key("windows"); writer.StartArray();
	for (const auto& choice : controls.choices) {
		writer.StartObject();
		writer.Key("id"); writer.Uint64(reinterpret_cast<uintptr_t>(choice.handle));
		writer.Key("processId"); writer.Uint(choice.process);
		writer.Key("title"); WriteUiText(writer, choice.identity.title.empty() ? choice.identity.windowClass : choice.identity.title.substr(0, 255));
		writer.Key("app"); WriteUiText(writer, Win32Helper::IsAppSilo() ? L"" : std::filesystem::path(choice.executable).filename().native());
		writer.EndObject();
	}
	writer.EndArray();
	writer.Key("rates"); writer.StartArray();
	for (auto rate : controls.rates) writer.Uint(rate);
	writer.EndArray();
	const auto adapters = HardwareGpuAdapters();
	writer.Key("gpuAdapters"); writer.StartArray();
	for (const auto& adapter : adapters) {
		const auto id = adapter.Id();
		writer.StartObject();
		writer.Key("id"); writer.String(id.c_str());
		writer.Key("name"); WriteUiText(writer, GpuAdapterLabel(adapter, adapters));
		writer.EndObject();
	}
	writer.EndArray();
	const auto profile = GlobalPlayerProfile();
	const auto rate = std::ranges::find(controls.rates, profile.maxEffectRate);
	writer.Key("settings"); writer.StartObject();
	writer.Key("effect"); writer.Int(int(profile.effect));
	writer.Key("gpu"); writer.Int(int(profile.gpu));
	writer.Key("gpuSelection"); writer.Uint(unsigned(SelectedGpuIndex(profile, adapters)));
	writer.Key("rate"); writer.Int(int(std::distance(controls.rates.begin(), rate)));
	writer.Key("windowed"); writer.Bool(profile.windowed);
	writer.Key("partial"); writer.Bool(profile.indirectRegions);
	writer.Key("canPartial"); writer.Bool(Vn::SupportsExactPartial(profile.effect));
	writer.EndObject();
}

enum class UiEditResult { Invalid, Saved, WriteFailed };

UiEditResult ApplyUiEdit(std::string_view key, const rapidjson::Value& value) {
	auto profile = GlobalPlayerProfile();
	if (key == "gpuDevice" && value.IsString()) {
		const std::string_view id(value.GetString(), value.GetStringLength());
		if (id.empty()) {
			SetGpuDevice(profile, nullptr);
		} else {
			const auto adapters = HardwareGpuAdapters();
			const auto match = std::ranges::find(adapters, id, &GpuAdapter::Id);
			if (match == adapters.end()) return UiEditResult::Invalid;
			SetGpuDevice(profile, &*match);
		}
	} else if (value.IsUint()) {
		const auto index = value.GetUint();
		if (key == "effect" && index < unsigned(Vn::Effect::Count) && PlayerEffect(Vn::Effect(index)) == Vn::Effect(index)) {
			profile.effect = Vn::Effect(index);
		} else if (key == "gpu" && index < unsigned(Vn::Gpu::Count)) {
			profile.gpu = Vn::Gpu(index);
			profile.gpuDevice.reset();
		} else if (key == "rate" && index < controls.rates.size()) {
			profile.maxEffectRate = controls.rates[index];
		} else {
			return UiEditResult::Invalid;
		}
	} else if (value.IsBool() && key == "windowed") {
		profile.windowed = value.GetBool();
	} else if (value.IsBool() && key == "partial" && Vn::SupportsExactPartial(profile.effect)) {
		profile.indirectRegions = value.GetBool();
	} else {
		return UiEditResult::Invalid;
	}

	if (!profiles.Save(GlobalPlayerSettings, profile)) return UiEditResult::WriteFailed;
	if (runtime->State() == ScalingState::Idle && !controls.playback.Starting()) {
		SetStatus(UiText(L"Global settings saved.", L"全局设置已保存。", L"全域設定已儲存。", L"共通設定を保存しました。"));
	} else {
		SetStatus(UiText(L"Global settings saved. They apply the next time you start upscaling.",
			L"全局设置已保存，下次开始放大时生效。",
			L"全域設定已儲存，下次開始放大時生效。",
			L"共通設定を保存しました。次回の拡大から反映されます。"));
	}
	return UiEditResult::Saved;
}

std::string HandleUiRequest(HWND panel, std::string_view request) {
	rapidjson::Document json;
	json.Parse<rapidjson::kParseValidateEncodingFlag>(request.data(), request.size());
	const auto string = [&](const char* key) -> std::string_view {
		return json.IsObject() && json.HasMember(key) && json[key].IsString()
			? std::string_view(json[key].GetString(), json[key].GetStringLength()) : std::string_view{};
	};
	const auto op = string("op");
	bool valid = false;
	bool settingsWriteFailed = false;
	if (op == "connect" && json.HasMember("window") && json["window"].IsUint64() && !controls.uiClientWindow) {
		const auto window = reinterpret_cast<HWND>(uintptr_t(json["window"].GetUint64()));
		DWORD pid = 0;
		GetWindowThreadProcessId(window, &pid);
		if (pid && pid == controls.uiClientPid && GetAncestor(window, GA_ROOT) == window) {
			controls.uiClientWindow = window;
			if (json.HasMember("runtimeNotifications") && json["runtimeNotifications"].IsTrue()) {
				controls.uiRuntimeChanged = RegisterWindowMessageW(UiRuntimeChangedMessage);
				NotifyUiRuntimeChanged();
			}
			valid = true;
		}
	} else if (controls.uiClientWindow) {
		if (op == "status" || op == "snapshot") {
			valid = true;
		} else if (op == "shortcutCapture" && json.HasMember("allowed") && json["allowed"].IsBool()) {
			valid = CompleteShortcutCapture(json["allowed"].GetBool());
		} else if (op == "language") {
			if (const auto language = Vn::ParseUiLanguage(StrHelper::UTF8ToUTF16(string("value")))) {
				Vn::CurrentUiLanguage = *language;
				SetStatus(controls.playback.Playing() ? UiText(L"Scaling is active.", L"正在放大游戏画面。", L"正在放大遊戲畫面。", L"ゲーム画面を拡大中です。") : ReadyStatus());
				valid = true;
			}
		} else if (op == "edit" && json.HasMember("value")) {
			const auto result = ApplyUiEdit(string("field"), json["value"]);
			valid = result == UiEditResult::Saved;
			settingsWriteFailed = result == UiEditResult::WriteFailed;
		} else if (op == "action") {
			const auto action = string("value");
			if (action == "start") {
				const auto mode = json.FindMember("windowed");
				if (mode == json.MemberEnd() || mode->value.IsNull()) valid = ArmForegroundCountdown();
				else if (mode->value.IsBool()) valid = ArmForegroundCountdown(mode->value.GetBool());
			}
			for (const auto& [name, command] : std::array{
				std::pair("stop", StopId), std::pair("compare", ComparisonId) }) {
				if (action != name) continue;
				SendMessageW(panel, WM_COMMAND, MAKEWPARAM(command, BN_CLICKED), 0);
				valid = true;
				break;
			}
		}
	}

	if (valid && (op == "connect" || op == "status" || op == "language")) {
		const bool dark = json.HasMember("dark") && json["dark"].IsBool() ? json["dark"].GetBool() : controls.darkPlayerTheme;
		if (dark != controls.darkPlayerTheme || op == "language") {
			controls.darkPlayerTheme = dark;
			runtime->SetPlayerAppearance({ Vn::ResolvedUiLanguage(), dark });
		}
	}
	rapidjson::StringBuffer buffer;
	UiWriter writer(buffer);
	writer.StartObject();
	writer.Key("ok"); writer.Bool(valid);
	if (settingsWriteFailed) {
		writer.Key("settingsWriteFailed"); writer.Bool(true);
	}
	WriteUiState(writer, op != "status");
	writer.EndObject();
	return { buffer.GetString(), buffer.GetSize() };
}

void HandlePlaybackFailure(HWND hwnd, uint64_t ticket, ScalingError error) {
	using Action = Vn::PlaybackSession::Action;
	const auto& current = *controls.attempt;
	const HWND source = current.source;
	const bool starting = controls.playback.Starting();
	const bool attachedStart = starting && controls.attachment && controls.attachment->process;
	const bool detachedStart = starting && controls.detachedTarget && controls.detachedTarget->source == source;
	const bool canRetry = starting && current.feedback->MatchesSource(source) && IsSource(source);
	const bool foreground = GetForegroundWindow() == source;
	const bool changeAdapter = canRetry && foreground && (error == ScalingError::ScalingFailedGeneral ||
		error == ScalingError::CaptureFailed || error == ScalingError::CreateFenceFailed);
	const bool changeCapture = canRetry && error == ScalingError::CaptureFailed && !Win32Helper::IsAppSilo() &&
		!scRgbMapping && !captureSecondaryWindows && current.profile.capture == Vn::Capture::Automatic &&
		(detachedOutput || current.profile.alignedInput || foreground);

	const auto next = controls.playback.Failed(ticket, changeAdapter, changeCapture);
	if (next == Action::Ignore) return;
	if (next == Action::RetryOnDisplay || next == Action::RetryWithGdi) {
		auto profile = current.profile;
		if (next == Action::RetryWithGdi) {
			profile.capture = Vn::Capture::Gdi;
			Logger::Get().Info("Graphics Capture failed. Trying GDI once for the same window");
		} else {
			Logger::Get().Info("Retrying the same game with the display adapter after an automatic GPU selection");
		}
		if (StartAttemptFor(source, profile, true, current.windowedOverride, next)) {
			if (next == Action::RetryWithGdi) {
				SetStatus(UiText(L"Trying another way to read the game image…",
					L"正在换一种方式读取游戏画面…",
					L"正在改用其他方式擷取遊戲畫面…",
					L"別の方法でゲーム画面を取得しています…"));
			}
			return;
		}
	}

	if (controls.detachedTarget && controls.detachedTarget->interactive && controls.detachedTarget->source == source) {
		EndInteractivePublication(ErrorText(error));
		return;
	}
	if (detachedStart || (attachedStart && SourcePid(source) == GetProcessId(controls.attachment->process.get()))) {
		ClosePanelWithCode(hwnd, 6);
		return;
	}
	controls.RetirePlayback();
	SetStatus(ErrorText(error));
}

void RefreshPlayback(HWND hwnd) {
	if (!controls.attempt || !controls.playback.Active()) return;
	const auto ticket = controls.playback.Ticket();
	auto& current = *controls.attempt;
	const HWND source = current.source;
	if (controls.automaticPlay && controls.playback.Starting() && !controls.detachedTarget && !controls.attachment &&
		!current.feedback->MatchesSource(source)) {
		StopScaling();
		SetStatus(UiText(L"The game has closed. Upscaling stopped.",
			L"游戏已关闭，放大已停止。",
			L"遊戲已關閉，放大已停止。",
			L"ゲームが閉じたため、拡大を終了しました。"));
		return;
	}
	const auto view = current.feedback->Read();
	// A failure can follow the first frame before the UI processes either
	// wake-up. Once presented, the player must never silently restart.
	const bool activated = view.presented && controls.playback.Starting() && controls.playback.Presented(ticket);
	if (view.failure != ScalingError::NoError) {
		HandlePlaybackFailure(hwnd, ticket, view.failure);
		return;
	}
	if (view.finished && runtime->State() == ScalingState::Idle) {
		if (controls.detachedTarget && controls.detachedTarget->interactive) {
			EndInteractivePublication(UiText(L"Background publishing stopped.",
				L"后台发布已停止。",
				L"背景傳送已停止。",
				L"バックグラウンド出力を停止しました。"));
		} else {
			controls.RetirePlayback();
			SetStatus(UiText(L"Scaling stopped.", L"放大已停止。", L"放大已停止。", L"拡大を終了しました。"));
		}
		return;
	}

	const HWND output = view.output;
	if (controls.playback.Starting() && output && !current.reportedBlackOpening &&
		GetPropW(output, L"VN.WaitingForPicture") == source) {
		current.reportedBlackOpening = true;
		SetStatus(UiText(L"Waiting for the game picture. You can keep playing in the original window.",
			L"等待游戏画面。你可以继续在原窗口操作。",
			L"正在等待遊戲畫面顯示。你可以繼續在原視窗操作。",
			L"ゲーム画面を待っています。元のウィンドウで操作を続けられます。"));
		return;
	}
	if (activated) {
		if (detachedOutput) {
			SetStatus(controls.detachedTarget && controls.detachedTarget->interactive
				? UiText(L"Background video is available. Select its .vns file in OBS.",
					L"后台画面已就绪。请在 OBS 中选择对应的 .vns 文件。",
					L"背景畫面已就緒。請在 OBS 選取對應的 .vns 檔案。",
					L"バックグラウンド映像を出力中です。OBS で対応する .vns ファイルを選んでください。")
				: UiText(L"Publishing frames to the external receiver.",
					L"正在向外部接收端发布画面。",
					L"正在將畫面傳送到外部接收端。",
					L"外部の受信先に映像を転送しています。"));
			return;
		}
		controls.lastView = VnPlayerView::None;
		SetStatus(UiText(L"Scaling is active.", L"正在放大游戏画面。", L"正在放大遊戲畫面。", L"ゲーム画面を拡大中です。"));
	}
	if (output && controls.playback.Playing() && controls.uiSession && !view.finished &&
		SourcePid(output) == GetCurrentProcessId() && GetPropW(output, L"Magpie.SrcHWND") == source)
		UpdatePlayerViewStatus(output);
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
	switch (message) {
	case WM_CREATE:
		MakeControls(hwnd);
		controls.mountedDrives = GetLogicalDrives();
		controls.nextVolumeTopologyCheck = Clock::now() + VolumeTopologyInterval;
		SetTimer(hwnd, StatusTimerId, 250, nullptr);
		return 0;
	case WM_DPICHANGED: {
		const RECT& rect = *reinterpret_cast<const RECT*>(lParam);
		SetWindowPos(hwnd, nullptr, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
			SWP_NOACTIVATE | SWP_NOZORDER);
		AdjustControlDpi(hwnd);
		return 0;
	}
	case WM_SIZE:
		if (wParam != SIZE_MINIMIZED) {
			controls.layout.Arrange(hwnd);
		}
		break;
	case WM_GETMINMAXINFO: {
		const UINT dpi = GetDpiForWindow(hwnd);
		if (dpi) {
			auto& info = *reinterpret_cast<MINMAXINFO*>(lParam);
			info.ptMinTrackSize = { MulDiv(360, dpi, USER_DEFAULT_SCREEN_DPI), MulDiv(270, dpi, USER_DEFAULT_SCREEN_DPI) };
		}
		break;
	}
	case WM_HSCROLL:
	case WM_VSCROLL:
		if (!lParam && controls.layout.Scroll(hwnd, message == WM_VSCROLL ? SB_VERT : SB_HORZ, LOWORD(wParam))) {
			return 0;
		}
		break;
	case WM_MOUSEWHEEL:
	case WM_MOUSEHWHEEL: {
		const bool vertical = message == WM_MOUSEWHEEL;
		const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
		if (controls.layout.Wheel(hwnd, vertical ? SB_VERT : SB_HORZ, vertical ? -delta : delta)) {
			return 0;
		}
		break;
	}
	case DM_GETDEFID:
		return MAKELRESULT(StartId, DC_HASDEFID);
	case WM_NEXTDLGCTL: {
		const HWND next = LOWORD(lParam) ? reinterpret_cast<HWND>(wParam) : GetNextDlgTabItem(hwnd, GetFocus(), BOOL(wParam));
		if (next && GetParent(next) == hwnd && IsWindowEnabled(next)) {
			SetFocus(next);
			controls.layout.Reveal(hwnd, next);
		}
		return 0;
	}
	case WM_DISPLAYCHANGE: {
		const LRESULT selected = SendMessageW(controls.display, CB_GETCURSEL, 0, 0);
		const auto display = selected >= 0 && size_t(selected) < controls.displays.size()
			? controls.displays[size_t(selected)] : Vn::OutputDisplay{};
		LoadDisplays(display.device, display.target);
		++controls.uiRevision;
		NotifyUiRuntimeChanged();
		break;
	}
	case WM_DEVICECHANGE:
		if (wParam == DBT_DEVICEARRIVAL || wParam == DBT_DEVICEREMOVECOMPLETE ||
			wParam == DBT_DEVNODES_CHANGED || wParam == DBT_CONFIGCHANGED) {
			if (!CheckPlayerVolumes(hwnd)) return 0;
		}
		break;
	case UiRequestMessage:
		if (controls.uiSession) {
			try {
				if (controls.uiSession->Dispatch(hwnd, HandleUiRequest)) return 0;
			} catch (const std::exception&) {
				Logger::Get().Warn("WinUI session closed while handling a request");
			}
			DestroyWindow(hwnd);
		}
		return 0;
	case WM_TIMER:
		if (wParam == StatusTimerId) {
			const auto now = Clock::now();
			// A volume mounted beneath a folder can leave the drive-letter mask unchanged.
			if ((GetLogicalDrives() != controls.mountedDrives || now >= controls.nextVolumeTopologyCheck) &&
				!CheckPlayerVolumes(hwnd)) return 0;
			if (controls.foregroundCountdown && now >= controls.foregroundCountdown->deadline) {
				const auto windowed = controls.foregroundCountdown->windowed;
				controls.foregroundCountdown.reset();
				StartForegroundGame(windowed);
				return 0;
			}
			if (controls.detachedTarget && !PollDetachedTarget(hwnd)) {
				return 0;
			}
			if (controls.attachment && !PollAttachment(hwnd)) {
				return 0;
			}
			RefreshPlayback(hwnd);
			return 0;
		}
		break;
	case WM_COMMAND:
		switch (LOWORD(wParam)) {
		case RefreshId:
			if (controls.uiSession) return 0;
			RefreshWindows();
			return 0;
		case RemoteInputCheckId: {
			const auto executable = Win32Helper::GetExePath();
			std::wstring command = fmt::format(L"\"{}\" --remote-input-check --language {}", executable.native(),
				Vn::CurrentUiLanguageName());
			STARTUPINFOW startup{ .cb = sizeof(STARTUPINFOW) };
			PROCESS_INFORMATION process{};
			const bool launched = CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE, 0,
				nullptr, nullptr, &startup, &process);
			if (launched) {
				CloseHandle(process.hProcess);
				CloseHandle(process.hThread);
			}
			SetStatus(launched
				? UiText(L"Use the remote device to click the targets in the mouse test.",
					L"请从远程端点击检查窗口里的目标。",
					L"請在遠端裝置上點選測試視窗中的目標。",
					L"リモート端末から、テストウィンドウの目標をクリックしてください。")
				: UiText(L"Could not open the remote mouse check.",
					L"无法打开远程鼠标检查。",
					L"無法開啟遠端滑鼠測試。",
					L"リモートマウスのテストを開けませんでした。"));
			return 0;
		}
		case GameWindowId:
			if (HIWORD(wParam) == CBN_SELCHANGE) {
				LoadSelectedProfile();
			}
			return 0;
		case InputModeId:
			if (HIWORD(wParam) == CBN_SELCHANGE) {
				UpdateInputControls();
				if (AlignedSelected() || runtime->State() == ScalingState::Idle) SetStatus(ReadyStatus());
			}
			return 0;
		case EffectId:
			if (HIWORD(wParam) == CBN_SELCHANGE) {
				UpdateEffectControls();
			}
			return 0;
		case ChildViewportId:
			if (HIWORD(wParam) == CBN_SELCHANGE) {
				UpdateCropControls();
			}
			return 0;
		case RefreshViewportsId: {
			const auto* source = SelectedWindow();
			LoadViewports(source ? source->handle : nullptr, SelectedViewport());
			return 0;
		}
		case PickRegionId:
			RequestRegionSnapshot(RegionPurpose::Dialogue);
			return 0;
		case CropSourceId:
			if (!SelectedViewport()) {
				RequestRegionSnapshot(RegionPurpose::CaptureCrop);
			}
			return 0;
		case ComparisonId:
			ToggleComparison();
			return 0;
		case ResetCropId:
			SetCaptureBounds(FullBounds);
			SetStatus(UiText(L"Crop cleared. Restart scaling to apply it.",
				L"已重置裁剪。重新开始放大即可应用。",
				L"已重設裁切。重新開始放大即可套用。",
				L"切り抜きをリセットしました。拡大をやり直すと反映されます。"));
			return 0;
		case SaveId: {
			const WindowChoice* target = SelectedWindow();
			const auto profile = ReadControls();
			if (!target || target->executable.empty() || SourcePid(target->handle) != target->process) {
				SetStatus(UiText(L"Open the game again to save its settings.",
					L"请重新打开游戏，再保存设置。",
					L"請重新開啟遊戲，再儲存設定。",
					L"ゲームを開き直してから設定を保存してください。"));
				return 0;
			}
			if (!profile) {
				SetStatus(UiText(L"Check the image area in game settings.",
					L"请检查游戏设置中的画面范围。",
					L"請檢查遊戲設定中的畫面範圍。",
					L"ゲーム設定で画面の範囲を確認してください。"));
				return 0;
			}
			const bool scopeRequested = Win32Helper::IsAppSilo() || SendMessageW(controls.windowProfileScope, BM_GETCHECK, 0, 0) == BST_CHECKED;
			const auto scope = target->identity.Scope();
			const bool hadScope = profiles.HasScoped(target->executable, scope);
			if (scopeRequested || hadScope) {
				const auto live = ReadWindowIdentity(target->handle);
				if (scope.title.empty()) {
					SetStatus(UiText(L"This window has no usable title. Its settings apply for this session.",
						L"游戏窗口缺少可识别的标题，本次仍可使用这些设置。",
						L"視窗沒有可用的標題。設定只會在本次使用時生效。",
						L"このウィンドウには利用できるタイトルがありません。設定は今回のみ適用されます。"));
					return 0;
				}
				if (live.Scope() != scope) {
					SetStatus(UiText(L"The game title changed. Start upscaling it again before saving.",
						L"游戏标题已变化。请重新开始放大，再保存设置。",
						L"遊戲標題已變更。請重新開始放大，再儲存設定。",
						L"ゲームのタイトルが変わりました。拡大をやり直してから設定を保存してください。"));
					return 0;
				}
			}
			bool saved;
			if (scopeRequested) {
				saved = profiles.Save(target->executable, *profile, scope);
			} else if (hadScope) {
				saved = profiles.SaveDefaultForWindow(target->executable, *profile, scope);
			} else {
				saved = profiles.Save(target->executable, *profile);
			}
			if (saved) {
				SetStatus(scopeRequested ? UiText(L"Saved for this window title.",
					L"已为当前窗口标题保存。",
					L"已為目前的視窗標題儲存設定。",
					L"現在のウィンドウタイトルに設定を保存しました。")
					: UiText(L"Saved for this game executable.",
						L"已为此游戏程序保存。",
						L"已為這款遊戲的執行檔儲存設定。",
						L"このゲームの実行ファイルに設定を保存しました。"));
			} else {
				SetStatus(UiText(L"Could not write the game's settings to app storage.",
					L"无法将这款游戏的设置写入应用存储。",
					L"無法將這款遊戲的設定寫入應用程式儲存空間。",
					L"ゲームの設定をアプリの保存領域に書き込めませんでした。"));
			}
			return 0;
		}
		case StartId: {
			if (controls.uiSession) {
				ArmForegroundCountdown();
				return 0;
			}
			const WindowChoice* target = SelectedWindow();
			if (!target) {
				SetStatus(UiText(L"Select a game window.", L"请选择游戏窗口。", L"請選取遊戲視窗。", L"ゲームウィンドウを選んでください。"));
				return 0;
			}
			DWORD process = 0;
			GetWindowThreadProcessId(target->handle, &process);
			if (process == target->process) {
				BeginScaling(target->handle, std::nullopt);
			} else {
				SetStatus(UiText(L"That window was closed. Refresh the list.",
					L"该窗口已关闭，请刷新列表。",
					L"該視窗已關閉，請重新整理清單。",
					L"このウィンドウは閉じています。一覧を更新してください。"));
			}
			return 0;
		}
		case StopId:
			StopScaling();
			return 0;
		case BackgroundPublicationId:
			StartInteractivePublication(hwnd);
			return 0;
		}
		break;
	case WM_HOTKEY:
		if (controls.detachedTarget || controls.choosingPublication) {
			return 0;
		}
		if (wParam == ComparisonHotkeyId) {
			ToggleComparison();
			return 0;
		}
		if (wParam == PickRegionHotkeyId) {
			RequestRegionSnapshot(RegionPurpose::Dialogue);
			return 0;
		}
		if (wParam == FullscreenHotkeyId || wParam == WindowedHotkeyId) ApplyScalingShortcut(wParam == WindowedHotkeyId);
		return 0;
	case SnapshotReadyMessage:
		HandleRegionSnapshot(hwnd);
		return 0;
	case PlaybackChangedMessage:
		if (controls.playback.Matches(wParam)) RefreshPlayback(hwnd);
		return 0;
	case ComparisonReadyMessage:
		if (UINT_PTR(lParam) == controls.comparisonTicket) {
			switch (ComparisonView(wParam)) {
			case ComparisonView::Bilinear:
				SetStatus(UiText(L"Showing bilinear. Press Alt+Shift+F8 to return to the preset.",
					L"正在显示双线性插值。按 Alt+Shift+F8 恢复所选预设。",
					L"目前顯示雙線性插值。按 Alt+Shift+F8 可切回所選畫質。",
					L"バイリニア補間で表示中です。Alt+Shift+F8 で選択した画質に戻ります。"));
				break;
			case ComparisonView::Enhanced:
				SetStatus(UiText(L"Showing the selected upscaling preset.",
					L"正在显示所选放大预设。",
					L"目前顯示所選的放大畫質。",
					L"選択した画質で表示中です。"));
				break;
			default:
				SetStatus(UiText(L"Comparison view is unavailable.", L"暂时无法切换对比画面。", L"目前無法切換畫質比較。", L"画質の比較を切り替えられません。"));
				break;
			}
		}
		return 0;
	case WM_DESTROY: {
		controls.RetirePlayback();
		std::lock_guard lock(snapshotMutex);
		controlWindow.store(nullptr);
		pendingSnapshot.reset();
		KillTimer(hwnd, StatusTimerId);
		if (controls.uiSession) controls.uiSession->Stop();
		PostQuitMessage(controls.exitCode);
		return 0;
	}
	}
	return DefWindowProcW(hwnd, message, wParam, lParam);
}

int RunPanel(HINSTANCE instance, int show, const LaunchOptions& options) {
	WNDCLASSW cls = {};
	cls.lpfnWndProc = WindowProc;
	cls.hInstance = instance;
	cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	cls.hbrBackground = HBRUSH(COLOR_WINDOW + 1);
	cls.lpszClassName = WindowClass;
	if (!RegisterClassW(&cls)) {
		return 1;
	}

	const UINT dpi = GetDpiForSystem();
	const DWORD style = WS_OVERLAPPEDWINDOW | WS_HSCROLL | WS_VSCROLL | WS_CLIPCHILDREN;
	RECT rect = { 0, 0, MulDiv(PanelContent.cx, dpi, USER_DEFAULT_SCREEN_DPI),
		MulDiv(PanelContent.cy, dpi, USER_DEFAULT_SCREEN_DPI) };
	AdjustWindowRectExForDpi(&rect, style, FALSE, 0, dpi);
	POINT origin{ CW_USEDEFAULT, CW_USEDEFAULT };
	SIZE bounds{
		rect.right - rect.left + GetSystemMetricsForDpi(SM_CXVSCROLL, dpi),
		rect.bottom - rect.top + GetSystemMetricsForDpi(SM_CYHSCROLL, dpi)
	};
	const HWND foreground = options.source ? options.source : GetForegroundWindow();
	MONITORINFO monitor{ .cbSize = sizeof(monitor) };
	if (GetMonitorInfoW(MonitorFromWindow(foreground, MONITOR_DEFAULTTOPRIMARY), &monitor)) {
		const auto& area = monitor.rcWork;
		bounds.cx = std::min(bounds.cx, area.right - area.left);
		bounds.cy = std::min(bounds.cy, area.bottom - area.top);
		origin = { area.left + (area.right - area.left - bounds.cx) / 2,
			area.top + (area.bottom - area.top - bounds.cy) / 2 };
	}
	HWND panel = CreateWindowW(WindowClass, UiText(L"Illusory Body Settings",
		L"Illusory Body 设置",
		L"Illusory Body 設定",
		L"Illusory Body 設定"), style,
		origin.x, origin.y, bounds.cx, bounds.cy,
		nullptr, nullptr, instance, nullptr);
	if (!panel) {
		return 1;
	}

	controlWindow.store(panel);
	if (controls.uiSession && !controls.uiSession->Start(panel, UiRequestMessage)) {
		DestroyWindow(panel);
		return 1;
	}
	const bool fixedDetached = options.detachedOutput && options.source;
	if (!fixedDetached && !Win32Helper::IsAppSilo()) {
		constexpr UINT modifiers = MOD_ALT | MOD_SHIFT | MOD_NOREPEAT;
		const auto registerShortcut = [panel](int id, UINT preferred, UINT alternate) {
			if (RegisterHotKey(panel, id, modifiers, preferred)) return preferred;
			if (GetLastError() == ERROR_HOTKEY_ALREADY_REGISTERED && RegisterHotKey(panel, id, modifiers, alternate)) {
				Logger::Get().Info(fmt::format("Alt+Shift+F{} already has an owner; registered F{}", preferred-VK_F1+1, alternate-VK_F1+1));
				return alternate;
			}
			Logger::Get().Win32Error("Could not register a game scaling shortcut");
			return 0u;
		};
		controls.fullscreenShortcutKey = registerShortcut(FullscreenHotkeyId, VK_F9, VK_F6);
		controls.windowedShortcutKey = registerShortcut(WindowedHotkeyId, VK_F10, VK_F7);
		const UINT_PTR shortcuts = MAKELONG(controls.windowedShortcutKey, controls.fullscreenShortcutKey);
		if (shortcuts) SetPropW(panel, L"VN.RegisteredShortcuts", reinterpret_cast<HANDLE>(shortcuts));
		const bool pickDialogue = controls.automaticPlay || RegisterHotKey(panel, PickRegionHotkeyId, modifiers, VK_F11) != FALSE;
		controls.comparisonShortcut = RegisterHotKey(panel, ComparisonHotkeyId, modifiers, VK_F8) != FALSE;
		if (!controls.uiSession && (!controls.fullscreenShortcutKey || !controls.windowedShortcutKey || !pickDialogue || !controls.comparisonShortcut)) {
			SetStatus(UiText(L"Use Start on the home page. Some global shortcuts are unavailable.",
				L"请在主页点击「开始放大」。部分快捷键不可用。",
				L"請在首頁按一下「開始放大」。部分快速鍵目前無法使用。",
				L"ホームで「拡大を開始」を押してください。一部のショートカットは使えません。"));
		}
	}
	if (!options.hidden) {
		ShowWindow(panel, show);
	}

	if (options.source) {
		if (!IsSource(options.source)) {
			Logger::Get().Error("The command-line source must be a visible, restored window");
			DestroyWindow(panel);
			return 2;
		}
		const auto profile = options.ApplyTo(FindWindowProfile(options.source, Win32Helper::GetWindowExePath(options.source)));
		if (!options.detachedOutput && !profile.alignedInput && GetForegroundWindow() != options.source) {
			Logger::Get().Error("Pointer-mapped scaling needs the command-line source in the foreground");
			DestroyWindow(panel);
			return 2;
		}
		if (fixedDetached) {
			const DWORD pid = SourcePid(options.source);
			wil::unique_process_handle owner(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
			if (!owner || SourcePid(options.source) != pid || WaitForSingleObject(owner.get(), 0) != WAIT_TIMEOUT) {
				Logger::Get().Error("Could not bind the exact detached source process");
				DestroyWindow(panel);
				return 6;
			}
			controls.detachedTarget.emplace(DetachedTarget{
				options.source, pid, std::move(owner), Clock::now() + std::chrono::seconds(30)
			});
		}
		if (!StartAttemptFor(options.source, profile, false)) {
			Logger::Get().Error("Could not start the scaling worker");
			DestroyWindow(panel);
			return 3;
		}
	}
	if (!options.attachPath.empty()) {
		controls.attachment.emplace(Attachment{
			.launch = options, .deadline = Clock::now() + std::chrono::seconds(options.attachWait)
		});
		Logger::Get().Info(options.CanAttachInBackground() ? "Waiting for an eligible window of the requested game"
			: "Waiting for the requested game's foreground window");
	}

	MSG msg;
	BOOL result;
	while ((result = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
		const HWND previousFocus = GetFocus();
		if (msg.message == WM_HOTKEY || !IsDialogMessageW(panel, &msg)) {
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		} else if (const HWND focus = GetFocus(); focus != previousFocus) {
			controls.layout.Reveal(panel, focus);
		}
	}
	if (!fixedDetached) {
		UnregisterHotKey(panel, FullscreenHotkeyId);
		UnregisterHotKey(panel, WindowedHotkeyId);
		UnregisterHotKey(panel, PickRegionHotkeyId);
		UnregisterHotKey(panel, ComparisonHotkeyId);
	}
	return result == -1 ? 1 : int(msg.wParam);
}

bool OpenMainUi(const std::filesystem::path& root) {
	const auto executable = root / L"ui" / L"VnUpscaler.WinUI.exe";
	std::error_code error;
	if (!std::filesystem::is_regular_file(executable, error)) return false;
	struct AppWindowSearch { const std::filesystem::path& executable; HWND found = nullptr; } match{ executable };
	EnumWindows([](HWND window, LPARAM context) -> BOOL {
		auto& search = *reinterpret_cast<AppWindowSearch*>(context);
		if (IsWindowVisible(window) && ReadControlText(window) == L"Illusory Body") {
			const auto path = Win32Helper::GetWindowExePath(window);
			if (CompareStringOrdinal(path.c_str(), -1, search.executable.c_str(), -1, TRUE) == CSTR_EQUAL) {
				search.found = window;
				return FALSE;
			}
		}
		return TRUE;
	}, LPARAM(&match));
	if (match.found) {
		if (IsIconic(match.found)) ShowWindowAsync(match.found, SW_RESTORE);
		SetForegroundWindow(match.found);
		return true;
	}
	STARTUPINFOW startup{ .cb = sizeof(STARTUPINFOW) };
	PROCESS_INFORMATION child{};
	std::wstring command = fmt::format(L"\"{}\"", executable.native());
	if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE, 0,
		nullptr, root.c_str(), &startup, &child)) return false;
	wil::unique_handle process(child.hProcess), thread(child.hThread);
	DWORD result = 0;
	return WaitForSingleObject(process.get(), 1500) != WAIT_OBJECT_0 ||
		(GetExitCodeProcess(process.get(), &result) && result == 0);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR arguments, int show) {
	if (!Vn::IsIsolatedPlayer()) {
		if (!*arguments) return Magpie::RunVnPointerSupervisor();
		if (std::wstring_view(arguments).starts_with(L"--restore-source-appearance "))
			return Magpie::RunVnSourceAppearanceRestore(arguments);
		return Magpie::RunVnDesktopCursorRefresh(arguments);
	}
	if (!Vn::SupportsWin32Isolation()) return ERROR_OLD_WIN_VERSION;
	const DWORD volumeStatus = Vn::PlayerVolumes::CheckInstalled(Win32Helper::GetExePath().parent_path());
	if (volumeStatus || std::wstring_view(arguments) == L"--verify-file-environment") return int(volumeStatus);
	// Request per-device pointer messages before this process creates any HWND.
	EnableMouseInPointer(TRUE);
	const HRESULT apartment = RoInitialize(RO_INIT_SINGLETHREADED);
	if (FAILED(apartment)) return int(apartment);
	const auto uninitialize = wil::scope_exit([] { RoUninitialize(); });
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	const auto options = ParseLaunchOptions();
	if (!options) {
		OutputDebugStringW(L"Illusory Body: Invalid command line. See docs/VN-Upscaler.md.\n");
		return 2;
	}
	Vn::CurrentUiLanguage = options->language;
	if (!options->uiClientPid) return ERROR_NOT_SUPPORTED;
	Magpie::SetVnPointerRelayClient(options->uiClientPid);
	if (options->remoteInputCheck) {
		return Vn::RunRemoteInputCheck(instance, show);
	}
	if (!options->gpuInventory.empty()) {
		return SUCCEEDED(WriteGpuInventory(options->gpuInventory)) ? 0 : 4;
	}
	const auto root = Win32Helper::GetExePath().parent_path();
	if (options->openMainUi && OpenMainUi(root)) return 0;
	try {
		const auto data = winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path();
		if (data.empty() || !SetCurrentDirectoryW(data.c_str())) return 1;
	} catch (const winrt::hresult_error&) {
		return 1;
	}
	if (options->uiClientPid) {
		controls.uiSession = Vn::UiSession::Open();
		if (!controls.uiSession) return 2;
		controls.uiClientPid = options->uiClientPid;
	}
	controls.automaticPlay = options->uiClientPid || options->openMainUi;

	CreateDirectoryW(L"logs", nullptr);
	if (!Logger::Get().Initialize(spdlog::level::info, L"logs\\vn-upscaler.log", 500000, 1)) return 1;
	const auto closeLogger = wil::scope_exit([] {
		Logger::Get().Flush();
		spdlog::shutdown();
	});
	if (auto log = spdlog::get(".")) {
		log->flush_on(spdlog::level::info);
	}

	measure = options->measure;
	detachedOutput = options->detachedOutput;
	scRgbMapping = options->scRgbMapping;
	bitmapGridPhase = options->bitmapGridPhase;
	requiredGraphicsAdapter = options->requiredGraphicsAdapter;
	captureSecondaryWindows = options->captureSecondaryWindows;
	wil::unique_handle singleInstance(CreateMutexW(nullptr, FALSE, L"Local\\VN_Upscaler_NativeHost_3B8419C2"));
	if (!singleInstance || GetLastError() == ERROR_ALREADY_EXISTS) {
		Logger::Get().Warn("The native host is already running");
		return 3;
	}
	if (!options->textureManifest.empty()) {
		textureManifest = std::make_shared<VnSharedTextureManifest>();
		const HRESULT result = textureManifest->Create(options->textureManifest.c_str());
		if (FAILED(result)) {
			Logger::Get().ComError("Could not reserve a new external texture manifest", result);
			textureManifest.reset();
			return 4;
		}
	}
	if (!options->viewportManifest.empty()) {
		viewportManifest = std::make_shared<VnSharedViewportManifest>();
		const HRESULT result = viewportManifest->Create(options->viewportManifest.c_str());
		if (FAILED(result)) {
			Logger::Get().ComError("Could not reserve a new external viewport manifest", result);
			viewportManifest.reset();
			textureManifest.reset();
			return 4;
		}
	}

	LocalizationService::Get().InitializeWithoutPackage();
	if (!profiles.Load()) {
		Logger::Get().Warn("Could not read config/vn-profiles.json; saved profiles are disabled for this run");
	}
	runtime = std::make_unique<ScalingRuntime>();
	const int result = RunPanel(instance, show, *options);
	runtime.reset();
	viewportManifest.reset();
	textureManifest.reset();
	return result;
}
