#include "VnTileDiff.h"

#include <d3dcompiler.h>
#include <dxgi.h>

#include <algorithm>
#include <utility>

namespace Magpie {
namespace {

using Microsoft::WRL::ComPtr;

constexpr int32_t TILE = 16;
constexpr int32_t MAX_SOURCE = 8192;

constexpr char SHADER[] = R"(
cbuffer Dimensions : register(b0) {
    uint2 Extent;
    uint TilesX;
    uint Padding;
};
Texture2D<float4> Previous : register(t0);
Texture2D<float4> Current : register(t1);
RWBuffer<uint> Changed : register(u0);

groupshared uint TileChanged;

[numthreads(8, 8, 1)]
void Main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint lane : SV_GroupIndex) {
    if (lane == 0) {
        TileChanged = 0;
    }
    GroupMemoryBarrierWithGroupSync();

    const uint2 first = group.xy * 16u + thread.xy;
    bool different = false;
    [unroll]
    for (uint y = 0; y < 16; y += 8) {
        [unroll]
        for (uint x = 0; x < 16; x += 8) {
            const uint2 p = first + uint2(x, y);
            if (all(p < Extent)) {
                different = different || any(Previous.Load(int3(p, 0)) != Current.Load(int3(p, 0)));
            }
        }
    }
    if (different) {
        InterlockedOr(TileChanged, 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0) {
        Changed[group.y * TilesX + group.x] = TileChanged;
    }
}
)";

bool ValidSize(VnDirtySize size) noexcept {
	return size.width > 0 && size.height > 0 && size.width <= MAX_SOURCE && size.height <= MAX_SOURCE;
}

}

bool VnTileDiff::Initialize(ID3D11DeviceContext* context, VnDirtySize size) noexcept {
	if (!context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || !ValidSize(size)) {
		return false;
	}

	VnTileDiff candidate;
	candidate._context = context;
	candidate._size = size;
	candidate._tilesX = (size.width + TILE - 1) / TILE;
	candidate._tilesY = (size.height + TILE - 1) / TILE;
	const UINT tileCount = candidate._tilesX * candidate._tilesY;
	context->GetDevice(&candidate._device);
	ID3D11Device* device = candidate._device.Get();

	ComPtr<ID3DBlob> program;
	if (FAILED(D3DCompile(SHADER, sizeof(SHADER) - 1, "VnTileDiff", nullptr, nullptr,
		"Main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &program, nullptr))
		|| FAILED(device->CreateComputeShader(program->GetBufferPointer(), program->GetBufferSize(),
			nullptr, &candidate._shader))) {
		return false;
	}

	const uint32_t dimensions[4]{UINT(size.width), UINT(size.height), candidate._tilesX, 0};
	D3D11_BUFFER_DESC constants{};
	constants.ByteWidth = sizeof(dimensions);
	constants.Usage = D3D11_USAGE_IMMUTABLE;
	constants.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	D3D11_SUBRESOURCE_DATA constantsData{};
	constantsData.pSysMem = dimensions;
	if (FAILED(device->CreateBuffer(&constants, &constantsData, &candidate._constants))) {
		return false;
	}

	D3D11_BUFFER_DESC buffer{};
	buffer.ByteWidth = tileCount * sizeof(uint32_t);
	buffer.Usage = D3D11_USAGE_DEFAULT;
	buffer.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	if (FAILED(device->CreateBuffer(&buffer, nullptr, &candidate._tileBuffer))) {
		return false;
	}
	D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
	view.Format = DXGI_FORMAT_R32_UINT;
	view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	view.Buffer.NumElements = tileCount;
	if (FAILED(device->CreateUnorderedAccessView(candidate._tileBuffer.Get(), &view, &candidate._tileView))) {
		return false;
	}

	buffer.Usage = D3D11_USAGE_STAGING;
	buffer.BindFlags = 0;
	buffer.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	const D3D11_QUERY_DESC query{D3D11_QUERY_EVENT, 0};
	for (auto& slot : candidate._slots) {
		if (FAILED(device->CreateBuffer(&buffer, nullptr, &slot.staging))
			|| FAILED(device->CreateQuery(&query, &slot.query))) {
			return false;
		}
	}
	*this = std::move(candidate);
	return true;
}

bool VnTileDiff::_MatchesInput(ID3D11ShaderResourceView* view) const noexcept {
	if (!view) {
		return false;
	}
	ComPtr<ID3D11Device> inputDevice;
	view->GetDevice(&inputDevice);
	if (inputDevice.Get() != _device.Get()) {
		return false;
	}
	D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
	view->GetDesc(&viewDesc);
	if (viewDesc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D
		|| viewDesc.Texture2D.MostDetailedMip != 0 || viewDesc.Texture2D.MipLevels != 1
		|| (viewDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM
			&& viewDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM)) {
		return false;
	}
	ComPtr<ID3D11Resource> resource;
	view->GetResource(&resource);
	ComPtr<ID3D11Texture2D> texture;
	if (FAILED(resource.As(&texture))) {
		return false;
	}
	D3D11_TEXTURE2D_DESC size{};
	texture->GetDesc(&size);
	return size.Width == UINT(_size.width) && size.Height == UINT(_size.height);
}

HRESULT VnTileDiff::_QueryStatus(const Slot& slot) const noexcept {
	BOOL ready = FALSE;
	const auto status = _context->GetData(slot.query.Get(), &ready, sizeof(ready),
		D3D11_ASYNC_GETDATA_DONOTFLUSH);
	return status == S_OK && !ready ? S_FALSE : status;
}

VnTileDiffSubmit VnTileDiff::Submit(
	VnDirtyFrameToken from, VnDirtyFrameToken to,
	ID3D11ShaderResourceView* previous, ID3D11ShaderResourceView* current
) noexcept {
	if (!_context || !from.generation || !from.sequence || from.generation != to.generation
		|| from.sequence >= to.sequence || !_MatchesInput(previous) || !_MatchesInput(current)) {
		return VnTileDiffSubmit::Error;
	}

	Slot* destination = nullptr;
	for (auto& slot : _slots) {
		if (slot.active && slot.from == from && slot.to == to) {
			return VnTileDiffSubmit::Queued;
		}
		if (!slot.active && !destination) {
			destination = &slot;
		}
	}
	if (!destination) {
		for (auto& slot : _slots) {
			// Only abandon pairs that this monotonic caller has moved beyond.
			if (slot.to.generation > to.generation
				|| (slot.to.generation == to.generation && slot.to.sequence >= to.sequence)) {
				continue;
			}
			const HRESULT status = _QueryStatus(slot);
			if (FAILED(status)) {
				return VnTileDiffSubmit::Error;
			}
			if (status == S_OK) {
				destination = &slot;
				break;
			}
		}
	}
	if (!destination) {
		return VnTileDiffSubmit::Busy;
	}

	ID3D11ShaderResourceView* inputs[]{previous, current};
	_context->CSSetShader(_shader.Get(), nullptr, 0);
	_context->CSSetShaderResources(0, 2, inputs);
	_context->CSSetConstantBuffers(0, 1, _constants.GetAddressOf());
	_context->CSSetUnorderedAccessViews(0, 1, _tileView.GetAddressOf(), nullptr);
	_context->Dispatch(_tilesX, _tilesY, 1);

	ID3D11ShaderResourceView* nullInputs[2]{};
	ID3D11UnorderedAccessView* nullOutput = nullptr;
	ID3D11Buffer* nullConstant = nullptr;
	_context->CSSetShaderResources(0, 2, nullInputs);
	_context->CSSetUnorderedAccessViews(0, 1, &nullOutput, nullptr);
	_context->CSSetConstantBuffers(0, 1, &nullConstant);
	_context->CSSetShader(nullptr, nullptr, 0);

	_context->CopyResource(destination->staging.Get(), _tileBuffer.Get());
	_context->End(destination->query.Get());
	destination->from = from;
	destination->to = to;
	destination->active = true;
	return VnTileDiffSubmit::Queued;
}

void VnTileDiff::_ReadRectangles(const uint32_t* changed, VnTileDiffResult& result) const noexcept {
	for (uint32_t y = 0; y < _tilesY; ++y) {
		const auto* row = changed + y * _tilesX;
		for (uint32_t x = 0; x < _tilesX;) {
			if (!row[x]) {
				++x;
				continue;
			}
			const uint32_t left = x;
			do { ++x; } while (x < _tilesX && row[x]);
			const VnDirtyRect rectangle{
				int32_t(left) * TILE, int32_t(y) * TILE,
				(std::min)(int32_t(x) * TILE, _size.width),
				(std::min)(int32_t(y + 1) * TILE, _size.height)
			};

			const auto first = result.rects.begin();
			const auto last = first + result.rectCount;
			const auto above = std::find_if(first, last, [&](VnDirtyRect existing) {
				return existing.bottom == rectangle.top
					&& existing.left == rectangle.left && existing.right == rectangle.right;
			});
			if (above != last) {
				above->bottom = rectangle.bottom;
			} else if (result.rectCount == result.rects.size()) {
				result.status = VnDirtyDamageStatus::Error;
				result.rectCount = 0;
				return;
			} else {
				result.rects[result.rectCount++] = rectangle;
			}
		}
	}
}

VnTileDiffResult VnTileDiff::Poll(VnDirtyFrameToken from, VnDirtyFrameToken to) noexcept {
	VnTileDiffResult result;
	result.from = from;
	result.to = to;
	if (!_context) {
		return result;
	}

	for (auto& slot : _slots) {
		if (!slot.active || slot.from != from || slot.to != to) {
			continue;
		}
		const HRESULT status = _QueryStatus(slot);
		if (status == S_FALSE) {
			result.status = VnDirtyDamageStatus::Pending;
			return result;
		}
		if (FAILED(status)) {
			slot.active = false;
			return result;
		}

		D3D11_MAPPED_SUBRESOURCE mapped{};
		const HRESULT map = _context->Map(slot.staging.Get(), 0, D3D11_MAP_READ,
			D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
		if (map == DXGI_ERROR_WAS_STILL_DRAWING) {
			result.status = VnDirtyDamageStatus::Pending;
			return result;
		}

		slot.active = false;
		if (SUCCEEDED(map)) {
			result.status = VnDirtyDamageStatus::Ready;
			_ReadRectangles(static_cast<const uint32_t*>(mapped.pData), result);
			_context->Unmap(slot.staging.Get(), 0);
		}
		return result;
	}
	return result;
}

}
