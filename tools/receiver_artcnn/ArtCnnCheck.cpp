// SPDX-License-Identifier: GPL-3.0-only
// Headless Vulkan proof using the pinned Moonlight libplacebo ABI.
#include <Windows.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/renderer.h>
#include <libplacebo/vulkan.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

static_assert(PL_API_VER == 387);
namespace fs = std::filesystem;

void Require(bool condition, const char* message) {
	if (!condition) {
		throw std::runtime_error(message);
	}
}

fs::path LoadedPath(HMODULE module) {
	std::wstring path(32768, L'\0');
	const DWORD length = GetModuleFileNameW(module, path.data(), DWORD(path.size()));
	Require(length && length < path.size(), "get module path");
	path.resize(length);
	return fs::path(path);
}

void RequireLocalPlacebo() {
	HMODULE module = GetModuleHandleW(L"libplacebo-387.dll");
	Require(module, "find the imported API-387 module");
	const fs::path sibling = LoadedPath(nullptr).parent_path() / L"libplacebo-387.dll";
	const fs::path loaded = LoadedPath(module);
	Require(CompareStringOrdinal(loaded.c_str(), -1, sibling.c_str(), -1, TRUE) == CSTR_EQUAL,
			"loaded libplacebo DLL is not the pinned sibling");
}

struct Size {
	int width;
	int height;
};

struct Session {
	HMODULE loader = nullptr;
	pl_log log = nullptr;
	pl_vulkan vk = nullptr;
	pl_renderer renderer = nullptr;
	const pl_hook* art = nullptr;
	std::vector<pl_tex> textures;
	VkPhysicalDeviceProperties device{};

	~Session() {
		if (renderer) {
			pl_renderer_destroy(&renderer);
		}
		if (art) {
			pl_mpv_user_shader_destroy(&art);
		}
		if (vk) {
			for (auto& texture : textures) {
				pl_tex_destroy(vk->gpu, &texture);
			}
			pl_vulkan_destroy(&vk);
		}
		pl_log_destroy(&log);
		if (loader) {
			FreeLibrary(loader);
		}
	}

	void Open(const char* deviceName) {
		pl_log_params logging{};
		logging.log_cb = pl_log_simple;
		logging.log_priv = stderr;
		logging.log_level = PL_LOG_WARN;
		log = pl_log_create(PL_API_VER, &logging);
		Require(log, "create libplacebo log");
		loader = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
		Require(loader, "load the system Vulkan loader");
		pl_vulkan_params params = pl_vulkan_default_params;
		params.get_proc_addr = std::bit_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader, "vkGetInstanceProcAddr"));
		Require(params.get_proc_addr, "get Vulkan instance dispatch");
		params.device_name = deviceName;
		vk = pl_vulkan_create(log, &params);
		Require(vk, "create headless hardware Vulkan device");
		const auto properties = std::bit_cast<PFN_vkGetPhysicalDeviceProperties>(
			params.get_proc_addr(vk->instance, "vkGetPhysicalDeviceProperties"));
		Require(properties, "get Vulkan adapter properties");
		properties(vk->phys_device, &device);
		renderer = pl_renderer_create(log, vk->gpu);
		Require(renderer, "create libplacebo renderer");
	}

	bool SupportsGraph(Size input, Size output) const {
		const auto& limits = vk->gpu->limits;
		const auto& glsl = vk->gpu->glsl;
		// The largest shared array has four 14x18 vec4 maps, allowing float32.
		return glsl.compute && glsl.max_group_threads >= 192 &&
			glsl.max_group_size[0] >= 12 && glsl.max_group_size[1] >= 16 &&
			glsl.max_shmem_size >= 4u * 14 * 18 * 16 &&
			uint64_t(input.width) * 2 <= limits.max_tex_2d_dim &&
			uint64_t(input.height) * 2 <= limits.max_tex_2d_dim &&
			uint32_t(output.width) <= limits.max_tex_2d_dim &&
			uint32_t(output.height) <= limits.max_tex_2d_dim;
	}

	pl_tex Create(const char* format, Size size, const void* initial, bool uploadable = false) {
		pl_tex_params params{};
		params.w = size.width;
		params.h = size.height;
		params.format = pl_find_named_fmt(vk->gpu, format);
		Require(params.format, "find required GPU texture format");
		params.sampleable = initial != nullptr;
		params.renderable = initial == nullptr;
		params.host_readable = initial == nullptr;
		params.host_writable = uploadable;
		params.blit_dst = initial == nullptr;
		params.initial_data = initial;
		const pl_tex result = pl_tex_create(vk->gpu, &params);
		Require(result, "allocate required GPU texture");
		textures.push_back(result);
		return result;
	}
};

pl_plane Plane(pl_tex texture, int components, int first) {
	pl_plane plane{};
	plane.texture = texture;
	plane.components = components;
	for (int i = 0; i < components; ++i) {
		plane.component_mapping[i] = first + i;
	}
	return plane;
}

Size ReadDimensions(std::istream& stream) {
	std::array<uint32_t, 2> dimensions{};
	stream.read(reinterpret_cast<char*>(dimensions.data()), sizeof(dimensions));
	const auto [width, height] = dimensions;
	Require(stream && width >= 32 && height >= 32 && width <= 4096 && height <= 4096 &&
		!(width % 2) && !(height % 2), "invalid NV12 dimensions");
	return { int(width), int(height) };
}

size_t Nv12Size(Size size) noexcept {
	return size_t(size.width) * size.height * 3 / 2;
}

struct InputFile {
	Size size{};
	std::vector<uint8_t> data;

	explicit InputFile(const fs::path& path) {
		std::ifstream f(path, std::ios::binary);
		size = ReadDimensions(f);
		data.resize(Nv12Size(size));
		f.read(reinterpret_cast<char*>(data.data()), data.size());
		Require(f && f.peek() == std::ifstream::traits_type::eof(), "invalid NV12 payload length");
	}
};

pl_frame Source(Session& session, Size size, const uint8_t* pixels, bool uploadable = false, bool fullChroma = false) {
	pl_frame source{};
	source.num_planes = fullChroma ? 3 : 2;
	source.planes[0] = Plane(session.Create("r8", size, pixels, uploadable), 1, 0);
	const size_t fullPlane = size_t(size.width) * size.height;
	if (fullChroma) {
		source.planes[1] = Plane(session.Create("r8", size, pixels + fullPlane, uploadable), 1, 1);
		source.planes[2] = Plane(session.Create("r8", size, pixels + fullPlane * 2, uploadable), 1, 2);
	} else {
		source.planes[1] = Plane(session.Create("rg8", { size.width / 2, size.height / 2 }, pixels + fullPlane, uploadable), 2, 1);
	}
	source.repr = pl_color_repr_hdtv;
	source.repr.levels = PL_COLOR_LEVELS_LIMITED;
	source.color = pl_color_space_bt709;
	source.crop = { 0, 0, float(size.width), float(size.height) };
	if (!fullChroma) {
		pl_frame_set_chroma_location(&source, PL_CHROMA_LEFT);
	}
	return source;
}

pl_render_params LanczosParameters() {
	pl_render_params parameters = pl_render_fast_params;
	parameters.upscaler = &pl_filter_lanczos;
	if (!parameters.plane_upscaler) {
		parameters.plane_upscaler = &pl_filter_bilinear;
	}
	parameters.antiringing_strength = 0.5f;
	return parameters;
}

bool AboveArtScaleGate(Size source, Size target) noexcept {
	return int64_t(target.width) * 10 > int64_t(source.width) * 13 &&
		int64_t(target.height) * 10 > int64_t(source.height) * 13;
}

struct PassInfo {
	int draws = 0;
	int artPasses = 0;
	int timedArtPasses = 0;
	uint64_t artTimeNs = 0;
	std::array<std::array<char, 160>, 32> descriptions{};
};

void OnPass(void* context, const pl_render_info* info) {
	auto& stats = *static_cast<PassInfo*>(context);
	const char* raw = info->pass->shader ? info->pass->shader->description : nullptr;
	const std::string_view name = raw ? raw : "";
	if (name.find("ArtCNN C4F16") != std::string_view::npos) {
		++stats.artPasses;
		stats.timedArtPasses += info->pass->num_samples > 0;
		stats.artTimeNs += info->pass->last;
	}
	if (stats.draws < int(stats.descriptions.size())) {
		auto& entry = stats.descriptions[size_t(stats.draws)];
		if (!name.empty()) {
			std::memcpy(entry.data(), name.data(), std::min(entry.size() - 1, name.size()));
		}
	}
	++stats.draws;
}

struct Result {
	std::vector<uint8_t> pixels;
	PassInfo stats;
};

void Draw(Session& session, const pl_frame& source, const pl_frame& target, pl_render_params params, PassInfo& stats) {
	params.info_callback = OnPass;
	params.info_priv = &stats;
	Require(pl_render_image(session.renderer, &source, &target, &params), "render frame");
	const auto errors = pl_renderer_get_errors(session.renderer);
	Require(!errors.errors && !errors.num_disabled_hooks, "libplacebo disabled a render stage or hook");
}

Result Render(Session& session, const pl_frame& source, const pl_frame& target, pl_render_params params, Size storage) {
	Result result;
	Draw(session, source, target, params, result.stats);
	result.pixels.resize(size_t(storage.width) * storage.height * 4);
	pl_tex_transfer_params transfer{};
	transfer.tex = target.planes[0].texture;
	transfer.ptr = result.pixels.data();
	transfer.row_pitch = size_t(storage.width) * 4;
	Require(pl_tex_download(session.vk->gpu, &transfer), "download Vulkan image");
	return result;
}

struct Timing {
	double completionMs;
	uint64_t artNs;
	int timedArtPasses;
};

std::vector<Timing> Time(Session& session, const pl_frame& source, const pl_frame& target,
						 const pl_render_params& parameters, unsigned samples) {
	std::vector<Timing> times;
	times.reserve(samples);
	for (unsigned i = 0; i < samples + 8; ++i) {
		PassInfo stats;
		const auto begin = std::chrono::steady_clock::now();
		Draw(session, source, target, parameters, stats);
		pl_gpu_finish(session.vk->gpu);
		const auto end = std::chrono::steady_clock::now();
		if (i >= 8) {
			const auto elapsed = std::chrono::duration<double, std::milli>(end - begin).count();
			times.push_back({ elapsed, stats.artTimeNs, stats.timedArtPasses });
		}
	}
	return times;
}

bool In(pl_rect2df rect, int x, int y) {
	return rect.x0 <= float(x) && float(x) < rect.x1 && rect.y0 <= float(y) && float(y) < rect.y1;
}

struct RegionCounts {
	int stockChanges = 0;
	int lanczosChanges = 0;
	int overlay = 0;
	int bars = 0;
};

RegionCounts VerifyRegions(const Result& stock, const Result& lanczos, const Result& art,
						   Size size, pl_rect2df video, pl_rect2df overlay) {
	RegionCounts counts;
	const uint8_t green[]{ 0, 255, 0, 255 };
	for (int y = 0; y < size.height; ++y) {
		for (int x = 0; x < size.width; ++x) {
			const size_t offset = (size_t(size.width) * y + x) * 4;
			const uint8_t* actual = art.pixels.data() + offset;
			const bool sameStock = std::memcmp(actual, stock.pixels.data() + offset, 4) == 0;
			const bool sameLanczos = std::memcmp(actual, lanczos.pixels.data() + offset, 4) == 0;
			if (In(overlay, x, y)) {
				Require(sameStock && sameLanczos && std::memcmp(actual, green, 4) == 0, "overlay changed");
				++counts.overlay;
			} else if (In(video, x, y)) {
				counts.stockChanges += !sameStock;
				counts.lanczosChanges += !sameLanczos;
			} else {
				Require(sameStock && sameLanczos && actual[0] == 0 && actual[1] == 0 && actual[2] == 0, "black bars changed");
				++counts.bars;
			}
		}
	}
	Require(counts.overlay && counts.bars, "insufficient overlay or bar coverage");
	return counts;
}

void Save(const fs::path& path, const Result& result) {
	std::ofstream f(path, std::ios::binary);
	f.write(reinterpret_cast<const char*>(result.pixels.data()), result.pixels.size());
	Require(bool(f), "write RGBA readback");
}

unsigned ParseDimension(const wchar_t* text) {
	size_t end = 0;
	const unsigned long value = std::stoul(text, &end);
	Require(text[end] == L'\0' && value >= 32 && value <= 8192, "invalid fitted dimension");
	return value;
}

std::string AsUtf8(const wchar_t* wide) {
	const int len = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, nullptr, 0, nullptr, nullptr);
	Require(len > 1, "convert Vulkan adapter name");
	std::string utf8(size_t(len), '\0');
	Require(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, utf8.data(), len, nullptr, nullptr) == len,
			"convert Vulkan adapter name");
	utf8.resize(size_t(len - 1));
	return utf8;
}

void PrintPasses(const Result& result) {
	std::cout << '[';
	const int end = std::min(result.stats.draws, int(result.stats.descriptions.size()));
	for (int i = 0; i < end; ++i) {
		if (i) {
			std::cout << ',';
		}
		std::cout << std::quoted(result.stats.descriptions[size_t(i)].data());
	}
	std::cout << ']';
}

void PrintTime(std::string_view method, const std::vector<Timing>& times) {
	std::cout << std::quoted(method) << ":[";
	for (size_t i = 0; i < times.size(); ++i) {
		if (i) {
			std::cout << ',';
		}
		const Timing& row = times[i];
		std::cout << '[' << row.completionMs << ',' << row.artNs << ',' << row.timedArtPasses << ']';
	}
	std::cout << ']';
}

bool VerifyRgbControl(Session& session, const InputFile& input, const pl_frame& target, Size storage,
					  const pl_render_params& lanczos, const pl_render_params& artParams) {
	const size_t count = size_t(input.size.width) * input.size.height;
	std::vector<uint8_t> pixels(count * 4);
	for (size_t i = 0; i < count; ++i) {
		pixels[i * 4] = input.data[i];
		pixels[i * 4 + 1] = uint8_t(input.data[i] / 2);
		pixels[i * 4 + 2] = uint8_t(255 - input.data[i]);
		pixels[i * 4 + 3] = 255;
	}
	pl_frame rgb{};
	rgb.num_planes = 1;
	rgb.planes[0] = Plane(session.Create("rgba8", input.size, pixels.data()), 4, 0);
	rgb.repr = pl_color_repr_rgb;
	rgb.color = pl_color_space_srgb;
	rgb.crop = { 0, 0, float(input.size.width), float(input.size.height) };
	const Result reference = Render(session, rgb, target, lanczos, storage);
	const Result art = Render(session, rgb, target, artParams, storage);
	return !art.stats.artPasses && art.pixels == reference.pixels;
}

void Run(const fs::path& shaderPath, const fs::path& sourcePath, const fs::path& out, Size fit, const char* adapter,
		 bool rgbControl, unsigned samples) {
	std::ifstream shaderFile(shaderPath, std::ios::binary);
	const std::string shader{ std::istreambuf_iterator<char>(shaderFile), std::istreambuf_iterator<char>() };
	Require(!shader.empty(), "read ArtCNN GLSL");
	const InputFile input(sourcePath);
	Session session;
	session.Open(adapter);
	const Size storage{ fit.width + 80, fit.height + 36 };
	Require(session.SupportsGraph(input.size, storage), "adapter cannot run the unmodified compute graph at this geometry");
	session.art = pl_mpv_user_shader_parse(session.vk->gpu, shader.data(), shader.size());
	Require(session.art && session.art->stages == PL_HOOK_LUMA_INPUT, "parse ArtCNN LUMA-only hook");

	const pl_frame source = Source(session, input.size, input.data.data());
	constexpr uint8_t green[]{ 0, 255, 0, 255 };
	const pl_rect2df videoRect{ 40, 18, float(fit.width + 40), float(fit.height + 18) };
	const pl_rect2df overlayRect{ 28, 26, 60, 38 };
	pl_overlay_part part{};
	part.src = { 0, 0, 1, 1 };
	part.dst = overlayRect;
	pl_overlay overlay{};
	overlay.tex = session.Create("rgba8", { 1, 1 }, green);
	overlay.coords = PL_OVERLAY_COORDS_DST_FRAME;
	overlay.repr = pl_color_repr_rgb;
	overlay.color = pl_color_space_srgb;
	overlay.parts = &part;
	overlay.num_parts = 1;

	pl_frame target{};
	target.num_planes = 1;
	target.planes[0] = Plane(session.Create("rgba8", storage, nullptr), 4, 0);
	target.repr = pl_color_repr_rgb;
	target.color = pl_color_space_srgb;
	target.crop = videoRect;
	target.overlays = &overlay;
	target.num_overlays = 1;

	const pl_render_params lanczos = LanczosParameters();
	pl_render_params artParams = lanczos;
	artParams.hooks = &session.art;
	artParams.num_hooks = 1;
	const Result stock = Render(session, source, target, pl_render_fast_params, storage);
	const Result standard = Render(session, source, target, lanczos, storage);
	const Result art = Render(session, source, target, artParams, storage);
	const bool aboveGate = AboveArtScaleGate(input.size, fit);
	const auto counts = VerifyRegions(stock, standard, art, storage, videoRect, overlayRect);
	if (art.stats.artPasses != (aboveGate ? 8 : 0)) {
		std::cerr << "ArtCNN pass count " << art.stats.artPasses << " at fit " << fit.width << 'x' << fit.height << '\n';
	}
	Require(aboveGate ? (art.stats.artPasses == 8 && counts.lanczosChanges > 0) :
		(art.stats.artPasses == 0 && counts.lanczosChanges == 0), "ArtCNN LUMA dispatch or scale gate disagrees");

	InputFile alternate = input;
	// The change must reach the visible video even on a resized canvas. The
	// synthetic receiver overlay covers part of the upper-left corner.
	for (int y = input.size.height / 2 - 5; y < input.size.height / 2 + 5; ++y) {
		for (int x = input.size.width / 2 - 6; x < input.size.width / 2 + 6; ++x) {
			auto& value = alternate.data[size_t(y) * input.size.width + x];
			value = value < 120 ? 220 : 24;
		}
	}
	const Result middle = Render(session, Source(session, alternate.size, alternate.data.data()), target, artParams, storage);
	const Result repeated = Render(session, source, target, artParams, storage);
	Require(middle.pixels != art.pixels, "alternate source did not change visible video");
	Require(repeated.pixels == art.pixels, "repeat after an alternate source did not restore the original output");
	if (rgbControl) {
		Require(VerifyRgbControl(session, input, target, storage, lanczos, artParams), "LUMA hook unexpectedly applied on RGB input");
	}

	std::vector<Timing> stockTime, lanczosTime, artTime;
	if (samples) {
		stockTime = Time(session, source, target, pl_render_fast_params, samples);
		lanczosTime = Time(session, source, target, lanczos, samples);
		artTime = Time(session, source, target, artParams, samples);
	}
	fs::create_directories(out);
	Save(out / "stock.rgba", stock);
	Save(out / "lanczos.rgba", standard);
	Save(out / "artcnn.rgba", art);
	const auto& gpu = *session.vk->gpu;
	std::cout << "{\"libplacebo_api\":" << PL_API_VER << ",\"gpu\":" << std::quoted(session.device.deviceName)
			  << ",\"vendor\":" << session.device.vendorID << ",\"device\":" << session.device.deviceID
			  << ",\"vulkan_api\":[" << VK_API_VERSION_MAJOR(session.vk->api_version) << ','
			  << VK_API_VERSION_MINOR(session.vk->api_version) << ',' << VK_API_VERSION_PATCH(session.vk->api_version) << ']'
			  << ",\"input\":[" << input.size.width << ',' << input.size.height << "],\"storage\":[" << storage.width << ','
			  << storage.height << "],\"video_rect\":[40,18," << fit.width + 40 << ',' << fit.height + 18
			  << "],\"overlay_rect\":[28,26,60,38],\"luma_passes\":" << art.stats.artPasses
			  << ",\"changed_vs_stock\":" << counts.stockChanges << ",\"changed_vs_lanczos\":" << counts.lanczosChanges
			  << ",\"unchanged_overlay\":" << counts.overlay << ",\"unchanged_bars\":" << counts.bars
			  << ",\"max_texture\":" << gpu.limits.max_tex_2d_dim << ",\"max_group_threads\":" << gpu.glsl.max_group_threads
			  << ",\"max_shmem\":" << gpu.glsl.max_shmem_size << ",\"same_repeat\":true,\"rgb_control\":"
			  << (rgbControl ? "true" : "null") << ",\"passes\":";
	PrintPasses(art);
	if (samples) {
		std::cout << ",\"timing\":{\"columns\":[\"submit_to_idle_ms\",\"recent_art_pass_ns\",\"timed_art_pass_count\"],";
		PrintTime("stock", stockTime);
		std::cout << ',';
		PrintTime("lanczos", lanczosTime);
		std::cout << ',';
		PrintTime("artcnn", artTime);
		std::cout << '}';
	}
	std::cout << "}\n";
}

void UploadPlane(Session& session, pl_tex texture, uint8_t* pixels, size_t stride) {
	pl_tex_transfer_params transfer{};
	transfer.tex = texture;
	transfer.ptr = pixels;
	transfer.row_pitch = stride;
	Require(pl_tex_upload(session.vk->gpu, &transfer), "upload the next decoded video plane");
}

void SaveSequenceFrame(std::ostream& output, const Result& frame, std::vector<uint8_t>& pixels, bool rgb24) {
	if (rgb24) {
		for (size_t i = 0; i < pixels.size() / 3; ++i) {
			std::memcpy(pixels.data() + i * 3, frame.pixels.data() + i * 4, 3);
		}
	} else {
		for (size_t i = 0; i < pixels.size(); ++i) {
			const auto* rgb = frame.pixels.data() + i * 4;
			pixels[i] = uint8_t((54 * rgb[0] + 183 * rgb[1] + 19 * rgb[2] + 128) >> 8);
		}
	}
	output.write(reinterpret_cast<const char*>(pixels.data()), pixels.size());
	Require(bool(output), "write the receiver sequence");
}

void RunSequence(const fs::path& shaderPath, const fs::path& sourcePath, const fs::path& out, Size size,
	const char* adapter, bool fullChroma, bool rgb24) {
	std::ifstream stream(sourcePath, std::ios::binary);
	const Size input = ReadDimensions(stream);
	const size_t fullPlane = size_t(input.width) * input.height;
	const size_t frameBytes = fullChroma ? fullPlane * 3 : Nv12Size(input);
	const uintmax_t payload = fs::file_size(sourcePath) - 2 * sizeof(uint32_t);
	Require(payload % frameBytes == 0 && payload / frameBytes >= 2 && payload / frameBytes <= 240,
		"a packed video sequence requires 2-240 complete frames");
	const size_t frameCount = size_t(payload / frameBytes);
	const bool useArt = AboveArtScaleGate(input, size) && uint64_t(input.width) * input.height <= 921600;
	std::ifstream shaderFile(shaderPath, std::ios::binary);
	const std::string shader{ std::istreambuf_iterator<char>(shaderFile), std::istreambuf_iterator<char>() };
	Require(!shader.empty(), "read ArtCNN GLSL");
	Session session;
	session.Open(adapter);
	Require(!useArt || session.SupportsGraph(input, size), "adapter cannot run ArtCNN at this sequence geometry");
	if (useArt) {
		session.art = pl_mpv_user_shader_parse(session.vk->gpu, shader.data(), shader.size());
		Require(session.art && session.art->stages == PL_HOOK_LUMA_INPUT, "parse ArtCNN LUMA-only hook");
	}
	const auto lanczos = LanczosParameters();
	auto art = lanczos;
	if (session.art) {
		art.hooks = &session.art;
		art.num_hooks = 1;
	}
	pl_frame target{};
	target.num_planes = 1;
	target.planes[0] = Plane(session.Create("rgba8", size, nullptr), 4, 0);
	target.repr = pl_color_repr_rgb;
	target.color = pl_color_space_srgb;
	target.crop = { 0, 0, float(size.width), float(size.height) };

	Require(fs::create_directory(out), "sequence output must be a fresh directory");
	std::ofstream plainFile(out / (rgb24 ? "lanczos.rgb" : "lanczos.y"), std::ios::binary);
	std::ofstream artFile(out / (rgb24 ? "artcnn.rgb" : "artcnn.y"), std::ios::binary);
	Require(plainFile && artFile, "create both receiver sequence outputs");
	std::vector<uint8_t> bytes(frameBytes);
	std::vector<uint8_t> outputPixels(size_t(size.width) * size.height * (rgb24 ? 3 : 1));
	pl_frame source{};
	for (size_t frame = 0; frame < frameCount; ++frame) {
		stream.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
		Require(bool(stream), "read the complete next packed video frame");
		if (!frame) {
			source = Source(session, input, bytes.data(), true, fullChroma);
		} else {
			for (int plane = 0; plane < source.num_planes; ++plane) {
				UploadPlane(session, source.planes[plane].texture, bytes.data() + fullPlane * plane, input.width);
			}
		}
		const Result plain = Render(session, source, target, lanczos, size);
		SaveSequenceFrame(plainFile, plain, outputPixels, rgb24);
		if (useArt) {
			const Result enhanced = Render(session, source, target, art, size);
			Require(enhanced.stats.artPasses == 8, "unexpected ArtCNN sequence pass count");
			SaveSequenceFrame(artFile, enhanced, outputPixels, rgb24);
		} else {
			SaveSequenceFrame(artFile, plain, outputPixels, rgb24);
		}
	}
	plainFile.close();
	artFile.close();
	Require(plainFile && artFile, "close the receiver sequence outputs");
	std::cout << "{\"gpu\":" << std::quoted(session.device.deviceName) << ",\"input\":[" << input.width << ',' << input.height
		<< "],\"output\":[" << size.width << ',' << size.height << "],\"frames\":" << frameCount
		<< ",\"input_sampling\":\"" << (fullChroma ? "4:4:4" : "4:2:0") << "\",\"output_channels\":" << (rgb24 ? 3 : 1)
		<< ",\"luma_passes_per_frame\":" << (useArt ? 8 : 0) << "}\n";
}

} // namespace

int wmain(int argc, wchar_t** argv) {
	try {
		Require(argc >= 6,
			"ArtCnnCheck <shader> <input> <out> <width> <height> [adapter] [--sequence [--yuv444] [--rgb24] | --rgb-control | --samples count]");
		RequireLocalPlacebo();
		const Size fit{ int(ParseDimension(argv[4])), int(ParseDimension(argv[5])) };
		std::string device;
		bool rgbControl = false;
		bool sequence = false;
		bool fullChroma = false;
		bool rgb24 = false;
		unsigned samples = 0;
		for (int i = 6; i < argc; ++i) {
			const std::wstring_view option = argv[i];
			if (option == L"--rgb-control") {
				rgbControl = true;
			} else if (option == L"--sequence") {
				Require(!sequence, "duplicate sequence flag");
				sequence = true;
			} else if (option == L"--yuv444") {
				fullChroma = true;
			} else if (option == L"--rgb24") {
				rgb24 = true;
			} else if (option == L"--samples") {
				Require(++i < argc, "missing timing sample count");
				size_t end = 0;
				samples = std::stoul(argv[i], &end);
				Require(argv[i][end] == L'\0' && samples >= 1 && samples <= 120, "invalid timing sample count");
			} else {
				Require(!option.starts_with(L"--") && device.empty(), "unknown option or duplicate adapter");
				device = AsUtf8(argv[i]);
			}
		}
		const char* adapter = device.empty() ? nullptr : device.c_str();
		if (sequence) {
			Require(!rgbControl && !samples, "sequence mode does not run the single-frame controls or timing samples");
			RunSequence(argv[1], argv[2], argv[3], fit, adapter, fullChroma, rgb24);
		} else {
			Require(!fullChroma && !rgb24, "full chroma input and compact RGB output require the sequence mode");
			Run(argv[1], argv[2], argv[3], fit, adapter, rgbControl, samples);
		}
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "FAIL: " << e.what() << '\n';
		return 1;
	}
}
