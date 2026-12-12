// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "VnDirtyRegions.h"

#include <span>
#include <d3d11.h>
#include <wrl/client.h>

namespace Magpie {

class EffectDrawer;

// GPU-owned dispatch for verified CuNNy and Anime4K networks.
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

	bool InitializeAnime4K(ID3D11DeviceContext* context, const EffectDrawer& model,
		std::string_view verifiedSource) noexcept;
	bool PlansAnime4K() const noexcept { return _animePasses != 0; }
	UINT PassCount() const noexcept {
		if (_animePasses) return _animePasses;
		return _plansDialogue ? DialogueFirstPass + 3u : 6u + UINT(_hasFit);
	}

	// Prepares arguments and origins without readback. False asks for a full
	// draw. A newly enabled or invalidated session always plans a full draw.
	bool Plan(bool forceFull = false) noexcept;
	bool DrawArtwork(std::span<const EffectDrawer> drawers) const noexcept;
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

	bool _Initialize(ID3D11DeviceContext* context, ID3D11Texture2D* input, VnDirtySize source,
		VnDirtySize target, bool hasFit, bool plansDialogue, UINT animePasses) noexcept;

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
	UINT _animePasses = 0;
	bool _hasFit = false;
	bool _plansDialogue = false;
	bool _referenceValid = false;
};

}
