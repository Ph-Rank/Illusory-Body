// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "VnHybridStage.h"
#include "DeviceResources.h"
#include "DirectXHelper.h"
#include "EffectsProfiler.h"
#include "Logger.h"
#include "ScalingOptions.h"
#include "VnHybridCompositeShader.h"

#include <d3dcompiler.h>
#include <cmath>

namespace Magpie {
namespace {

constexpr UINT CuNNySourceHalo = 6;

struct alignas(16) CompositeGeometry {
	std::array<UINT, 4> core;
	std::array<UINT, 4> paint;
	std::array<UINT, 2> cropOrigin;
	float feather;
	uint32_t padding = 0;
};
static_assert(sizeof(CompositeGeometry) == 48);

UINT FirstCenter(float normalized, UINT pixels) noexcept {
	return UINT(std::ceil(double(normalized) * pixels - 0.5));
}

D3D11_BOX Extend(D3D11_BOX box, UINT margin, UINT width, UINT height) noexcept {
	box.left -= std::min(box.left, margin);
	box.top -= std::min(box.top, margin);
	box.right = std::min(box.right + margin, width);
	box.bottom = std::min(box.bottom + margin, height);
	return box;
}

bool IsTexture2D(const D3D11_TEXTURE2D_DESC& desc) noexcept {
	return desc.Width && desc.Height && desc.ArraySize == 1 && desc.MipLevels == 1 && desc.SampleDesc.Count == 1;
}

}

bool VnHybridStage::Initialize(DeviceResources& resources, ID3D11Texture2D* source, ID3D11Texture2D* art,
	const EffectDesc& detail, std::string_view verifiedDigest, const VnHybridRegion& region) noexcept {
	const auto& bounds = region.bounds;
	if (!source || !art || source == art || (detail.flags & EffectFlags::UseDynamic) ||
		!std::ranges::all_of(bounds, [](float v) { return std::isfinite(v) && v >= 0.0f && v <= 1.0f; }) ||
		!std::isfinite(region.feather) || region.feather < 0.0f || region.feather > 64.0f) {
		return false;
	}
	D3D11_TEXTURE2D_DESC sourceFormat{}, artFormat{};
	source->GetDesc(&sourceFormat);
	art->GetDesc(&artFormat);
	if (!IsTexture2D(sourceFormat) || !IsTexture2D(artFormat) ||
		(sourceFormat.Format != DXGI_FORMAT_B8G8R8A8_UNORM && sourceFormat.Format != DXGI_FORMAT_R8G8B8A8_UNORM) ||
		artFormat.Format != DXGI_FORMAT_R8G8B8A8_UNORM || !(artFormat.BindFlags & D3D11_BIND_UNORDERED_ACCESS) ||
		artFormat.Width != 2 * sourceFormat.Width || artFormat.Height != 2 * sourceFormat.Height) {
		return false;
	}
	const D3D11_BOX core{
		.left = FirstCenter(bounds[0], sourceFormat.Width), .top = FirstCenter(bounds[1], sourceFormat.Height),
		.right = FirstCenter(bounds[2], sourceFormat.Width), .bottom = FirstCenter(bounds[3], sourceFormat.Height), .back = 1
	};
	if (core.left >= core.right || core.top >= core.bottom) {
		return false;
	}
	const D3D11_BOX paint = Extend(core, UINT(std::ceil(region.feather)), sourceFormat.Width, sourceFormat.Height);
	_cropBox = Extend(paint, CuNNySourceHalo, sourceFormat.Width, sourceFormat.Height);
	_paintBox = { .left = 2 * paint.left, .top = 2 * paint.top, .right = 2 * paint.right, .bottom = 2 * paint.bottom, .back = 1 };
	const auto paintWidth = _paintBox.right - _paintBox.left;
	const auto paintHeight = _paintBox.bottom - _paintBox.top;

	ID3D11Device5* device = resources.GetD3DDevice();
	_crop = DirectXHelper::CreateTexture2D(device, sourceFormat.Format, _cropBox.right - _cropBox.left,
		_cropBox.bottom - _cropBox.top, D3D11_BIND_SHADER_RESOURCE);
	if (!_crop) {
		return false;
	}
	_descriptors.Initialize(device);
	ID3D11Texture2D* detailOutput = _crop.get();
	const EffectOption detailOption{ .name = detail.name };
	if (!_detail.Initialize(detail, detailOption, resources, _descriptors, &detailOutput)) {
		return false;
	}
	D3D11_TEXTURE2D_DESC detailFormat{};
	detailOutput->GetDesc(&detailFormat);
	if (!IsTexture2D(detailFormat) || detailFormat.Format != artFormat.Format ||
		detailFormat.Width != 2 * (_cropBox.right - _cropBox.left) || detailFormat.Height != 2 * (_cropBox.bottom - _cropBox.top)) {
		return false;
	}
	_inputs[0] = _descriptors.GetShaderResourceView(detailOutput);
	_output = _descriptors.GetUnorderedAccessView(art);
	if (region.feather > 0.0f) {
		_artPatch = DirectXHelper::CreateTexture2D(device, artFormat.Format, paintWidth, paintHeight, D3D11_BIND_SHADER_RESOURCE);
		if (!_artPatch || !(_inputs[1] = _descriptors.GetShaderResourceView(_artPatch.get()))) {
			return false;
		}
	}
	if (!_inputs[0] || !_output) {
		return false;
	}

	const CompositeGeometry geometry{{ core.left, core.top, core.right, core.bottom },
		{ _paintBox.left, _paintBox.top, paintWidth, paintHeight }, { _cropBox.left, _cropBox.top }, region.feather};
	const D3D11_BUFFER_DESC constantDesc{ .ByteWidth = sizeof(CompositeGeometry),
		.Usage = D3D11_USAGE_IMMUTABLE, .BindFlags = D3D11_BIND_CONSTANT_BUFFER };
	const D3D11_SUBRESOURCE_DATA data{ .pSysMem = &geometry };
	HRESULT result = device->CreateBuffer(&constantDesc, &data, _geometry.put());
	if (FAILED(result)) {
		Logger::Get().ComError("Create hybrid dialogue constants", result);
		return false;
	}
	winrt::com_ptr<ID3DBlob> code;
	result = D3DCompile(VN_HYBRID_COMPOSITE_SHADER.data(), VN_HYBRID_COMPOSITE_SHADER.size(), "VnHybridComposite",
		nullptr, nullptr, "Main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS, 0, code.put(), nullptr);
	if (FAILED(result)) {
		Logger::Get().ComError("Compile hybrid dialogue composition", result);
		return false;
	}
	result = device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, _composite.put());
	if (FAILED(result)) {
		Logger::Get().ComError("Create hybrid dialogue composition", result);
		return false;
	}
	_dispatch = { LONG((paintWidth + 7) / 8), LONG((paintHeight + 7) / 8) };
	_source.copy_from(source);
	_art.copy_from(art);
	_context = resources.GetD3DDC();
	if (_detail.SupportsVnIndirect()) {
		const VnDirtySize detailSize{int32_t(detailFormat.Width), int32_t(detailFormat.Height)};
		const VnDirtyGraph graph{
			.cunnySourceSha256 = verifiedDigest,
			.magpieFxVersion = 4,
			.source = {detailSize.width / 2, detailSize.height / 2},
			.cunnyOutput = detailSize,
			.finalOutput = detailSize,
			.indirectDispatchABI = VnDirtyGraph::IndirectDispatchABI,
		};
		auto state = std::make_unique<VnIndirectState>();
		if (state->Initialize(_context, _crop.get(), graph)) {
			_detailRegions = std::move(state);
			Logger::Get().Info("Enabled GPU-owned regions for hybrid dialogue");
		} else {
			Logger::Get().Warn("GPU-owned regions unavailable for hybrid dialogue; drawing the full crop");
		}
	}
	Logger::Get().Info(fmt::format("Hybrid dialogue active, source {}x{}, CuNNy crop {}x{}, region {},{},{},{}",
		sourceFormat.Width, sourceFormat.Height, _cropBox.right - _cropBox.left, _cropBox.bottom - _cropBox.top,
		core.left, core.top, core.right, core.bottom));
	return true;
}

void VnHybridStage::Draw(bool forceFull) noexcept {
	_context->CopySubresourceRegion(_crop.get(), 0, 0, 0, 0, _source.get(), 0, &_cropBox);
	if (_artPatch) {
		_context->CopySubresourceRegion(_artPatch.get(), 0, 0, 0, 0, _art.get(), 0, &_paintBox);
	}
	const bool reused = _detailRegions && !forceFull && _detailRegions->Plan() &&
		_detail.DrawIndirect(_detailRegions->Arguments(), _detailRegions->Origins(), 0);
	if (!reused) {
		EffectsProfiler unprofiledDetail;
		_detail.Draw(unprofiledDetail);
	}
	if (_detailRegions) {
		_detailRegions->Commit();
	}

	_context->CSSetShader(_composite.get(), nullptr, 0);
	ID3D11Buffer* constants = _geometry.get();
	_context->CSSetConstantBuffers(0, 1, &constants);
	_context->CSSetShaderResources(0, UINT(_inputs.size()), _inputs.data());
	_context->CSSetUnorderedAccessViews(0, 1, &_output, nullptr);
	_context->Dispatch(UINT(_dispatch.cx), UINT(_dispatch.cy), 1);

	const std::array<ID3D11ShaderResourceView*, 2> noInputs{};
	ID3D11UnorderedAccessView* noOutput = nullptr;
	_context->CSSetUnorderedAccessViews(0, 1, &noOutput, nullptr);
	_context->CSSetShaderResources(0, UINT(noInputs.size()), noInputs.data());
}

}
