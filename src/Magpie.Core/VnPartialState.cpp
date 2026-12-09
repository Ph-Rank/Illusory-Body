// SPDX-License-Identifier: GPL-3.0-only

#include "pch.h"
#include "VnPartialState.h"
#include "Logger.h"

namespace Magpie {

VnPartialState::~VnPartialState() noexcept {
	if (_full || _partial || _unchanged) {
		Logger::Get().Info(fmt::format(
			"VN dirty frames: full {}, partial {}, unchanged {}, comparison timeouts {}, ready {}, busy {}, errors {}",
			_full, _partial, _unchanged, _timedOut, _finished, _busy, _errors));
	}
}

bool VnPartialState::Initialize(ID3D11DeviceContext* context, ID3D11Texture2D* source,
	VnDirtyGraph graph, uint64_t generation) noexcept
{
	if (!IsCanonicalVnDirtyGraph(graph) || !context || !source || !generation) {
		return false;
	}
	D3D11_TEXTURE2D_DESC desc{};
	source->GetDesc(&desc);
	if (desc.Width != UINT(graph.source.width) || desc.Height != UINT(graph.source.height)
		|| desc.SampleDesc.Count != 1 || desc.MipLevels != 1 || desc.ArraySize != 1) {
		return false;
	}

	_graph = graph;
	_context = context;
	_source = source;
	_candidate.generation = generation;
	Microsoft::WRL::ComPtr<ID3D11Device> device;
	context->GetDevice(device.GetAddressOf());

	// Keep a GPU-only copy of the completed frame. No retained WGC pool surface.
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	desc.CPUAccessFlags = 0;
	desc.MiscFlags = 0;
	return SUCCEEDED(device->CreateTexture2D(&desc, nullptr, _previous.GetAddressOf()))
		&& SUCCEEDED(device->CreateShaderResourceView(source, nullptr, _sourceView.GetAddressOf()))
		&& SUCCEEDED(device->CreateShaderResourceView(_previous.Get(), nullptr, _previousView.GetAddressOf()))
		&& _tileDiff.Initialize(context, graph.source);
}

VnDirtyPlan VnPartialState::Plan(bool compare) noexcept {
	++_candidate.sequence;
	if (!compare || !_rendered.sequence) {
		return {};
	}
	switch (_tileDiff.Submit(_rendered, _candidate, _previousView.Get(), _sourceView.Get())) {
	case VnTileDiffSubmit::Busy:
		++_busy;
		return {};
	case VnTileDiffSubmit::Error:
		++_errors;
		return {};
	case VnTileDiffSubmit::Queued:
		break;
	}

	// A small CPU-side budget lets the GPU complete the comparison without a
	// frame of lookahead. Fall back to the full draw when the queue is busy.
	using namespace std::chrono;
	const auto deadline = steady_clock::now() + microseconds(350);
	_context->Flush();
	for (;;) {
		const auto damage = _tileDiff.Poll(_rendered, _candidate);
		if (damage.status != VnDirtyDamageStatus::Pending) {
			++_finished;
			_errors += damage.status == VnDirtyDamageStatus::Error;
			return PlanVnDirtyRegions(_graph, _rendered, _candidate, damage.Damage());
		}
		if (steady_clock::now() >= deadline) {
			++_timedOut;
			return {};
		}
		SwitchToThread();
	}
}

void VnPartialState::Commit(VnDirtyPlanKind drawn) noexcept {
	switch (drawn) {
	case VnDirtyPlanKind::Full:
		++_full;
		break;
	case VnDirtyPlanKind::Partial:
		++_partial;
		break;
	case VnDirtyPlanKind::Empty:
		++_unchanged;
		_rendered = _candidate;
		return;
	}
	_context->CopyResource(_previous.Get(), _source.Get());
	_rendered = _candidate;
}

}
