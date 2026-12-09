// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "VnDirtyRegions.h"

#include <d3d11.h>
#include <wrl/client.h>

namespace Magpie {

// GPU-owned dispatch for the canonical CuNNy and optional Bicubic graph.
// Source texture, planner and effect draws must share one immediate context.
class VnIndirectState final {
public:
	VnIndirectState() = default;
	VnIndirectState(const VnIndirectState&) = delete;
	VnIndirectState& operator=(const VnIndirectState&) = delete;
	VnIndirectState(VnIndirectState&&) noexcept = default;
	VnIndirectState& operator=(VnIndirectState&&) noexcept = default;

	bool Initialize(ID3D11DeviceContext* context, ID3D11Texture2D* source,
		const VnDirtyGraph& graph, bool planDialogue = false) noexcept;

	// Prepares arguments and origins without readback. False asks for a full
	// draw. A newly enabled or invalidated session always plans a full draw.
	bool Plan(bool forceFull = false) noexcept;
	void Commit() noexcept;
	void Invalidate() noexcept { _referenceValid = false; }

	ID3D11Buffer* Arguments() const noexcept { return _arguments.resource.Get(); }
	ID3D11Buffer* CompareArguments() const noexcept { return _compareArguments.resource.Get(); }
	ID3D11ShaderResourceView* Origins() const noexcept { return _origins.read.Get(); }
	bool PlansDialogue() const noexcept { return _plansDialogue; }
	static constexpr UINT DialogueFirstPass = 7;

private:
	struct PlanBuffer {
		Microsoft::WRL::ComPtr<ID3D11Buffer> resource;
		Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> read;
		Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> write;
	};

	bool _CreatePlanBuffer(ID3D11Device* device, UINT bytes, bool raw, bool arguments,
		PlanBuffer& buffer) noexcept;

	Microsoft::WRL::ComPtr<ID3D11DeviceContext> _context;
	Microsoft::WRL::ComPtr<ID3D11Texture2D> _source;
	Microsoft::WRL::ComPtr<ID3D11Texture2D> _reference;
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> _sourceView;
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> _referenceView;
	Microsoft::WRL::ComPtr<ID3D11ComputeShader> _probeShader;
	Microsoft::WRL::ComPtr<ID3D11ComputeShader> _compareShader;
	Microsoft::WRL::ComPtr<ID3D11ComputeShader> _planShader;
	Microsoft::WRL::ComPtr<ID3D11Buffer> _geometry;
	PlanBuffer _bounds;
	PlanBuffer _compareArguments;
	PlanBuffer _origins;
	PlanBuffer _arguments;

	VnDirtySize _size{};
	VnDirtySize _fit{};
	bool _hasFit = false;
	bool _plansDialogue = false;
	bool _referenceValid = false;
};

}
