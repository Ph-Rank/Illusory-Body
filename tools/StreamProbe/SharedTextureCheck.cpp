// SPDX-License-Identifier: GPL-3.0-only
#include "VnSharedTexture.h"
#include "VnSharedViewport.h"

#include <dxgi1_4.h>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {

using namespace Magpie;
using Microsoft::WRL::ComPtr;
using OwnedHandle = std::unique_ptr<void, decltype(&CloseHandle)>;
using namespace std::chrono_literals;

constexpr DWORD WaitLimit = 8000;

void Require(bool condition, const char* problem) {
	if (!condition) {
		throw std::runtime_error(problem);
	}
}

void Check(HRESULT result, const char* step) {
	if (FAILED(result)) {
		std::fprintf(stderr, "%s: HRESULT 0x%08lX\n", step, static_cast<unsigned long>(result));
		throw std::runtime_error(step);
	}
}

struct Device {
	ComPtr<ID3D11Device1> graphics;
	ComPtr<ID3D11DeviceContext> context;
};

Device CreateDevice(const LUID* selected = nullptr) {
	ComPtr<IDXGIAdapter1> adapter;
	if (selected) {
		ComPtr<IDXGIFactory4> factory;
		Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "Create adapter factory");
		Check(factory->EnumAdapterByLuid(*selected, IID_PPV_ARGS(&adapter)), "Find the producer's graphics adapter");
	}
	D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
	Device result;
	ComPtr<ID3D11Device> device;
	Check(D3D11CreateDevice(adapter.Get(), selected ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
		nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &level, 1, D3D11_SDK_VERSION, &device,
		nullptr, &result.context), "Create the graphics device");
	Check(device.As(&result.graphics), "Use D3D11.1 sharing");
	return result;
}

ComPtr<ID3D11Texture2D> Texture(const Device& device, const VnSharedTextureInfo& info, bool staging = false) {
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = info.width;
	desc.Height = info.height;
	desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
	desc.Format = info.format;
	desc.Usage = staging ? D3D11_USAGE_STAGING : D3D11_USAGE_DEFAULT;
	desc.CPUAccessFlags = staging ? D3D11_CPU_ACCESS_READ : 0;
	ComPtr<ID3D11Texture2D> texture;
	Check(device.graphics->CreateTexture2D(&desc, nullptr, &texture), "Create a local texture");
	return texture;
}

uint32_t Pattern(UINT x, UINT y, uint32_t seed) noexcept {
	return 0xff000000 | ((x * 19349663 ^ y * 83492791 ^ seed) & 0xffffff);
}

void Fill(const Device& device, const VnSharedTextureInfo& info, ID3D11Texture2D* texture, uint32_t seed, bool opaque = true) {
	std::vector<uint32_t> pixels(size_t(info.width) * info.height);
	for (UINT y = 0; y < info.height; ++y) {
		for (UINT x = 0; x < info.width; ++x) {
			const uint32_t pixel = Pattern(x, y, seed);
			pixels[size_t(y) * info.width + x] = opaque ? pixel : pixel & 0xffffff;
		}
	}
	device.context->UpdateSubresource(texture, 0, nullptr, pixels.data(), info.width * 4, 0);
}

void Verify(const Device& device, const VnSharedTextureInfo& info,
	ID3D11Texture2D* frame, ID3D11Texture2D* staging, uint32_t seed) {
	device.context->CopyResource(staging, frame);
	D3D11_MAPPED_SUBRESOURCE map{};
	Check(device.context->Map(staging, 0, D3D11_MAP_READ, 0, &map), "Read the received frame");
	bool matches = true;
	for (UINT y = 0; y < info.height && matches; ++y) {
		const auto* row = reinterpret_cast<const uint32_t*>(
			static_cast<const unsigned char*>(map.pData) + size_t(y) * map.RowPitch);
		for (UINT x = 0; x < info.width; ++x) {
			if (row[x] != Pattern(x, y, seed)) {
				matches = false;
				break;
			}
		}
	}
	device.context->Unmap(staging, 0);
	Require(matches, "At least one shared pixel differed from the requested sequence");
}

template<class Action>
void PollTransfer(Action action) {
	const auto end = std::chrono::steady_clock::now() + 8s;
	while (std::chrono::steady_clock::now() < end) {
		switch (action()) {
		case VnTextureTransfer::Copied: return;
		case VnTextureTransfer::NoFrame: Sleep(1); break;
		default: throw std::runtime_error("Non-blocking DXGI sharing failed");
		}
	}
	throw std::runtime_error("No new texture before the probe's deadline");
}

VnSharedTextureInfo ReadInfo(wchar_t** argv) {
	VnSharedTextureInfo info;
	info.name = argv[2];
	info.width = std::wcstoul(argv[3], nullptr, 10);
	info.height = std::wcstoul(argv[4], nullptr, 10);
	info.format = DXGI_FORMAT(std::wcstoul(argv[5], nullptr, 10));
	info.adapter.LowPart = std::wcstoul(argv[6], nullptr, 10);
	info.adapter.HighPart = std::wcstol(argv[7], nullptr, 10);
	Require(info.width <= 1920 && info.height <= 1080, "Unexpected test frame size");
	return info;
}

int Reader(const VnSharedTextureInfo& info) {
	const Device device = CreateDevice(&info.adapter);
	VnSharedTextureConsumer consumer;
	VnSharedTextureInfo wrong = info;
	wrong.adapter.LowPart ^= 1;
	Require(consumer.Open(device.graphics.Get(), wrong) == DXGI_ERROR_UNSUPPORTED, "A mismatched GPU was accepted");
	wrong = info;
	wrong.width += 1;
	Require(consumer.Open(device.graphics.Get(), wrong) == E_INVALIDARG, "Incorrect shared geometry was accepted");
	Check(consumer.Open(device.graphics.Get(), info), "Open local named D3D11 texture for reading");
	const auto frame = Texture(device, info);
	const auto staging = Texture(device, info, true);
	const auto next = [&] { return consumer.Read(device.context.Get(), frame.Get()); };
	const OwnedHandle firstRead(OpenEventW(EVENT_MODIFY_STATE, FALSE, (info.name + L"_FirstRead").c_str()), CloseHandle);
	Require(bool(firstRead), "Open the producer's owned completion event");

	PollTransfer(next);
	Verify(device, info, frame.Get(), staging.Get(), 0x125f3a);
	Require(next() == VnTextureTransfer::NoFrame, "Consumer found a second frame before its producer wrote one");
	Require(SetEvent(firstRead.get()) != FALSE, "Confirm the first validated frame");
	PollTransfer(next);
	Verify(device, info, frame.Get(), staging.Get(), 0x36e579);
	return 0;
}

void Run(const Device& device, const std::wstring& program, UINT width, UINT height, DXGI_FORMAT format) {
	VnSharedTextureProducer producer;
	Check(producer.Create(device.graphics.Get(), width, height, format), "Create private named graphics resource");
	const VnSharedTextureInfo info = producer.Info();
	const auto source = Texture(device, info);
	const auto publish = [&] { return producer.Publish(device.context.Get(), source.Get()); };
	Fill(device, info, source.Get(), 0x125f3a);
	PollTransfer(publish);
	Require(publish() == VnTextureTransfer::NoFrame, "Producer did not drop when its one output slot was full");

	const OwnedHandle firstRead(CreateEventW(nullptr, TRUE, FALSE, (info.name + L"_FirstRead").c_str()), CloseHandle);
	Require(bool(firstRead), "Create owned test synchronization event");
	std::wstring arguments = L"\"" + program + L"\" --reader \"" + info.name + L"\" " +
		std::to_wstring(width) + L" " + std::to_wstring(height) + L" " +
		std::to_wstring(format) + L" " + std::to_wstring(info.adapter.LowPart) + L" " +
		std::to_wstring(info.adapter.HighPart);
	STARTUPINFOW startup{ .cb = sizeof(startup) };
	PROCESS_INFORMATION process{};
	Require(CreateProcessW(program.c_str(), arguments.data(), nullptr, nullptr, FALSE,
		CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process) != FALSE, "Launch exact isolated texture reader");
	CloseHandle(process.hThread);
	const auto closeChild = [](void* handle) {
		if (WaitForSingleObject(handle, 0) == WAIT_TIMEOUT) {
			TerminateProcess(handle, 2);
			WaitForSingleObject(handle, 2000);
		}
		CloseHandle(handle);
	};
	const std::unique_ptr<void, decltype(closeChild)> child(process.hProcess, closeChild);
	const HANDLE notification[]{ firstRead.get(), child.get() };
	DWORD waited = WaitForMultipleObjects(2, notification, FALSE, WaitLimit);
	Require(waited == WAIT_OBJECT_0, "The separate reader did not confirm the first frame");
	Require(WaitForSingleObject(producer.ConsumedEvent(), 0) == WAIT_OBJECT_0,
		"The actual consumer did not wake the producer");
	Require(WaitForSingleObject(producer.ConsumedEvent(), 0) == WAIT_TIMEOUT,
		"The producer notification is not auto-reset");
	Fill(device, info, source.Get(), 0x36e579);
	PollTransfer(publish);
	Require(WaitForSingleObject(child.get(), WaitLimit) == WAIT_OBJECT_0, "The separate reader did not finish");
	DWORD status = 0;
	Require(GetExitCodeProcess(child.get(), &status) && status == 0, "The separate reader did not verify the next frame");
	producer.Close();

	VnSharedTextureConsumer expired;
	Require(FAILED(expired.Open(device.graphics.Get(), info)), "A closed shared resource name remained openable");
	std::printf("{\"width\":%u,\"height\":%u,\"dxgi_format\":%d,\"frames\":2,\"cross_process\":true}\n",
		width, height, int(format));
}

int ExportFixture(const wchar_t* path, bool opaque) {
	const auto device = CreateDevice();
	VnSharedTextureProducer producer;
	Check(producer.Create(device.graphics.Get(), 800, 600, DXGI_FORMAT_R8G8B8A8_UNORM), "Create fixture texture");
	const auto& info = producer.Info();
	const auto source = Texture(device, info);
	VnSharedTextureManifest manifest;
	Check(manifest.Create(path), "Reserve new fixture manifest");
	Fill(device, info, source.Get(), 0x125f3a, opaque);
	PollTransfer([&] { return producer.Publish(device.context.Get(), source.Get()); });
	Check(manifest.Write(info), "Publish the fixture manifest");
	std::puts("Shared texture fixture ready.");
	std::fflush(stdout);

	unsigned updated = 0;
	const auto deadline = std::chrono::steady_clock::now() + 15s;
	for (uint32_t frame = 1; std::chrono::steady_clock::now() < deadline; ++frame) {
		Sleep(40);
		Fill(device, info, source.Get(), 0x36e579 + frame * 3271, opaque);
		const auto result = producer.Publish(device.context.Get(), source.Get());
		Require(result != VnTextureTransfer::Failed, "Publish a fixture update");
		if (result == VnTextureTransfer::Copied) {
			++updated;
		}
	}
	std::printf("{\"fixture_updates\":%u}\n", updated);
	return updated ? 0 : 4;
}

struct RegionSample {
	RECT bounds{};
	uint64_t inside = 14695981039346656037ull;
	uint64_t outside = inside;
};

int SampleManifest(const wchar_t* path, wchar_t** edges = nullptr, unsigned regionCount = 0, bool palette = false) {
	VnSharedTextureInfo info;
	DWORD pid = 0;
	Check(VnReadSharedTextureManifest(path, info, pid), "Read the active texture manifest");
	const Device device = CreateDevice(&info.adapter);
	VnSharedTextureConsumer consumer;
	Check(consumer.Open(device.graphics.Get(), info), "Open texture on the saved adapter");
	const auto image = Texture(device, info);
	const auto staging = Texture(device, info, true);
	PollTransfer([&] { return consumer.Read(device.context.Get(), image.Get()); });
	device.context->CopyResource(staging.Get(), image.Get());
	D3D11_MAPPED_SUBRESOURCE data{};
	Check(device.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &data), "Sample the shared RGB image");
	uint64_t hash = 14695981039346656037ull;
	std::array<RegionSample, 2> regions{};
	for (unsigned group = 0; group < regionCount; ++group) {
		auto& region = regions[group].bounds;
		LONG* coordinates[]{ &region.left, &region.top, &region.right, &region.bottom };
		for (size_t index = 0; index < std::size(coordinates); ++index) {
			wchar_t* end = nullptr;
			const wchar_t* raw = edges[group * 4 + index];
			const double fraction = std::wcstod(raw, &end);
			Require(end != raw && !*end && fraction >= 0 && fraction <= 1, "Invalid sample edge");
			const UINT extent = index % 2 == 0 ? info.width : info.height;
			*coordinates[index] = static_cast<LONG>(std::ceil(extent * fraction - 0.5));
		}
		Require(region.left < region.right && region.top < region.bottom, "Empty sample rectangle");
	}
	const bool redFirst = info.format == DXGI_FORMAT_R8G8B8A8_UNORM;
	for (UINT y = 0; y < info.height; ++y) {
		const auto* row = static_cast<const uint8_t*>(data.pData) + size_t(y) * data.RowPitch;
		for (UINT x = 0; x < info.width; ++x) {
			const auto* pixel = row + 4 * x;
			const uint32_t rgb = uint32_t(pixel[redFirst ? 2 : 0]) |
				(uint32_t(pixel[1]) << 8) | (uint32_t(pixel[redFirst ? 0 : 2]) << 16);
			hash = (hash ^ rgb) * 1099511628211ull;
			for (unsigned group = 0; group < regionCount; ++group) {
				auto& [region, inside, outside] = regions[group];
				const bool inRegion = LONG(x) >= region.left && LONG(x) < region.right &&
					LONG(y) >= region.top && LONG(y) < region.bottom;
				auto& partHash = inRegion ? inside : outside;
				partHash = (partHash ^ rgb) * 1099511628211ull;
			}
		}
	}
	unsigned colored = 0;
	unsigned nonblack = 0;
	for (UINT y = 1; y < 17; ++y) {
		const auto* row = static_cast<const uint8_t*>(data.pData) + size_t(y * info.height / 17) * data.RowPitch;
		for (UINT x = 1; x < 17; ++x) {
			const auto* pixel = row + 4 * (x * info.width / 17);
			colored += pixel[0] != pixel[1] || pixel[1] != pixel[2];
			nonblack += (pixel[0] | pixel[1] | pixel[2]) != 0;
		}
	}
	std::array<std::array<unsigned, 4>, 18> patches{};
	if (palette) {
		for (size_t i = 0; i < patches.size(); ++i) {
			const size_t y = (2 * (i / 6) + 1) * info.height / 6;
			const size_t x = (2 * (i % 6) + 1) * info.width / 12;
			const auto* pixel = static_cast<const uint8_t*>(data.pData) + y * data.RowPitch + 4 * x;
			patches[i] = { pixel[redFirst ? 0 : 2], pixel[1], pixel[redFirst ? 2 : 0], pixel[3] };
		}
	}
	device.context->Unmap(staging.Get(), 0);
	const auto generation = info.name.substr(info.name.size() - 37, 36);
	std::printf("{\"producer_pid\":%lu,\"width\":%u,\"height\":%u,\"color_samples\":%u,"
		"\"nonblack_samples\":%u,\"generation\":\"%ls\",\"frame_rgb_hash\":\"%016llx\"",
		pid, info.width, info.height, colored, nonblack, generation.c_str(), static_cast<unsigned long long>(hash));
	if (regionCount) {
		const auto& [region, inside, outside] = regions[0];
		std::printf(",\"region_rgb_hash\":\"%016llx\",\"outside_rgb_hash\":\"%016llx\",\"region\":[%ld,%ld,%ld,%ld]",
			static_cast<unsigned long long>(inside), static_cast<unsigned long long>(outside),
			region.left, region.top, region.right, region.bottom);
	}
	if (regionCount == 2) {
		const auto& [region, inside, outside] = regions[1];
		std::printf(",\"secondary_region_rgb_hash\":\"%016llx\",\"secondary_outside_rgb_hash\":\"%016llx\",\"secondary_region\":[%ld,%ld,%ld,%ld]",
			static_cast<unsigned long long>(inside), static_cast<unsigned long long>(outside),
			region.left, region.top, region.right, region.bottom);
	}
	if (palette) {
		std::printf(",\"palette_rgba\":[");
		for (size_t i = 0; i < patches.size(); ++i) {
			const auto& row = patches[i];
			std::printf("%s[%u,%u,%u,%u]", i ? "," : "", row[0], row[1], row[2], row[3]);
		}
		std::printf("]");
	}
	std::puts("}");
	return 0;
}

int DrainManifest(const wchar_t* path, const wchar_t* milliseconds) {
	wchar_t* end = nullptr;
	const long duration = std::wcstol(milliseconds, &end, 10);
	Require(end != milliseconds && !*end && duration >= 250 && duration <= 60000, "Drain duration must be 250 to 60000 ms");
	VnSharedTextureInfo info;
	DWORD pid = 0;
	Check(VnReadSharedTextureManifest(path, info, pid), "Read the active texture manifest");
	const Device device = CreateDevice(&info.adapter);
	VnSharedTextureConsumer consumer;
	Check(consumer.Open(device.graphics.Get(), info), "Open the live texture on its published adapter");
	const auto image = Texture(device, info);
	const auto started = std::chrono::steady_clock::now();
	const auto deadline = started + std::chrono::milliseconds(duration);
	unsigned copied = 0;
	std::chrono::steady_clock::time_point first{}, last{};
	while (std::chrono::steady_clock::now() < deadline) {
		const auto result = consumer.Read(device.context.Get(), image.Get());
		Require(result != VnTextureTransfer::Failed, "Drain the live shared texture");
		if (result == VnTextureTransfer::Copied) {
			last = std::chrono::steady_clock::now();
			if (!copied++) {
				first = last;
			}
		} else {
			Sleep(1);
		}
	}
	const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(last - first).count();
	const auto generation = info.name.substr(info.name.size() - 37, 36);
	std::printf("{\"producer_pid\":%lu,\"width\":%u,\"height\":%u,\"generation\":\"%ls\","
		"\"frames\":%u,\"first_to_last_ms\":%lld}\n",
		pid, info.width, info.height, generation.c_str(), copied, static_cast<long long>(elapsed));
	return copied ? 0 : 4;
}

int WatchMarkers(const wchar_t* path, const wchar_t* rawMode, const wchar_t* rawCount) {
	const std::wstring_view mode(rawMode);
	Require(mode == L"poll" || mode == L"event", "Marker watch mode must be poll or event");
	wchar_t* end = nullptr;
	const long expected = std::wcstol(rawCount, &end, 10);
	Require(end != rawCount && !*end && expected >= 2 && expected <= 129, "Expect 2 to 129 marker frames");
	VnSharedTextureInfo info;
	DWORD pid = 0;
	Check(VnReadSharedTextureManifest(path, info, pid), "Read the live marker manifest");
	Require(info.width >= 64 && info.height >= 64, "The marker surface is too small");
	const Device device = CreateDevice(&info.adapter);
	VnSharedTextureConsumer consumer;
	Check(consumer.Open(device.graphics.Get(), info), "Open the live marker texture");
	const HANDLE ready = mode == L"event" ? consumer.ReadyEvent() : nullptr;
	Require(mode != L"event" || ready, "The producer has no frame ready event");
	const auto image = Texture(device, info);
	VnSharedTextureInfo onePixel = info;
	onePixel.width = onePixel.height = 1;
	const auto staging = Texture(device, onePixel, true);
	const UINT x = info.width / 8, y = info.height / 8;
	const D3D11_BOX box{ x, y, 0, x + 1, y + 1, 1 };
	const bool redFirst = info.format == DXGI_FORMAT_R8G8B8A8_UNORM;
	const auto started = std::chrono::steady_clock::now();
	unsigned changes = 0, copies = 0, waits = 0;
	int previous = -1;
	while (changes < static_cast<unsigned>(expected) && std::chrono::steady_clock::now() - started < 40s) {
		const auto status = consumer.Read(device.context.Get(), image.Get());
		Require(status != VnTextureTransfer::Failed, "Read the marked output texture");
		if (status == VnTextureTransfer::NoFrame) {
			++waits;
			if (ready) {
				const DWORD result = WaitForSingleObject(ready, 100);
				Require(result == WAIT_OBJECT_0 || result == WAIT_TIMEOUT, "Wait for a newly published frame");
			} else {
				Sleep(1);
			}
			continue;
		}
		++copies;
		device.context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, image.Get(), 0, &box);
		D3D11_MAPPED_SUBRESOURCE map{};
		Check(device.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map), "Read one marker pixel");
		LARGE_INTEGER stamp{};
		QueryPerformanceCounter(&stamp);
		const auto* bytes = static_cast<const uint8_t*>(map.pData);
		const std::array<int, 3> rgb{ bytes[redFirst ? 0 : 2], bytes[1], bytes[redFirst ? 2 : 0] };
		device.context->Unmap(staging.Get(), 0);
		int marker = 0;
		bool valid = true;
		for (size_t channel = 0; channel < rgb.size(); ++channel) {
			const int digit = (rgb[channel] - 18 + 16) / 32;
			valid &= digit >= 0 && digit <= 7 && std::abs(rgb[channel] - (18 + 32 * digit)) <= 8;
			marker |= digit << (channel * 3);
		}
		if (valid && marker != previous) {
			previous = marker;
			++changes;
			std::printf("{\"marker\":%d,\"qpc\":%lld,\"rgb\":[%d,%d,%d],\"producer_pid\":%lu}\n",
				marker, stamp.QuadPart, rgb[0], rgb[1], rgb[2], pid);
			std::fflush(stdout);
		}
	}
	std::printf("{\"changes\":%u,\"copies\":%u,\"waits\":%u}\n", changes, copies, waits);
	return changes == static_cast<unsigned>(expected) ? 0 : 4;
}

long SequenceNumber(const wchar_t* value, long minimum, long maximum) {
	wchar_t* end = nullptr;
	errno = 0;
	const long number = std::wcstol(value, &end, 10);
	Require(end != value && !*end && errno != ERANGE && number >= minimum && number <= maximum,
		"Invalid fixture sequence parameter");
	return number;
}

int ExportSequence(wchar_t** arguments) {
	const std::filesystem::path rawPath(arguments[1]);
	const UINT width = static_cast<UINT>(SequenceNumber(arguments[2], 64, 1920));
	const UINT height = static_cast<UINT>(SequenceNumber(arguments[3], 64, 1080));
	const auto period = std::chrono::milliseconds(SequenceNumber(arguments[4], 80, 2000));
	wchar_t* afterLow = nullptr;
	errno = 0;
	const DWORD low = std::wcstoul(arguments[5], &afterLow, 10);
	Require(*arguments[5] >= L'0' && *arguments[5] <= L'9' && !*afterLow && errno != ERANGE, "Invalid low LUID");
	const auto high = SequenceNumber(arguments[6], (std::numeric_limits<LONG>::min)(), (std::numeric_limits<LONG>::max)());
	const auto duration = std::chrono::milliseconds(SequenceNumber(arguments[7], 4000, 30000));
	const LUID selected{ low, high };
	const auto bytesPerFrame = static_cast<size_t>(width) * height * 4;
	const auto byteCount = std::filesystem::file_size(rawPath);
	Require(byteCount >= 2 * bytesPerFrame && byteCount <= 16 * bytesPerFrame && byteCount % bytesPerFrame == 0,
		"Need between two and sixteen complete BGRA8 input frames");
	std::vector<uint8_t> frames(static_cast<size_t>(byteCount));
	std::ifstream input(rawPath, std::ios::binary);
	Require(bool(input.read(reinterpret_cast<char*>(frames.data()), static_cast<std::streamsize>(frames.size()))),
		"Read all original BGRA frames");

	const Device device = CreateDevice(&selected);
	VnSharedTextureProducer producer;
	Check(producer.Create(device.graphics.Get(), width, height, DXGI_FORMAT_B8G8R8A8_UNORM),
		"Create the local study texture");
	const auto image = Texture(device, producer.Info());
	VnSharedTextureManifest manifest;
	Check(manifest.Create(arguments[0]), "Reserve a new study manifest");
	const auto load = [&](size_t index) {
		device.context->UpdateSubresource(image.Get(), 0, nullptr, frames.data() + index * bytesPerFrame, width * 4, 0);
	};
	load(0);
	PollTransfer([&] { return producer.Publish(device.context.Get(), image.Get()); });
	Check(manifest.Write(producer.Info()), "Publish the first study frame");

	unsigned published = 1;
	const auto start = std::chrono::steady_clock::now();
	size_t loadedIndex = 0;
	bool pending = false;
	while (std::chrono::steady_clock::now() - start < duration) {
		const auto elapsed = std::chrono::steady_clock::now() - start;
		const size_t index = static_cast<size_t>(elapsed / period) % (frames.size() / bytesPerFrame);
		if (index != loadedIndex) {
			load(index);
			loadedIndex = index;
			pending = true;
		}
		if (pending) {
			const auto status = producer.Publish(device.context.Get(), image.Get());
			Require(status != VnTextureTransfer::Failed, "Share the most recent study frame");
			if (status == VnTextureTransfer::Copied) {
				++published;
				pending = false;
			}
		}
		Sleep(2);
	}
	std::printf("{\"published\":%u}\n", published);
	return published > 1 ? 0 : 4;
}

int DescribeAdapters() {
	ComPtr<IDXGIFactory1> factory;
	Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "Create a read-only DXGI adapter inventory");
	std::puts("{\"adapters\":[");
	for (UINT index = 0;; ++index) {
		ComPtr<IDXGIAdapter1> adapter;
		const HRESULT status = factory->EnumAdapters1(index, &adapter);
		if (status == DXGI_ERROR_NOT_FOUND) {
			break;
		}
		Check(status, "Enumerate a DXGI adapter");
		DXGI_ADAPTER_DESC1 desc{};
		Check(adapter->GetDesc1(&desc), "Describe a DXGI adapter");
		std::printf("%s{\"index\":%u,\"vendor\":%u,\"device\":%u,\"low_luid\":%lu,\"high_luid\":%ld,\"software\":%s}\n",
			index ? "," : "", index, desc.VendorId, desc.DeviceId, desc.AdapterLuid.LowPart, desc.AdapterLuid.HighPart,
			(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? "true" : "false");
	}
	std::puts("]}");
	return 0;
}

int DescribeViewport(const wchar_t* texturePath, const wchar_t* viewportPath) {
	VnSharedTextureInfo texture;
	DWORD producer = 0;
	Check(VnReadSharedTextureManifest(texturePath, texture, producer), "Read the active texture manifest");
	VnSharedViewportInfo viewport;
	Check(VnReadSharedViewport(viewportPath, texture, producer, viewport), "Match the captured source viewport");
	const auto& [source, sourcePid, client, crop] = viewport;
	const auto generation = texture.name.substr(texture.name.size() - 37, 36);
	std::printf("{\"generation\":\"%ls\",\"producer_pid\":%lu,\"source\":%llu,\"source_pid\":%lu,"
		"\"client\":[%ld,%ld],\"source_crop\":[%ld,%ld,%ld,%ld],\"output\":[%u,%u]}\n",
		generation.c_str(), producer,
		static_cast<unsigned long long>(reinterpret_cast<UINT_PTR>(source)), sourcePid,
		client.cx, client.cy, crop.left, crop.top, crop.right, crop.bottom, texture.width, texture.height);
	return 0;
}

}

int wmain(int argc, wchar_t** argv) {
	try {
		if (argc == 2 && std::wstring_view(argv[1]) == L"--adapters") {
			return DescribeAdapters();
		}
		if (argc == 8 && std::wstring_view(argv[1]) == L"--reader") {
			return Reader(ReadInfo(argv));
		}
		if (argc == 3 && std::wstring_view(argv[1]) == L"--fixture-export") {
			return ExportFixture(argv[2], true);
		}
		if (argc == 3 && std::wstring_view(argv[1]) == L"--fixture-export-zero-alpha") {
			return ExportFixture(argv[2], false);
		}
		if (argc == 3 && std::wstring_view(argv[1]) == L"--read-manifest") {
			return SampleManifest(argv[2]);
		}
		if (argc == 3 && std::wstring_view(argv[1]) == L"--read-palette") {
			return SampleManifest(argv[2], nullptr, 0, true);
		}
		if ((argc == 7 || argc == 11) && std::wstring_view(argv[1]) == L"--read-manifest") {
			return SampleManifest(argv[2], argv + 3, unsigned((argc - 3) / 4));
		}
		if (argc == 4 && std::wstring_view(argv[1]) == L"--drain-manifest") {
			return DrainManifest(argv[2], argv[3]);
		}
		if (argc == 4 && std::wstring_view(argv[1]) == L"--read-viewport") {
			return DescribeViewport(argv[2], argv[3]);
		}
		if (argc == 5 && std::wstring_view(argv[1]) == L"--watch-markers") {
			return WatchMarkers(argv[2], argv[3], argv[4]);
		}
		if (argc == 10 && std::wstring_view(argv[1]) == L"--fixture-sequence") {
			return ExportSequence(argv + 2);
		}
		Require(argc == 1, "Expected --fixture-export or --read-manifest with a local manifest path");
		wchar_t program[MAX_PATH]{};
		const DWORD length = GetModuleFileNameW(nullptr, program, MAX_PATH);
		Require(length && length < MAX_PATH, "Resolve the reader executable");
		const auto device = CreateDevice();
		Run(device, program, 127, 95, DXGI_FORMAT_B8G8R8A8_UNORM);
		Run(device, program, 800, 600, DXGI_FORMAT_R8G8B8A8_UNORM);
		return 0;
	} catch (const std::exception& error) {
		std::fprintf(stderr, "%s\n", error.what());
		return 1;
	}
}
