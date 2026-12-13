// SPDX-License-Identifier: GPL-3.0-only
// No desktop capture or windows. Two D3D11 devices exchange synthetic frames
// using the renderer's frame exchange, including recreation after a resize.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cstdint>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <set>
#include <string_view>
#include <vector>
#include "../../src/Magpie.Core/FrameExchange.h"
#include "../../src/Magpie.Core/GraphicsFence.h"
#include "BlitCoverage.h"
#include "PlanCoverage.h"

namespace {
using Microsoft::WRL::ComPtr;
namespace Graphics = Magpie::Graphics;
using Clock = std::chrono::steady_clock;

void Check(bool condition, const char* operation) {
	if (!condition) throw std::runtime_error(operation);
}

void Ok(HRESULT hr, const char* operation) {
	if (hr != S_OK) {
		std::fprintf(stderr, "%s returned 0x%08lx\n", operation, static_cast<unsigned long>(hr));
		throw std::runtime_error(operation);
	}
}

struct Gpu {
	ComPtr<ID3D11Device5> device;
	ComPtr<ID3D11DeviceContext4> context;
	ComPtr<ID3D11Fence> fence;
	uint64_t sequence = 0;
	HANDLE event{};

	explicit Gpu(IDXGIAdapter* adapter, bool display = false) {
		ComPtr<ID3D11Device> base;
		ComPtr<ID3D11DeviceContext> dc;
		const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
		Ok(D3D11CreateDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_WARP,
			nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT | (display ? D3D11_CREATE_DEVICE_SINGLETHREADED : 0), levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
			&base, nullptr, &dc), "create device");
		Ok(base.As(&device), "device5");
		Ok(dc.As(&context), "context4");
		Ok(device->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "create fence");
		event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		Check(event != nullptr, "create notification");
	}
	Gpu(const Gpu&) = delete;
	Gpu& operator=(const Gpu&) = delete;
	~Gpu() { CloseHandle(event); }

	void Finish() {
		Ok(Graphics::CompleteGpuWork(device.Get(), context.Get(), fence.Get(), sequence, event, 5000),
			"complete GPU commands");
		Check(fence->GetCompletedValue() == sequence, "observe actual fence value");
	}

	ComPtr<ID3D11Texture2D> Texture(const D3D11_TEXTURE2D_DESC& desc) const {
		ComPtr<ID3D11Texture2D> result;
		Ok(device->CreateTexture2D(&desc, nullptr, &result), "create texture");
		return result;
	}
};

void Exercise(Gpu& writer, Gpu& reader, Graphics::FrameExchange& exchange, UINT width, UINT height, bool fenced) {
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = width;
	desc.Height = height;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	auto image = writer.Texture(desc);
	auto displayed = reader.Texture(desc);
	ComPtr<ID3D11RenderTargetView> view;
	Ok(writer.device->CreateRenderTargetView(image.Get(), nullptr, &view), "create RTV");
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	desc.MiscFlags = fenced ? D3D11_RESOURCE_MISC_SHARED : D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
	auto shared = writer.Texture(desc);
	ComPtr<IDXGIResource> resource;
	Ok(shared.As(&resource), "DXGI resource");
	HANDLE token{};
	Ok(resource->GetSharedHandle(&token), "share texture");
	ComPtr<ID3D11Texture2D> imported;
	Ok(reader.device->OpenSharedResource(token, IID_PPV_ARGS(&imported)), "open shared texture");
	ComPtr<IDXGIKeyedMutex> publish, consume;
	if (!fenced) {
		Ok(shared.As(&publish), "writer key");
		Ok(imported.As(&consume), "reader key");
		Check(consume->AcquireSync(1, 0) == WAIT_TIMEOUT, "reader cannot acquire an unpublished frame");
	}
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	desc.MiscFlags = 0;
	auto staging = reader.Texture(desc);

	exchange.Restart(fenced);
	Check(exchange.Fenced() == fenced, "unexpected synchronization mode");
	uint64_t position = 0;
	bool copied = false;
	Check(!exchange.Published(), "old texture publication survived replacement");
	Check(exchange.Read(reader.context.Get(), consume.Get(), position, [&]() noexcept { copied = true; }) == S_FALSE &&
		!copied && !position, "forced read before first frame");
	if (!fenced) {
		Check(exchange.Write(writer.context.Get(), nullptr, [&]() noexcept { copied = true; }) == E_NOINTERFACE &&
			!copied && !exchange.Published(), "unavailable writer cannot publish");
	}
	const auto draw = [&]() noexcept { reader.context->CopyResource(displayed.Get(), imported.Get()); };
	std::array<double, 40> timings{};
	for (size_t frame = 0; frame < timings.size(); ++frame) {
		const auto start = Clock::now();
		const uint32_t color = uint32_t(0xff000000u | ((frame + 1) * 0x010305u));
		const float values[] = { float(color & 255u) / 255.0f, float((color >> 8) & 255u) / 255.0f,
			float((color >> 16) & 255u) / 255.0f, 1.0f };
		writer.context->ClearRenderTargetView(view.Get(), values);
		writer.Finish();
		const auto prior = exchange.Published();
		bool reservedOnly = false;
		Ok(exchange.Write(writer.context.Get(), publish.Get(), [&]() noexcept {
			reservedOnly = exchange.Published() == prior;
			writer.context->CopyResource(shared.Get(), image.Get());
		}), "publish");
		const auto published = exchange.Published();
		Check(reservedOnly && published > position && published > prior, "completed writer advances publication");
		Ok(exchange.Read(reader.context.Get(), consume.Get(), position, draw), "consume");
		Check(position >= published && published == exchange.Published(), "read cannot publish");
		if (frame % 7 == 0) {
			const auto last = position;
			Ok(exchange.Read(reader.context.Get(), consume.Get(), position, draw), "repeat displayed image");
			Check(position >= last && published == exchange.Published(), "repaint cannot publish");
		}
		reader.Finish();
		timings[frame] = std::chrono::duration<double, std::micro>(Clock::now() - start).count();

		reader.context->CopyResource(staging.Get(), displayed.Get());
		reader.Finish();
		D3D11_MAPPED_SUBRESOURCE mapped{};
		Ok(reader.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "readback");
		bool valid = true;
		for (UINT y = 0; y < height; ++y) {
			auto row = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch);
			if (!std::all_of(row, row + width, [color](uint32_t pixel) { return pixel == color; })) {
				valid = false;
				break;
			}
		}
		reader.context->Unmap(staging.Get(), 0);
		Check(valid, "stale or incomplete pixels");
	}
	std::sort(timings.begin(), timings.end());
	std::printf("  %s %ux%u frames=%zu p50_us=%.1f p95_us=%.1f max_us=%.1f pixel_errors=0\n",
		fenced ? "fences" : "keys", width, height, timings.size(), timings[19], timings[37], timings.back());
}

enum class Plans { None, Sample, All };

void Run(IDXGIAdapter1* adapter, const wchar_t* name, Plans plans) {
	std::printf("adapter=%ls\n", name);
	Gpu writer(adapter), reader(adapter, true);
	Check(Graphics::AwaitSignal(writer.event, 0) == HRESULT_FROM_WIN32(ERROR_TIMEOUT), "timeout cannot signal success");
	Check(FAILED(Graphics::CheckFence(2, 1, writer.device.Get())), "reject stale completion");
	Check(FAILED(Graphics::CheckFence(2, UINT64_MAX, writer.device.Get())), "reject device loss");
	Graphics::FrameExchange exchange;
	const auto sizes = [&](bool fenced) {
		Exercise(writer, reader, exchange, 1279, 719, fenced);
		Exercise(writer, reader, exchange, 1920, 1080, fenced);
		Exercise(writer, reader, exchange, 2560, 1440, fenced);
		Exercise(writer, reader, exchange, 853, 479, fenced);
	};
	DXGI_ADAPTER_DESC1 info{};
	if (adapter) Ok(adapter->GetDesc1(&info), "identify display device");
	const auto luid = info.AdapterLuid;
	Check(!exchange.Connect(writer.device.Get(), luid), "an early producer must take the fallback");
	sizes(false);
	if (exchange.Prepare(reader.device.Get(), luid)) {
		LUID other = luid;
		other.LowPart ^= 1u;
		Check(!exchange.Connect(writer.device.Get(), other), "reject a different adapter");
		if (exchange.Connect(writer.device.Get(), luid)) {
			Check(exchange.Connect(writer.device.Get(), luid), "reuse open timelines");
			sizes(true);
			Exercise(writer, reader, exchange, 37, 81, false);
			Exercise(writer, reader, exchange, 111, 63, true);
		} else std::puts("  peer fence import unavailable");
	} else std::puts("  shared fence creation unavailable");
	BlitCoverage::CheckPixels(reader.device.Get(), reader.context.Get());
	if (plans != Plans::None) {
		PlanCoverage::Exercise(writer.device.Get(), writer.context.Get(), plans == Plans::All);
	}
}
} // namespace

int main(int argc, char** argv) {
	try {
		bool warp = false;
		Plans plans = Plans::None;
		for (int i = 1; i < argc; ++i) {
			const std::string_view arg = argv[i];
			if (arg == "--warp" && !warp) warp = true;
			else if (arg == "--plans" && plans == Plans::None) plans = Plans::Sample;
			else if (arg == "--all-plans" && plans == Plans::None) plans = Plans::All;
			else throw std::invalid_argument("usage: GpuFrameTests.exe [--warp] [--plans|--all-plans]");
		}
		BlitCoverage::CheckGeometry();
		if (warp) {
			Run(nullptr, L"WARP", plans);
		} else {
			ComPtr<IDXGIFactory1> factory;
			Ok(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "factory");
			std::set<uint64_t> ids;
			for (UINT idx = 0;; ++idx) {
				ComPtr<IDXGIAdapter1> adapter;
				HRESULT hr = factory->EnumAdapters1(idx, &adapter);
				if (hr == DXGI_ERROR_NOT_FOUND) break;
				Ok(hr, "enumerate");
				DXGI_ADAPTER_DESC1 desc{};
				Ok(adapter->GetDesc1(&desc), "adapter");
				if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
				const auto luid = (uint64_t(uint32_t(desc.AdapterLuid.HighPart)) << 32) | desc.AdapterLuid.LowPart;
				std::printf("index=%u vendor=%04x device=%04x luid=%016llx\n", idx, desc.VendorId, desc.DeviceId,
					static_cast<unsigned long long>(luid));
				if (ids.insert(luid).second) Run(adapter.Get(), desc.Description, plans);
			}
			Check(!ids.empty(), "no hardware adapters tested");
		}
		std::puts("PASS: fences, timeouts, shared keys, resize and exact output");
		return 0;
	} catch (const std::exception& e) {
		std::fprintf(stderr, "FAIL: %s\n", e.what());
		return 1;
	}
}
