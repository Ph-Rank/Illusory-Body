// SPDX-License-Identifier: GPL-3.0-only

#include "pch.h"
#include "VnIndirectState.h"
#include "FrameSourceBase.h"
#include "VnAnimeModel.h"
#include "VnAutoDialogue.h"
#include "VnSamplingRestore.h"
#include "EffectDrawer.h"
#include "EffectsProfiler.h"
#include "Logger.h"
#include "shaders/VnProbeTilesCS.h"
#include "shaders/VnCompareTilesCS.h"
#include "shaders/VnPlanArtworkCS.h"
#include "shaders/VnPlanArtworkTextCS.h"

#include <span>
#include <utility>

namespace Magpie {
namespace {

using Microsoft::WRL::ComPtr;

bool Check(HRESULT status, const char* operation) noexcept {
	if (FAILED(status)) {
		Logger::Get().ComError(operation, status);
		return false;
	}
	return true;
}

// Matches the 4x4 grid of rectangles and the final dense flag in VnRegionGeometry.hlsli.
constexpr uint32_t ComparisonWords = 16u * 4u + 1u;

bool CreateShader(ID3D11Device* device, std::span<const BYTE> code, ID3D11ComputeShader** out) noexcept {
	return Check(device->CreateComputeShader(code.data(), code.size(), nullptr, out), "Create VN GPU plan shader");
}

}

bool VnIndirectState::_CreatePlanBuffer(ID3D11Device* device, UINT bytes, bool raw, bool arguments,
	PlanBuffer& buffer) noexcept {
	D3D11_BUFFER_DESC desc{};
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	if (!arguments) {
		desc.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
	}
	desc.ByteWidth = bytes;
	desc.MiscFlags = raw ? D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS : 0;
	if (arguments) {
		desc.MiscFlags |= D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
	}
	if (!Check(device->CreateBuffer(&desc, nullptr, &buffer.resource), "Create VN GPU plan buffer")) {
		return false;
	}

	const DXGI_FORMAT viewFormat = raw ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R32_UINT;
	if (!arguments) {
		D3D11_SHADER_RESOURCE_VIEW_DESC read{};
		read.ViewDimension = raw ? D3D11_SRV_DIMENSION_BUFFEREX : D3D11_SRV_DIMENSION_BUFFER;
		read.Format = viewFormat;
		if (raw) {
			read.BufferEx.NumElements = bytes / 4;
			read.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
		} else {
			read.Buffer.NumElements = bytes / 4;
		}
		if (!Check(device->CreateShaderResourceView(buffer.resource.Get(), &read, &buffer.read),
			"Create VN GPU plan SRV")) {
			return false;
		}
	}

	D3D11_UNORDERED_ACCESS_VIEW_DESC write{};
	write.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	write.Format = viewFormat;
	write.Buffer.NumElements = bytes / 4;
	write.Buffer.Flags = raw ? D3D11_BUFFER_UAV_FLAG_RAW : 0;
	return Check(device->CreateUnorderedAccessView(buffer.resource.Get(), &write, &buffer.write),
		"Create VN GPU plan UAV");
}

bool VnIndirectState::Initialize(
	ID3D11DeviceContext* context, ID3D11Texture2D* source, const VnDirtyGraph& graph, bool planDialogue
) noexcept {
	if (!context || !source || !IsCanonicalVnIndirectGraph(graph)
		|| context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
		return false;
	}

	const bool hasFit = !graph.bicubicSourceSha256.empty();
	const bool plansDialogue = planDialogue && hasFit &&
		graph.finalOutput.width >= graph.source.width && graph.finalOutput.height >= graph.source.height;
	return _Initialize(context, source, graph.source, graph.finalOutput, hasFit, plansDialogue, 0);
}

bool VnIndirectState::InitializeAnime4K(
	ID3D11DeviceContext* context, std::span<const EffectDrawer> drawers,
	std::string_view verifiedModel, std::string_view verifiedFit, bool planDialogue
) noexcept {
	if (!context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE ||
		drawers.empty() || drawers.size() > 2 || !drawers.front().SupportsVnIndirect()) return false;
	const auto& model = drawers.front();
	const UINT passes = model.PassCount();
	bool recognized = false;
	for (const auto& candidate : VnAnimeModels) {
		if (candidate.sha256 == verifiedModel && candidate.passes == passes) recognized = true;
	}
	if (!recognized) return false;

	// The planner must compare the actual network input, including any
	// sampling-grid recovery. An unverified fit remains a full-frame draw.
	auto* input = model.GetTexture(0);
	D3D11_TEXTURE2D_DESC src{}, dst{};
	input->GetDesc(&src);
	model.GetOutputTexture()->GetDesc(&dst);
	if (dst.Width != 2 * src.Width || dst.Height != 2 * src.Height) return false;
	UINT fitPasses = 0;
	if (drawers.size() == 2) {
		const auto& fit = drawers.back();
		if (fit.GetTexture(0) != model.GetOutputTexture()) return false;
		if (fit.SupportsVnIndirect() &&
			((verifiedFit == VnDirtyGraph::BicubicSourceSha256 && fit.PassCount() == 1) ||
			(verifiedFit == VnDirtyGraph::OutputFitSourceSha256 && fit.PassCount() == 2))) {
			fitPasses = fit.PassCount();
			fit.GetOutputTexture()->GetDesc(&dst);
		} else {
			planDialogue = false;
		}
	}
	const bool ink = planDialogue && dst.Width >= src.Width && dst.Height >= src.Height;
	return _Initialize(context, input, {int(src.Width), int(src.Height)}, {int(dst.Width), int(dst.Height)},
		fitPasses, ink, passes);
}

bool VnIndirectState::_Initialize(ID3D11DeviceContext* context, ID3D11Texture2D* source, VnDirtySize input,
	VnDirtySize target, UINT fitPasses, bool plansDialogue, UINT animePasses) noexcept {
	D3D11_TEXTURE2D_DESC texture{};
	source->GetDesc(&texture);
	if (texture.Width != UINT(input.width) || texture.Height != UINT(input.height)
		|| texture.MipLevels != 1 || texture.ArraySize != 1 || texture.SampleDesc.Count != 1
		|| (texture.Format != DXGI_FORMAT_B8G8R8A8_UNORM && texture.Format != DXGI_FORMAT_R8G8B8A8_UNORM)) {
		return false;
	}
	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11Device> sourceDevice;
	context->GetDevice(&device);
	source->GetDevice(&sourceDevice);
	if (device.Get() != sourceDevice.Get()) {
		return false;
	}

	// Geometry is constant for the life of a graph, including the
	// capture test and the subsequent regional draw on the same frame.
	const uint32_t limits[]{UINT(input.width), UINT(input.height), UINT(target.width),
		UINT(target.height), fitPasses, 60, animePasses, 0};
	if (context == _context.Get() && source == _source.Get() && fitPasses == _fitPasses &&
		plansDialogue == _plansDialogue && animePasses == _animePasses) {
		// The reference and buffers belong to the capture, not to the resized
		// destination. New output textures still need one complete first draw.
		context->UpdateSubresource(_geometry.Get(), 0, nullptr, limits, 0, 0);
		Invalidate();
		return true;
	}
	VnIndirectState candidate;
	candidate._context = context;
	candidate._source = source;
	candidate._animePasses = animePasses;
	candidate._fitPasses = fitPasses;
	candidate._plansDialogue = plansDialogue;
	const auto planCode = plansDialogue ? std::span<const BYTE>(VnPlanArtworkTextCS) : std::span<const BYTE>(VnPlanArtworkCS);
	const UINT passes = candidate.PassCount();
	texture.Usage = D3D11_USAGE_DEFAULT;
	texture.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	texture.CPUAccessFlags = 0;
	texture.MiscFlags = 0;
	if (!Check(device->CreateTexture2D(&texture, nullptr, &candidate._reference), "Create VN GPU reference")
		|| !Check(device->CreateShaderResourceView(source, nullptr, &candidate._sourceView), "Create VN input SRV")
		|| !Check(device->CreateShaderResourceView(candidate._reference.Get(), nullptr, &candidate._referenceView),
			"Create VN reference SRV")
		|| !CreateShader(device.Get(), VnProbeTilesCS, &candidate._probeShader)
		|| !CreateShader(device.Get(), VnCompareTilesCS, &candidate._compareShader)
		|| !CreateShader(device.Get(), planCode, &candidate._planShader)
		|| !candidate._CreatePlanBuffer(device.Get(), ComparisonWords * sizeof(uint32_t), false, false, candidate._bounds)
		|| !candidate._CreatePlanBuffer(device.Get(), 3 * sizeof(uint32_t), true, true, candidate._compareArguments)
		|| !candidate._CreatePlanBuffer(device.Get(), passes * VnDirtyGraph::OriginWords * 4u, true, false, candidate._origins)
		|| !candidate._CreatePlanBuffer(device.Get(), passes * 3 * sizeof(uint32_t), true, true, candidate._arguments)) {
		return false;
	}
	// Expose an independent, zero-based pass range to each drawer.
	// The shaders use local indices, while the argument buffer stays global.
	const auto originRange = [&](UINT first, UINT count, ID3D11ShaderResourceView** view) {
		D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
		candidate._origins.read->GetDesc(&desc);
		desc.BufferEx.FirstElement = first * VnDirtyGraph::OriginWords;
		desc.BufferEx.NumElements = count * VnDirtyGraph::OriginWords;
		return Check(device->CreateShaderResourceView(candidate._origins.resource.Get(), &desc, view),
			"Create VN GPU origin range");
	};
	if (fitPasses && !originRange(candidate.NetworkPasses(), fitPasses, &candidate._fitOrigins)) return false;
	if (plansDialogue && !originRange(candidate.DialogueFirstPass(), 3, &candidate._dialogueOrigins)) return false;
	D3D11_BUFFER_DESC geometry{};
	geometry.Usage = D3D11_USAGE_DEFAULT;
	geometry.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	geometry.ByteWidth = sizeof(limits);
	const D3D11_SUBRESOURCE_DATA initial{limits};
	if (!Check(device->CreateBuffer(&geometry, &initial, &candidate._geometry), "Create VN GPU plan constants")) {
		return false;
	}

	// Optional staging of sixteen bounds plus the dense-frame decision.
	D3D11_BUFFER_DESC readback{};
	readback.Usage = D3D11_USAGE_STAGING;
	readback.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	readback.ByteWidth = ComparisonWords * sizeof(uint32_t);
	Check(device->CreateBuffer(&readback, nullptr, &candidate._boundsReadback), "Create VN comparison readback");
	*this = std::move(candidate);
	return true;
}

void VnIndirectState::_BindGeometry() noexcept {
	// Drawer binds its own origin SRV after the planner unbinds write access.
	ID3D11ShaderResourceView* nullInput = nullptr;
	_context->CSSetShaderResources(PlansAnime4K() ? VnAnimeOriginSlot : VnCuNNyOriginSlot, 1, &nullInput);
	_context->CSSetConstantBuffers(0, 1, _geometry.GetAddressOf());
}

void VnIndirectState::_Compare(ID3D11ShaderResourceView* previous, ID3D11ShaderResourceView* incoming) noexcept {
	ID3D11ShaderResourceView* nullTextures[2]{};
	ID3D11UnorderedAccessView* nullTargets[2]{};
	ID3D11ShaderResourceView* textures[]{previous, incoming};
	_context->CSSetShaderResources(0, 2, textures);
	_context->CSSetUnorderedAccessViews(0, 1, _bounds.write.GetAddressOf(), nullptr);
	_context->CSSetUnorderedAccessViews(3, 1, _compareArguments.write.GetAddressOf(), nullptr);
	_context->CSSetShader(_probeShader.Get(), nullptr, 0);
	_context->Dispatch(1, 1, 1);
	_context->CSSetUnorderedAccessViews(3, 1, nullTargets, nullptr);
	_context->CSSetShader(_compareShader.Get(), nullptr, 0);
	_context->DispatchIndirect(_compareArguments.resource.Get(), 0);
	_context->CSSetShaderResources(0, 2, nullTextures);
	_context->CSSetUnorderedAccessViews(0, 1, nullTargets, nullptr);
}

class VnIndirectState::Comparison final : public FrameComparison {
public:
	explicit Comparison(VnIndirectState& state) noexcept : _state(state) {}
	std::optional<bool> Duplicate(ID3D11Texture2D* incoming) noexcept override {
		auto& s = _state;
		if (!s._boundsReadback || incoming != s.SpareCapture()) return {};
		s._BindGeometry();
		s._Compare(s._sourceView.Get(), s._referenceView.Get());
		s._context->CopyResource(s._boundsReadback.Get(), s._bounds.resource.Get());
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(s._context->Map(s._boundsReadback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return {};
		const auto* bounds = static_cast<const uint32_t*>(mapped.pData);
		// A nonempty cell always has a positive exclusive right edge.
		uint32_t changed = bounds[ComparisonWords - 1u];
		for (uint32_t i = 2; i < ComparisonWords; i += 4) changed |= bounds[i];
		const bool empty = changed == 0;
		s._context->Unmap(s._boundsReadback.Get(), 0);
		prepared = true;
		return empty;
	}
	bool prepared = false;
private:
	VnIndirectState& _state;
};

FrameSourceState VnIndirectState::UpdateCapture(FrameSourceBase& source, std::optional<VnCaptureInputs> inputs) noexcept {
	auto* spare = SpareCapture();
	if (!inputs || !spare) {
		// An in-place write destroys the only baseline if another graph
		// (for example the comparison view) now pins the current texture.
		if (_history == History::Current) Invalidate();
		// Back pressure: the next write can replace the not-yet-drawn input.
		if (_history == History::Compared) _history = History::Reference;
		return source.Update();
	}
	if (source.GetOutput() != _source.Get()) return FrameSourceState::Error;
	Comparison delta(*this);
	const auto result = source.UpdateInto(spare, &delta);
	if (result == FrameSourceState::NewFrame) {
		if (!AcceptCapture(spare, *inputs)) {
			Logger::Get().Error("Failed to bind the captured frame to all readers");
			return FrameSourceState::Error;
		}
		if (delta.prepared) _history = History::Compared;
	}
	return result;
}

bool VnIndirectState::Plan(bool forceFull) noexcept {
	if (!_context) return false;
	forceFull |= _history == History::Empty;
	_BindGeometry();
	if (forceFull) {
		// This clears the prepared bounds. A second plan before Commit
		// must compare again against the still valid reference.
		if (_history == History::Compared) _history = History::Reference;
		// Word 16 selects a complete draw. No pixel comparison is needed.
		constexpr UINT dense[4]{1, 1, 1, 1};
		_context->ClearUnorderedAccessViewUint(_bounds.write.Get(), dense);
	} else if (_history != History::Compared) {
		auto* previous = _history == History::Current ? _sourceView.Get() : _referenceView.Get();
		_Compare(previous, _sourceView.Get());
	}

	ID3D11ShaderResourceView* nullTextures[2]{};
	ID3D11UnorderedAccessView* nullTargets[2]{};
	_context->CSSetShader(_planShader.Get(), nullptr, 0);
	_context->CSSetShaderResources(2, 1, _bounds.read.GetAddressOf());
	ID3D11UnorderedAccessView* plan[]{_origins.write.Get(), _arguments.write.Get()};
	_context->CSSetUnorderedAccessViews(1, 2, plan, nullptr);
	// Plan assigns one thread to each pass after reducing all sixteen cells.
	static_assert(VnDirtyGraph::MaxNetworkPasses + VnDirtyGraph::MaxFitPasses + 3u <= 16);
	_context->Dispatch(1, 1, 1);
	_context->CSSetShaderResources(2, 1, nullTextures);
	_context->CSSetUnorderedAccessViews(1, 2, nullTargets, nullptr);
	return true;
}

bool VnIndirectState::DrawArtwork(std::span<const EffectDrawer> drawers) const noexcept {
	if (drawers.empty() || drawers.size() > 2 || drawers.front().GetTexture(0) != _source.Get() ||
		drawers.front().PassCount() != NetworkPasses()) return false;
	if (_fitPasses && (drawers.size() != 2 || drawers.back().PassCount() != _fitPasses)) return false;
	if (!_fitPasses && !PlansAnime4K() && drawers.size() == 2) return false;
	if (!drawers.front().DrawIndirect(Arguments(), Origins(), 0)) return false;
	if (drawers.size() == 1) return true;
	if (_fitPasses) return drawers.back().DrawIndirect(Arguments(), _fitOrigins.Get(), NetworkPasses());
	EffectsProfiler unused;
	drawers.back().Draw(unused);
	return true;
}

void VnIndirectState::Commit(ID3D11Texture2D* retainCapture) noexcept {
	if (!_context) return;
	if (retainCapture && retainCapture == _source.Get()) {
		_history = History::Current;
		return;
	}
	_context->CopyResource(_reference.Get(), _source.Get());
	_history = History::Reference;
}

ID3D11Texture2D* VnIndirectState::SpareCapture() const noexcept {
	return _history == History::Current ? _reference.Get() : nullptr;
}

bool VnIndirectState::AcceptCapture(ID3D11Texture2D* written, VnCaptureInputs inputs) noexcept {
	if (!written || written != SpareCapture() || inputs.network.GetTexture(0) != _source.Get()) return false;
	if (inputs.sampling && !inputs.sampling->CanRotate(_source.Get())) return false;
	if (!inputs.network.RebindSource(written)) return false;
	if (inputs.sampling) inputs.sampling->BindOriginal(written);
	if (inputs.dialogue) inputs.dialogue->BindOriginal(_referenceView.Get());

	// More captures can arrive while presentation is back-pressured.
	// Overwrite the new input until a draw actually commits it.
	_reference.Swap(_source);
	_referenceView.Swap(_sourceView);
	_history = History::Reference;
	return true;
}

}
