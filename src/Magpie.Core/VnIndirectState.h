// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "VnDirtyRegions.h"

#include <optional>
#include <span>
#include <d3d11.h>
#include <wrl/client.h>

namespace Magpie {

class EffectDrawer;
class FrameSourceBase;
enum class FrameSourceState;
class VnAutoDialogue;
class VnSamplingRestore;

// Readers of the raw WGC crop, before any independent working surface.
struct VnCaptureInputs {
	EffectDrawer& network;
	VnAutoDialogue* dialogue = nullptr;
	VnSamplingRestore* sampling = nullptr;
};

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

	bool InitializeAnime4K(ID3D11DeviceContext* context, std::span<const EffectDrawer> drawers,
		std::string_view verifiedModel, std::string_view verifiedFit, bool planDialogue) noexcept;
	bool PlansAnime4K() const noexcept { return _animePasses != 0; }
	UINT NetworkPasses() const noexcept { return _animePasses ? _animePasses : 6u; }
	UINT DialogueFirstPass() const noexcept { return NetworkPasses() + _fitPasses; }
	UINT PassCount() const noexcept { return DialogueFirstPass() + (_plansDialogue ? 3u : 0u); }

	// Prepares arguments and origins without readback. False asks for a full
	// draw. A newly enabled or invalidated session always plans a full draw.
	bool Plan(bool forceFull = false) noexcept;
	bool DrawArtwork(std::span<const EffectDrawer> drawers) const noexcept;
	// Fixed sources copy on commit. With a replaceable capture, keep the
	// just-rendered pixels and offer the other texture to the next writer.
	// A failed or empty acquisition must not advance history.
	void Commit(ID3D11Texture2D* retainCapture = nullptr) noexcept;
	// The descriptor cache can release this slot when rebuilding the graph.
	// Only the current slot can still be referenced by active input bindings.
	ID3D11Texture2D* HistoryTexture() const noexcept { return _reference.Get(); }
	ID3D11Texture2D* SpareCapture() const noexcept;
	bool AcceptCapture(ID3D11Texture2D* written, VnCaptureInputs inputs) noexcept;
	// Own the compare/accept boundary and retire a prepared comparison
	// before the next capture can write into the same uncommitted texture.
	FrameSourceState UpdateCapture(FrameSourceBase& source, std::optional<VnCaptureInputs> inputs) noexcept;
	void Invalidate() noexcept { _history = History::Empty; }

	ID3D11Buffer* Arguments() const noexcept { return _arguments.resource.Get(); }
	ID3D11Buffer* CompareArguments() const noexcept { return _compareArguments.resource.Get(); }
	ID3D11ShaderResourceView* Origins() const noexcept { return _origins.read.Get(); }
	bool PlansDialogue() const noexcept { return _plansDialogue; }
	ID3D11ShaderResourceView* DialogueOrigins() const noexcept { return _dialogueOrigins.Get(); }

private:
	class Comparison;
	void _BindGeometry(bool forceFull) noexcept;
	void _Compare(ID3D11ShaderResourceView* previous, ID3D11ShaderResourceView* incoming) noexcept;

	struct PlanBuffer {
		Microsoft::WRL::ComPtr<ID3D11Buffer> resource;
		Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> read;
		Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> write;
	};

	bool _Initialize(ID3D11DeviceContext* context, ID3D11Texture2D* input, VnDirtySize source,
		VnDirtySize target, UINT fitPasses, bool plansDialogue, UINT animePasses) noexcept;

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
	Microsoft::WRL::ComPtr<ID3D11Buffer> _boundsReadback;
	PlanBuffer _compareArguments;
	PlanBuffer _origins;
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> _fitOrigins;
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> _dialogueOrigins;
	PlanBuffer _arguments;

	VnDirtySize _size{};
	VnDirtySize _fit{};
	UINT _animePasses = 0;
	UINT _fitPasses = 0;
	bool _plansDialogue = false;
	enum class History { Empty, Reference, Current, Compared };
	History _history = History::Empty;
};

}
