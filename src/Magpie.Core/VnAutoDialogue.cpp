// SPDX-License-Identifier: GPL-3.0-only
#include "VnAutoDialogue.h"
#include "VnIndirectState.h"
#include "shaders/VnDialogueMaskCS.h"
#include "shaders/VnDialogueResolveCS.h"
#include "shaders/VnDialogueCompositeCS.h"

#include <algorithm>

namespace Magpie {
using Microsoft::WRL::ComPtr;

HRESULT VnAutoDialogue::Initialize(ID3D11DeviceContext* context, ID3D11Texture2D* original,
	ID3D11Texture2D* enhanced, ID3D11Texture2D* workingImage, bool allowIndirect) noexcept {
	D3D11_TEXTURE2D_DESC source{}, target{};
	original->GetDesc(&source);
	enhanced->GetDesc(&target);
	if (target.Width < source.Width || target.Height < source.Height) return S_FALSE;
	if ((source.Format != DXGI_FORMAT_R8G8B8A8_UNORM && source.Format != DXGI_FORMAT_B8G8R8A8_UNORM) ||
		target.Format != DXGI_FORMAT_R8G8B8A8_UNORM || source.SampleDesc.Count != 1 || target.SampleDesc.Count != 1)
		return S_FALSE;

	_context = context;
	ComPtr<ID3D11Device> device;
	context->GetDevice(&device);
	const UINT stride = (std::max)(1u, (source.Height + 720) / 1440);
	const UINT maskWidth = (source.Width + 16 * stride - 1) / (16 * stride);
	const UINT maskHeight = (source.Height + 16 * stride - 1) / (16 * stride);
	_tilesX = (maskWidth + 1) / 2;
	_tilesY = (maskHeight + 1) / 2;
	_resolveX = (maskWidth + 7) / 8;
	_resolveY = (maskHeight + 7) / 8;
	_outputX = (target.Width + 7) / 8;
	_outputY = (target.Height + 7) / 8;
	const bool integerZoom = target.Width % source.Width == 0 && target.Height % source.Height == 0;
	const UINT flags = (workingImage ? 1u : 0u) | (integerZoom ? 2u : 0u);
	UINT geometry[]{source.Width, source.Height, target.Width, target.Height, _tilesX, _tilesY, stride, flags};
	D3D11_SUBRESOURCE_DATA data{.pSysMem = geometry};
	D3D11_BUFFER_DESC buffer{.ByteWidth = sizeof(geometry), .Usage = D3D11_USAGE_IMMUTABLE,
		.BindFlags = D3D11_BIND_CONSTANT_BUFFER};
	D3D11_TEXTURE2D_DESC grid{.Width = _tilesX, .Height = _tilesY, .MipLevels = 1, .ArraySize = 4,
		.Format = DXGI_FORMAT_R32_FLOAT, .SampleDesc = {1, 0}, .Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS};
	ComPtr<ID3D11Texture2D> fragments, mask;
	HRESULT hr = device->CreateTexture2D(&grid, nullptr, &fragments);
	if (FAILED(hr)) return hr;
	grid.Width = maskWidth;
	grid.Height = maskHeight;
	grid.ArraySize = 1;
	if (FAILED(hr = device->CreateTexture2D(&grid, nullptr, &mask))) return hr;
	const D3D11_SAMPLER_DESC linear{.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT,
		.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP, .AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
		.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP, .MaxAnisotropy = 1, .ComparisonFunc = D3D11_COMPARISON_NEVER,
		.MaxLOD = D3D11_FLOAT32_MAX};
	if (FAILED(hr = device->CreateSamplerState(&linear, &_linear))) return hr;
	if (workingImage && FAILED(hr = device->CreateShaderResourceView(workingImage, nullptr, &_working))) return hr;
	// The effect chain owns and may incrementally update its texture. Always
	// composite into a different resource so an old text line cannot persist.
	grid.Width = target.Width;
	grid.Height = target.Height;
	grid.Format = target.Format;
	if (FAILED(hr = device->CreateTexture2D(&grid, nullptr, &_output)) ||
		FAILED(hr = device->CreateShaderResourceView(original, nullptr, &_source)) ||
		FAILED(hr = device->CreateShaderResourceView(enhanced, nullptr, &_enhanced)) ||
		FAILED(hr = device->CreateShaderResourceView(fragments.Get(), nullptr, &_fragments)) ||
		FAILED(hr = device->CreateUnorderedAccessView(fragments.Get(), nullptr, &_writeFragments)) ||
		FAILED(hr = device->CreateShaderResourceView(mask.Get(), nullptr, &_mask)) ||
		FAILED(hr = device->CreateUnorderedAccessView(mask.Get(), nullptr, &_writeMask)) ||
		FAILED(hr = device->CreateUnorderedAccessView(_output.Get(), nullptr, &_writeOutput)) ||
		FAILED(hr = device->CreateBuffer(&buffer, &data, &_geometry)) ||
		FAILED(hr = device->CreateComputeShader(VnDialogueMaskCS, sizeof(VnDialogueMaskCS), nullptr, &_classify)) ||
		FAILED(hr = device->CreateComputeShader(VnDialogueResolveCS, sizeof(VnDialogueResolveCS), nullptr, &_resolve)) ||
		FAILED(hr = device->CreateComputeShader(VnDialogueCompositeCS, sizeof(VnDialogueCompositeCS), nullptr, &_composite)))
		return hr;
	if (allowIndirect && !workingImage) {
		geometry[7] |= 4u;
		// Full rendering remains available if the optional constants cannot be allocated.
		device->CreateBuffer(&buffer, &data, &_regionGeometry);
	}
	return S_OK;
}

ID3D11Texture2D* VnAutoDialogue::Draw(const VnIndirectState* changes) const noexcept {
	const bool regional = _regionGeometry && changes && changes->PlansDialogue();
	auto dispatch = [&](UINT pass, UINT x, UINT y, UINT z) {
		if (regional) {
			_context->DispatchIndirect(changes->Arguments(), (changes->DialogueFirstPass() + pass) * 3u * sizeof(UINT));
		} else {
			_context->Dispatch(x, y, z);
		}
	};
	ID3D11UnorderedAccessView* empty = nullptr;
	ID3D11ShaderResourceView* emptyViews[5]{};
	ID3D11ShaderResourceView* origins = regional ? changes->DialogueOrigins() : nullptr;
	_context->CSSetShaderResources(4, 1, &origins);
	_context->CSSetConstantBuffers(0, 1, regional ? _regionGeometry.GetAddressOf() : _geometry.GetAddressOf());
	_context->CSSetShaderResources(0, 1, _source.GetAddressOf());
	_context->CSSetUnorderedAccessViews(0, 1, _writeFragments.GetAddressOf(), nullptr);
	_context->CSSetShader(_classify.Get(), nullptr, 0);
	dispatch(0, _tilesX, _tilesY, 4);
	_context->CSSetUnorderedAccessViews(0, 1, &empty, nullptr);
	_context->CSSetShaderResources(0, 1, _fragments.GetAddressOf());
	_context->CSSetUnorderedAccessViews(0, 1, _writeMask.GetAddressOf(), nullptr);
	_context->CSSetShader(_resolve.Get(), nullptr, 0);
	dispatch(1, _resolveX, _resolveY, 1);
	_context->CSSetUnorderedAccessViews(0, 1, &empty, nullptr);
	ID3D11ShaderResourceView* inputs[]{_source.Get(), _enhanced.Get(), _mask.Get(), _working.Get()};
	_context->CSSetShaderResources(0, 4, inputs);
	_context->CSSetSamplers(0, 1, _linear.GetAddressOf());
	_context->CSSetUnorderedAccessViews(0, 1, _writeOutput.GetAddressOf(), nullptr);
	_context->CSSetShader(_composite.Get(), nullptr, 0);
	dispatch(2, _outputX, _outputY, 1);
	_context->CSSetUnorderedAccessViews(0, 1, &empty, nullptr);
	_context->CSSetShaderResources(0, 5, emptyViews);
	return _output.Get();
}

}
