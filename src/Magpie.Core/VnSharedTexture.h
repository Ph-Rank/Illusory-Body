// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <string>

namespace Magpie {

struct VnSharedTextureInfo {
	std::wstring name;
	LUID adapter{};
	UINT width = 0;
	UINT height = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

enum class VnTextureTransfer { Copied, NoFrame, Failed };

// A single producer and consumer on one D3D11 adapter. Call Transfer from
// the respective immediate-context thread. Neither side waits for the other.
class VnSharedTextureProducer final {
public:
	VnSharedTextureProducer() = default;
	~VnSharedTextureProducer();
	VnSharedTextureProducer(const VnSharedTextureProducer&) = delete;
	VnSharedTextureProducer& operator=(const VnSharedTextureProducer&) = delete;

	HRESULT Create(ID3D11Device1* device, UINT width, UINT height, DXGI_FORMAT format);
	void Close() noexcept;
	const VnSharedTextureInfo& Info() const noexcept { return _info; }
	HANDLE ConsumedEvent() const noexcept { return _consumed; }
	VnTextureTransfer Publish(ID3D11DeviceContext* context, ID3D11Texture2D* source) noexcept;

private:
	VnSharedTextureInfo _info;
	HANDLE _handle = nullptr;
	HANDLE _consumed = nullptr;
	HANDLE _ready = nullptr;
	Microsoft::WRL::ComPtr<ID3D11Device> _device;
	Microsoft::WRL::ComPtr<ID3D11Texture2D> _texture;
	Microsoft::WRL::ComPtr<IDXGIKeyedMutex> _mutex;
};

class VnSharedTextureConsumer final {
public:
	VnSharedTextureConsumer() = default;
	~VnSharedTextureConsumer();
	VnSharedTextureConsumer(const VnSharedTextureConsumer&) = delete;
	VnSharedTextureConsumer& operator=(const VnSharedTextureConsumer&) = delete;

	HRESULT Open(ID3D11Device1* device, const VnSharedTextureInfo& info) noexcept;
	VnTextureTransfer Read(ID3D11DeviceContext* context, ID3D11Texture2D* destination) noexcept;
	// Optional auto-reset wakeup for a worker. Read still checks the keyed mutex.
	HANDLE ReadyEvent() const noexcept { return _ready; }

private:
	HANDLE _consumed = nullptr;
	HANDLE _ready = nullptr;
	Microsoft::WRL::ComPtr<ID3D11Device> _device;
	Microsoft::WRL::ComPtr<ID3D11Texture2D> _texture;
	Microsoft::WRL::ComPtr<IDXGIKeyedMutex> _mutex;
};

HRESULT VnTextureAdapter(ID3D11Device* device, LUID& adapter) noexcept;

// Holds a newly created file for the entire opt-in export session. Readers
// open it with FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE.
class VnSharedTextureManifest final {
public:
	VnSharedTextureManifest() = default;
	~VnSharedTextureManifest();
	VnSharedTextureManifest(const VnSharedTextureManifest&) = delete;
	VnSharedTextureManifest& operator=(const VnSharedTextureManifest&) = delete;

	HRESULT Create(const wchar_t* path) noexcept;
	HRESULT Write(const VnSharedTextureInfo& info);
	void Clear() noexcept;

private:
	HANDLE _file = INVALID_HANDLE_VALUE;
};

HRESULT VnReadSharedTextureManifest(const wchar_t* path, VnSharedTextureInfo& info, DWORD& producerPid) noexcept;

}
