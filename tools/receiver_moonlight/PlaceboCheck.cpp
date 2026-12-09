// SPDX-License-Identifier: GPL-3.0-only
#include <Windows.h>
#include "vnupscale.h"
#include <libplacebo/vulkan.h>

#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace {

constexpr int VideoWidth = 640;
constexpr int VideoHeight = 480;
constexpr int OutputWidth = 1200;
constexpr int OutputHeight = 720;
constexpr pl_rect2df VideoRect{ 120, 0, 1080, 720 };
constexpr pl_rect2df OverlayRect{ 100, 24, 140, 56 };

void Check(bool condition, const char* message) {
	if (!condition) {
		throw std::runtime_error(message);
	}
}

struct VulkanSession {
	HMODULE loader = nullptr;
	pl_log log = nullptr;
	pl_vulkan vk = nullptr;
	pl_renderer renderer = nullptr;
	std::array<pl_tex, 4> textures{};

	~VulkanSession() {
		if (renderer) {
			pl_renderer_destroy(&renderer);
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

	void Open() {
		pl_log_params logging{};
		logging.log_cb = pl_log_simple;
		logging.log_priv = stderr;
		logging.log_level = PL_LOG_WARN;
		log = pl_log_create(PL_API_VER, &logging);
		Check(log, "libplacebo logging");
		loader = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
		Check(loader, "system Vulkan loader");
		pl_vulkan_params params = pl_vulkan_default_params;
		params.get_proc_addr = std::bit_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader, "vkGetInstanceProcAddr"));
		Check(params.get_proc_addr, "Vulkan proc address");
		vk = pl_vulkan_create(log, &params);
		Check(vk, "headless Vulkan hardware device");
		renderer = pl_renderer_create(log, vk->gpu);
		Check(renderer, "libplacebo renderer");
	}

	pl_tex Create(unsigned slot, const char* format, int width, int height, const void* initial) {
		pl_tex_params params{};
		params.w = width;
		params.h = height;
		params.format = pl_find_named_fmt(vk->gpu, format);
		Check(params.format, "find GPU texture format");
		params.sampleable = initial != nullptr;
		params.renderable = initial == nullptr;
		params.host_readable = initial == nullptr;
		params.blit_dst = initial == nullptr;
		params.initial_data = initial;
		textures[slot] = pl_tex_create(vk->gpu, &params);
		Check(textures[slot], "create GPU texture");
		return textures[slot];
	}
};

pl_plane Plane(pl_tex texture, int components, int firstComponent) {
	pl_plane plane{};
	plane.texture = texture;
	plane.components = components;
	for (int component = 0; component < components; ++component) {
		plane.component_mapping[component] = firstComponent + component;
	}
	return plane;
}

std::vector<uint8_t> Render(
	VulkanSession& session, const pl_frame& source, const pl_frame& target, const pl_render_params& parameters
) {
	Check(pl_render_image(session.renderer, &source, &target, &parameters), "draw libplacebo frame");
	const auto errors = pl_renderer_get_errors(session.renderer);
	Check(!(errors.errors & VnUpscale::RenderErrors), "libplacebo disabled framebuffer or sampling");

	std::vector<uint8_t> pixels(size_t(OutputWidth) * OutputHeight * 4);
	pl_tex_transfer_params transfer{};
	transfer.tex = target.planes[0].texture;
	transfer.ptr = pixels.data();
	transfer.row_pitch = OutputWidth * 4;
	Check(pl_tex_download(session.vk->gpu, &transfer), "read Vulkan image");
	return pixels;
}

bool Inside(pl_rect2df rect, int x, int y) {
	const float px = float(x);
	const float py = float(y);
	return rect.x0 <= px && px < rect.x1 && rect.y0 <= py && py < rect.y1;
}

void Run() {
	VulkanSession session;
	session.Open();

	std::vector<uint8_t> luma(size_t(VideoWidth) * VideoHeight);
	for (int y = 0; y < VideoHeight; ++y) {
		for (int x = 0; x < VideoWidth; ++x) {
			luma[size_t(y) * VideoWidth + x] = uint8_t(36 + 23 * ((x + y * 2) % 8));
		}
	}
	std::vector<uint8_t> chroma(size_t(VideoWidth) * VideoHeight / 2);
	for (size_t i = 0; i < chroma.size(); i += 2) {
		chroma[i] = 108;
		chroma[i + 1] = 170;
	}
	const uint8_t green[] = { 0, 255, 0, 255 };
	pl_frame source{};
	source.num_planes = 2;
	source.planes[0] = Plane(session.Create(0, "r8", VideoWidth, VideoHeight, luma.data()), 1, 0);
	source.planes[1] = Plane(session.Create(1, "rg8", VideoWidth / 2, VideoHeight / 2, chroma.data()), 2, 1);
	source.repr = pl_color_repr_hdtv;
	source.color = pl_color_space_bt709;
	source.crop = { 0, 0, float(VideoWidth), float(VideoHeight) };

	pl_overlay_part part{};
	part.src = { 0, 0, 1, 1 };
	part.dst = OverlayRect;
	pl_overlay overlay{};
	overlay.tex = session.Create(2, "rgba8", 1, 1, green);
	overlay.coords = PL_OVERLAY_COORDS_DST_FRAME;
	overlay.repr = pl_color_repr_rgb;
	overlay.color = pl_color_space_srgb;
	overlay.parts = &part;
	overlay.num_parts = 1;

	pl_frame target{};
	target.num_planes = 1;
	target.planes[0] = Plane(session.Create(3, "rgba8", OutputWidth, OutputHeight, nullptr), 4, 0);
	target.repr = pl_color_repr_rgb;
	target.color = pl_color_space_srgb;
	target.crop = VideoRect;
	target.overlays = &overlay;
	target.num_overlays = 1;

	const auto& limits = session.vk->gpu->limits;
	pl_render_params filteredParams{};
	Check(!VnUpscale::select(false, limits, source, target, filteredParams), "filter enabled without opt-in");
	pl_frame unsupported = source;
	unsupported.color = pl_color_space_hdr10;
	Check(!VnUpscale::select(true, limits, unsupported, target, filteredParams), "filter accepts HDR source");
	unsupported = target;
	unsupported.color = pl_color_space_hdr10;
	Check(!VnUpscale::select(true, limits, source, unsupported, filteredParams), "filter accepts HDR target");
	unsupported = target;
	unsupported.crop = source.crop;
	Check(!VnUpscale::select(true, limits, source, unsupported, filteredParams), "filter ran without scaling");
	unsupported.crop = { 0, 0, 320, 768 };
	Check(!VnUpscale::select(true, limits, source, unsupported, filteredParams), "filter accepts mixed down/up scaling");
	auto smallerLimit = limits;
	smallerLimit.max_tex_2d_dim = 700;
	Check(!VnUpscale::select(true, smallerLimit, source, target, filteredParams), "filter exceeded texture dimensions");
	Check(VnUpscale::select(true, limits, source, target, filteredParams), "filter refused SDR upscale");

	const auto baseline = Render(session, source, target, pl_render_fast_params);
	const auto filtered = Render(session, source, target, filteredParams);
	int changed = 0;
	int overlayPixels = 0;
	int bars = 0;
	for (int y = 0; y < OutputHeight; ++y) {
		for (int x = 0; x < OutputWidth; ++x) {
			const size_t offset = (size_t(y) * OutputWidth + x) * 4;
			const uint8_t* rgba = filtered.data() + offset;
			const bool same = std::memcmp(baseline.data() + offset, rgba, 4) == 0;
			if (Inside(OverlayRect, x, y)) {
				Check(same && rgba[0] == 0 && rgba[1] >= 253 && rgba[2] == 0, "receiver overlay differs or is absent");
				++overlayPixels;
			} else if (Inside(VideoRect, x, y)) {
				changed += !same;
			} else {
				Check(same && rgba[0] == 0 && rgba[1] == 0 && rgba[2] == 0, "receiver bar differs or is absent");
				++bars;
			}
		}
	}
	Check(changed > 10000 && overlayPixels == 1280 && bars == 172160, "probe did not exercise all three regions");
	std::printf(R"json({"status":"pass","libplacebo_api":%d,"vulkan_api":[%u,%u,%u],"source":"limited-range 4:2:0 BT.709","video_rect":[120,0,1080,720],"changed_video_pixels":%d,"unchanged_overlay_pixels":%d,"unchanged_bar_pixels":%d})json" "\n",
		PL_API_VER, VK_API_VERSION_MAJOR(session.vk->api_version), VK_API_VERSION_MINOR(session.vk->api_version),
		VK_API_VERSION_PATCH(session.vk->api_version), changed, overlayPixels, bars);
}

} // namespace

int main() {
	try {
		Run();
		return 0;
	} catch (const std::exception& error) {
		std::fprintf(stderr, "FAIL: %s\n", error.what());
		return 1;
	}
}
