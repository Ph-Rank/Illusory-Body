// SPDX-License-Identifier: GPL-3.0-only

#include "VnBitmapStage.h"
#include "VnBitmapStageShader.h"
#include "VnDirtyRegions.h"

#include <d3dcompiler.h>

#include <cmath>
#include <utility>

namespace Magpie {
namespace {

using Microsoft::WRL::ComPtr;

struct alignas(16) BitmapConstants {
	UINT sourceLeft;
	UINT sourceTop;
	UINT width;
	UINT height;
	UINT integerScale;
	UINT padding[3]{};
};

struct alignas(16) BitmapCellConstants {
	UINT sourceLeft;
	UINT sourceTop;
	UINT fittedLeft;
	UINT fittedTop;
	UINT cellsWide;
	UINT cellsHigh;
	UINT padding[2]{};
};

static_assert(sizeof(BitmapConstants) == 32);
static_assert(sizeof(BitmapCellConstants) == 32);

bool IsRange(float first, float last) noexcept {
	return std::isfinite(first) && std::isfinite(last)
		&& first >= 0.0f && last <= 1.0f && first < last;
}

UINT FirstCenter(float normalized, UINT pixels) noexcept {
	// Valid normalized endpoints stay in [0, pixels] after rounding.
	return UINT(std::ceil(double(normalized) * pixels - 0.5));
}

bool IsSingleImage(const D3D11_TEXTURE2D_DESC& desc) noexcept {
	return desc.ArraySize == 1 && desc.MipLevels == 1 && desc.SampleDesc.Count == 1;
}

bool HasDevice(ID3D11DeviceChild* child, ID3D11Device* expected) noexcept {
	ComPtr<ID3D11Device> device;
	child->GetDevice(&device);
	return device.Get() == expected;
}

HRESULT CompileEffective(ID3D11Device* device, const char* entry, ID3D11ComputeShader** shader) noexcept {
	ComPtr<ID3DBlob> code;
	const HRESULT result = D3DCompile(VN_BITMAP_EFFECTIVE_SHADER.data(), VN_BITMAP_EFFECTIVE_SHADER.size(),
		"VnBitmapEffective", nullptr, nullptr, entry, "cs_5_0",
		D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS, 0, &code, nullptr);
	return FAILED(result) ? result :
		device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, shader);
}

}

HRESULT VnBitmapStage::Initialize(
	ID3D11DeviceContext* context,
	ID3D11Texture2D* original,
	ID3D11Texture2D* fitted,
	std::string_view verifiedBicubicSourceSha256,
	VnBitmapRegion region
) noexcept {
	*this = VnBitmapStage{};
	if (!context || !original || !fitted || original == fitted
		|| context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE
		|| verifiedBicubicSourceSha256 != VnDirtyGraph::BicubicSourceSha256
		|| !IsRange(region.left, region.right) || !IsRange(region.top, region.bottom)) {
		return S_FALSE;
	}
	D3D11_TEXTURE2D_DESC source{};
	D3D11_TEXTURE2D_DESC target{};
	original->GetDesc(&source);
	fitted->GetDesc(&target);
	if (!IsSingleImage(source) || !IsSingleImage(target)
		|| !(source.BindFlags & D3D11_BIND_SHADER_RESOURCE)
		|| !(target.BindFlags & D3D11_BIND_UNORDERED_ACCESS)
		|| (source.Format != DXGI_FORMAT_B8G8R8A8_UNORM && source.Format != DXGI_FORMAT_R8G8B8A8_UNORM)
		|| target.Format != DXGI_FORMAT_R8G8B8A8_UNORM) {
		return S_FALSE;
	}
	const UINT scale = target.Width / source.Width;
	if ((scale != 2 && scale != 3) || target.Width != source.Width * scale
		|| target.Height != source.Height * scale) {
		return S_FALSE;
	}

	const UINT left = FirstCenter(region.left, source.Width);
	const UINT top = FirstCenter(region.top, source.Height);
	const UINT right = FirstCenter(region.right, source.Width);
	const UINT bottom = FirstCenter(region.bottom, source.Height);
	if (left >= right || top >= bottom) {
		return S_FALSE;
	}
	const BitmapConstants regionConstants{left, top, (right - left) * scale,
		(bottom - top) * scale, scale};

	ComPtr<ID3D11Device> device;
	context->GetDevice(&device);
	if (!HasDevice(original, device.Get()) || !HasDevice(fitted, device.Get())) {
		return S_FALSE;
	}
	VnBitmapStage candidate;
	HRESULT result = device->CreateShaderResourceView(original, nullptr, &candidate._original);
	if (FAILED(result)) {
		return result;
	}
	result = device->CreateUnorderedAccessView(fitted, nullptr, &candidate._fitted);
	if (FAILED(result)) {
		return result;
	}
	const D3D11_BUFFER_DESC buffer{.ByteWidth = sizeof(BitmapConstants),
		.Usage = D3D11_USAGE_IMMUTABLE, .BindFlags = D3D11_BIND_CONSTANT_BUFFER};
	const D3D11_SUBRESOURCE_DATA initial{.pSysMem = &regionConstants};
	result = device->CreateBuffer(&buffer, &initial, &candidate._constants);
	if (FAILED(result)) {
		return result;
	}
	ComPtr<ID3DBlob> code;
	result = D3DCompile(VN_BITMAP_STAGE_SHADER.data(), VN_BITMAP_STAGE_SHADER.size(),
		"VnBitmapStage", nullptr, nullptr, "Main", "cs_5_0",
		D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS, 0, &code, nullptr);
	if (FAILED(result)) {
		return result;
	}
	result = device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr,
		&candidate._shader);
	if (FAILED(result)) {
		return result;
	}
	candidate._groupsX = (regionConstants.width + 15) / 16;
	candidate._groupsY = (regionConstants.height + 15) / 16;
	candidate._context = context;
	*this = std::move(candidate);
	return S_OK;
}

HRESULT VnBitmapStage::InitializeEffective2x(
	ID3D11DeviceContext* context,
	ID3D11Texture2D* original,
	ID3D11Texture2D* fitted,
	std::string_view verifiedBicubicSourceSha256,
	VnBitmapRegion region,
	VnBitmapGridOrigin gridOrigin
) noexcept {
	*this = VnBitmapStage{};
	if (!context || !original || !fitted || original == fitted
		|| context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE
		|| verifiedBicubicSourceSha256 != VnDirtyGraph::BicubicSourceSha256
		|| !IsRange(region.left, region.right) || !IsRange(region.top, region.bottom)
		|| gridOrigin.phaseX > 1 || gridOrigin.phaseY > 1
		|| ((gridOrigin.phaseX ^ gridOrigin.cropLeft) & 1u)
		|| ((gridOrigin.phaseY ^ gridOrigin.cropTop) & 1u)) {
		return S_FALSE;
	}
	D3D11_TEXTURE2D_DESC source{}, target{};
	original->GetDesc(&source);
	fitted->GetDesc(&target);
	if (!IsSingleImage(source) || !IsSingleImage(target)
		|| !(source.BindFlags & D3D11_BIND_SHADER_RESOURCE)
		|| !(target.BindFlags & D3D11_BIND_UNORDERED_ACCESS)
		|| (source.Format != DXGI_FORMAT_B8G8R8A8_UNORM && source.Format != DXGI_FORMAT_R8G8B8A8_UNORM)
		|| target.Format != DXGI_FORMAT_R8G8B8A8_UNORM
		|| source.Width * 3 != target.Width * 2 || source.Height * 3 != target.Height * 2) {
		return S_FALSE;
	}
	const UINT left = (FirstCenter(region.left, source.Width) + 1) & ~1u;
	const UINT top = (FirstCenter(region.top, source.Height) + 1) & ~1u;
	const UINT right = FirstCenter(region.right, source.Width) & ~1u;
	const UINT bottom = FirstCenter(region.bottom, source.Height) & ~1u;
	if (left >= right || top >= bottom) {
		return S_FALSE;
	}
	const BitmapCellConstants geometry{left, top, left * 3 / 2, top * 3 / 2,
		(right - left) / 2, (bottom - top) / 2};
	ComPtr<ID3D11Device> device;
	context->GetDevice(&device);
	if (!HasDevice(original, device.Get()) || !HasDevice(fitted, device.Get())) {
		return S_FALSE;
	}
	VnBitmapStage candidate;
	HRESULT result = device->CreateShaderResourceView(original, nullptr, &candidate._original);
	if (FAILED(result)) {
		return result;
	}
	result = device->CreateUnorderedAccessView(fitted, nullptr, &candidate._fitted);
	if (FAILED(result)) {
		return result;
	}
	const D3D11_BUFFER_DESC constants{
		.ByteWidth = sizeof(BitmapCellConstants), .Usage = D3D11_USAGE_IMMUTABLE,
		.BindFlags = D3D11_BIND_CONSTANT_BUFFER};
	const D3D11_SUBRESOURCE_DATA initial{.pSysMem = &geometry};
	result = device->CreateBuffer(&constants, &initial, &candidate._constants);
	if (FAILED(result)) {
		return result;
	}
	const D3D11_BUFFER_DESC criteria{.ByteWidth = 16, .Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE};
	ComPtr<ID3D11Buffer> values;
	result = device->CreateBuffer(&criteria, nullptr, &values);
	if (FAILED(result)) {
		return result;
	}
	D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.Format = DXGI_FORMAT_R32_UINT;
	srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	srv.Buffer.NumElements = 4;
	D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
	uav.Format = DXGI_FORMAT_R32_UINT;
	uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	uav.Buffer.NumElements = 4;
	result = device->CreateShaderResourceView(values.Get(), &srv, &candidate._checked);
	if (FAILED(result)) {
		return result;
	}
	result = device->CreateUnorderedAccessView(values.Get(), &uav, &candidate._checking);
	if (FAILED(result)) {
		return result;
	}
	result = CompileEffective(device.Get(), "Validate", &candidate._validate);
	if (FAILED(result)) {
		return result;
	}
	result = CompileEffective(device.Get(), "Paint", &candidate._shader);
	if (FAILED(result)) {
		return result;
	}
	candidate._groupsX = (geometry.cellsWide + 7) / 8;
	candidate._groupsY = (geometry.cellsHigh + 7) / 8;
	candidate._context = context;
	*this = std::move(candidate);
	return S_OK;
}

void VnBitmapStage::DrawAfterFullFit() const noexcept {
	if (!IsReady()) {
		return;
	}
	if (_validate) {
		_DrawEffective();
		return;
	}
	_context->CSSetShader(_shader.Get(), nullptr, 0);
	_context->CSSetConstantBuffers(0, 1, _constants.GetAddressOf());
	_context->CSSetShaderResources(0, 1, _original.GetAddressOf());
	_context->CSSetUnorderedAccessViews(0, 1, _fitted.GetAddressOf(), nullptr);
	_context->Dispatch(_groupsX, _groupsY, 1);

	ID3D11ShaderResourceView* nullSource = nullptr;
	ID3D11UnorderedAccessView* nullOutput = nullptr;
	ID3D11Buffer* nullConstants = nullptr;
	_context->CSSetShaderResources(0, 1, &nullSource);
	_context->CSSetUnorderedAccessViews(0, 1, &nullOutput, nullptr);
	_context->CSSetConstantBuffers(0, 1, &nullConstants);
	_context->CSSetShader(nullptr, nullptr, 0);
}

void VnBitmapStage::_DrawEffective() const noexcept {
	const UINT clear[4]{};
	ID3D11UnorderedAccessView* nullUav = nullptr;
	ID3D11ShaderResourceView* nullSrv[2]{};
	ID3D11Buffer* nullConstants = nullptr;

	_context->ClearUnorderedAccessViewUint(_checking.Get(), clear);
	_context->CSSetShader(_validate.Get(), nullptr, 0);
	_context->CSSetConstantBuffers(0, 1, _constants.GetAddressOf());
	_context->CSSetShaderResources(0, 1, _original.GetAddressOf());
	_context->CSSetUnorderedAccessViews(0, 1, _checking.GetAddressOf(), nullptr);
	_context->Dispatch(_groupsX, _groupsY, 1);
	_context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
	_context->CSSetShader(_shader.Get(), nullptr, 0);
	_context->CSSetShaderResources(1, 1, _checked.GetAddressOf());
	_context->CSSetUnorderedAccessViews(1, 1, _fitted.GetAddressOf(), nullptr);
	_context->Dispatch(_groupsX, _groupsY, 1);
	_context->CSSetUnorderedAccessViews(1, 1, &nullUav, nullptr);
	_context->CSSetShaderResources(0, 2, nullSrv);
	_context->CSSetConstantBuffers(0, 1, &nullConstants);
	_context->CSSetShader(nullptr, nullptr, 0);
}

}
