// SPDX-License-Identifier: GPL-3.0-only
#include "Manifest.h"
#include <obs-module.h>
#include <util/base.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

OBS_DECLARE_MODULE()

namespace VnObs {
namespace {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;
using namespace std::chrono_literals;

constexpr char SourceId[] = "vn_upscaler_shared_texture_test";
constexpr char SettingPath[] = "manifest_path";
constexpr auto PollInterval = 100ms;
constexpr auto ManifestGrace = 350ms;

struct LiveFeed {
	FeedManifest manifest;
	Handle process{ nullptr, CloseHandle };

	bool IsAlive() const noexcept {
		return process && WaitForSingleObject(process.get(), 0) == WAIT_TIMEOUT;
	}
};

class Source final {
public:
	explicit Source(obs_data_t* settings) {
		Update(settings);
		_worker = std::jthread([this](std::stop_token stop) { Poll(stop); });
	}

	~Source() {
		_worker.request_stop();
		_configChanged.notify_all();
		_worker.join();
		obs_enter_graphics();
		ClearTexture();
		obs_leave_graphics();
	}

	void Update(obs_data_t* settings) {
		auto path = ManifestPath(obs_data_get_string(settings, SettingPath));
		std::lock_guard lock(_configMutex);
		if (path == _path) {
			return;
		}
		_path = std::move(path);
		++_configVersion;
		_live.store(nullptr);
		_configChanged.notify_all();
	}

	uint32_t Width() const noexcept {
		const auto feed = _live.load();
		return feed && feed->IsAlive() ? feed->manifest.texture.width : 0;
	}

	uint32_t Height() const noexcept {
		const auto feed = _live.load();
		return feed && feed->IsAlive() ? feed->manifest.texture.height : 0;
	}

	void Render() {
		const auto feed = _live.load();
		if (!feed || !feed->IsAlive()) {
			if (_texture && _renderFeed) {
				if (_renderFeed->IsAlive()) {
					blog(LOG_INFO, "[vn-shared-texture] manifest no longer available; cleared last frame");
				} else {
					blog(LOG_INFO, "[vn-shared-texture] producer exited; cleared last frame");
				}
			}
			ClearTexture();
			return;
		}
		if (gs_get_device_type() != GS_DEVICE_DIRECT3D_11) {
			if (!_unsupportedGraphicsReported) {
				_unsupportedGraphicsReported = true;
				blog(LOG_WARNING, "[vn-shared-texture] Direct3D 11 graphics are required");
			}
			return;
		}
		auto* device = static_cast<ID3D11Device*>(gs_get_device_obj());
		if (!device) {
			ClearTexture();
			return;
		}
		if (feed != _renderFeed || device != _device.Get()) {
			ClearTexture();
			_renderFeed = feed;
			_device = device;
			Connect();
		}
		if (!_consumer || !_texture) {
			return;
		}
		auto* native = static_cast<ID3D11Texture2D*>(gs_texture_get_obj(_texture));
		switch (_consumer->Read(_context.Get(), native)) {
		case Magpie::VnTextureTransfer::Copied:
			_hasFrame = true;
			break;
		case Magpie::VnTextureTransfer::NoFrame:
			break;
		case Magpie::VnTextureTransfer::Failed:
			blog(LOG_WARNING, "[vn-shared-texture] shared texture copy failed");
			_consumer.reset();
			_hasFrame = false;
			return;
		}
		if (_hasFrame) {
			// The scaler exports a complete presentation frame, including
			// legacy surfaces whose alpha channel may not be initialized.
			gs_effect_t* effect = obs_get_base_effect(OBS_EFFECT_OPAQUE);
			while (effect && gs_effect_loop(effect, "Draw")) {
				obs_source_draw(_texture, 0, 0, 0, 0, false);
			}
		}
	}

private:
	void Poll(std::stop_token stop) noexcept {
		try {
			std::shared_ptr<LiveFeed> generation;
			uint64_t observedVersion = 0;
			Clock::time_point lastValid;
			std::unique_lock lock(_configMutex);
			while (!stop.stop_requested()) {
				const auto version = _configVersion;
				if (version != observedVersion) {
					observedVersion = version;
					generation.reset();
				}
				const auto path = _path;
				lock.unlock();
				const auto manifest = path.empty() ? std::nullopt : ReadManifest(path);
				const auto now = Clock::now();
				if (manifest) {
					if (!generation || !SameFeed(generation->manifest, *manifest)) {
						generation = std::make_shared<LiveFeed>();
						generation->manifest = *manifest;
					}
					if (!generation->process) {
						generation->process.reset(OpenProcess(SYNCHRONIZE, FALSE, manifest->producerPid));
					}
					lastValid = now;
				}
				const bool available = generation && generation->IsAlive() && now - lastValid < ManifestGrace;
				lock.lock();
				if (_configVersion == version) {
					_live.store(available ? generation : nullptr);
				}
				_configChanged.wait_for(lock, stop, PollInterval, [&] { return _configVersion != version; });
			}
		} catch (...) {
			_live.store(nullptr);
		}
	}

	void ClearTexture() noexcept {
		_hasFrame = false;
		if (_texture) {
			gs_texture_destroy(_texture);
			_texture = nullptr;
		}
		_consumer.reset();
		_context.Reset();
		_device.Reset();
		_renderFeed.reset();
	}

	void Connect() {
		ComPtr<ID3D11Device1> device1;
		HRESULT status = _device.As(&device1);
		auto consumer = std::make_unique<Magpie::VnSharedTextureConsumer>();
		const auto& info = _renderFeed->manifest.texture;
		if (SUCCEEDED(status)) {
			status = consumer->Open(device1.Get(), info);
		}
		if (FAILED(status)) {
			blog(LOG_WARNING, "[vn-shared-texture] cannot connect on OBS's D3D11 adapter (0x%08lx)",
				static_cast<unsigned long>(status));
			return;
		}
		// The ordinary GS_RGBA and GS_BGRA allocate typeless backing textures.
		// The consumer requires the exact producer resource format.
		const auto format = info.format == DXGI_FORMAT_R8G8B8A8_UNORM ? GS_RGBA_UNORM : GS_BGRA_UNORM;
		_texture = gs_texture_create(info.width, info.height, format, 1, nullptr, 0);
		if (!_texture) {
			blog(LOG_WARNING, "[vn-shared-texture] cannot allocate the OBS destination texture");
			return;
		}
		_device->GetImmediateContext(&_context);
		_consumer = std::move(consumer);
	}

	std::mutex _configMutex;
	std::condition_variable_any _configChanged;
	std::wstring _path;
	uint64_t _configVersion = 0;
	std::atomic<std::shared_ptr<const LiveFeed>> _live;
	std::jthread _worker;

	// OBS owns the graphics thread and serializes graphics resource operations.
	std::shared_ptr<const LiveFeed> _renderFeed;
	ComPtr<ID3D11Device> _device;
	ComPtr<ID3D11DeviceContext> _context;
	std::unique_ptr<Magpie::VnSharedTextureConsumer> _consumer;
	gs_texture_t* _texture = nullptr;
	bool _hasFrame = false;
	bool _unsupportedGraphicsReported = false;
};

const char* GetName(void*) {
	return "VN Upscaler Shared Texture (Lab)";
}

void* Create(obs_data_t* settings, obs_source_t*) {
	try {
		return new Source(settings);
	} catch (...) {
		blog(LOG_WARNING, "[vn-shared-texture] cannot create source");
		return nullptr;
	}
}

void Destroy(void* data) {
	delete static_cast<Source*>(data);
}

void Update(void* data, obs_data_t* settings) {
	try {
		static_cast<Source*>(data)->Update(settings);
	} catch (...) {
		blog(LOG_WARNING, "[vn-shared-texture] cannot update manifest path");
	}
}

obs_properties_t* Properties(void*) {
	auto* props = obs_properties_create();
	obs_properties_add_path(props, SettingPath, "Shared texture manifest",
		OBS_PATH_FILE, "Shared texture manifests (*.vns *.txt);;All files (*.*)", nullptr);
	return props;
}

uint32_t Width(void* data) { return static_cast<Source*>(data)->Width(); }
uint32_t Height(void* data) { return static_cast<Source*>(data)->Height(); }

void Render(void* data, gs_effect_t*) {
	try {
		static_cast<Source*>(data)->Render();
	} catch (...) {
		blog(LOG_WARNING, "[vn-shared-texture] cannot render source");
	}
}

}
}

const char* obs_module_name() {
	return "VN Upscaler Shared Texture Lab";
}

const char* obs_module_description() {
	return "Reads one local same-adapter D3D11 texture for the VN Upscaler lab.";
}

bool obs_module_load() {
	obs_source_info info{};
	info.id = VnObs::SourceId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_DO_NOT_DUPLICATE;
	info.get_name = VnObs::GetName;
	info.create = VnObs::Create;
	info.destroy = VnObs::Destroy;
	info.update = VnObs::Update;
	info.get_properties = VnObs::Properties;
	info.get_width = VnObs::Width;
	info.get_height = VnObs::Height;
	info.video_render = VnObs::Render;
	obs_register_source(&info);
	return true;
}
