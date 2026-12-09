#pragma once

#include "VnDirtyRegions.h"

#include <array>
#include <d3d11.h>
#include <wrl/client.h>

namespace Magpie {

enum class VnTileDiffSubmit { Queued, Busy, Error };

struct VnTileDiffResult {
	VnDirtyDamage Damage() const noexcept {
		return {status, from, to, std::span(rects.data(), rectCount)};
	}

	VnDirtyDamageStatus status = VnDirtyDamageStatus::Error;
	VnDirtyFrameToken from;
	VnDirtyFrameToken to;
	std::array<VnDirtyRect, 128> rects{};
	size_t rectCount = 0;
};

// Standalone D3D11 implementation. Call on the render thread at a compute-pass
// boundary. Submit consumes CS b0, t0-t1 and u0 and leaves these slots unbound.
// Poll never flushes the immediate context and never waits for GPU readback.
class VnTileDiff final {
public:
	VnTileDiff() = default;
	VnTileDiff(const VnTileDiff&) = delete;
	VnTileDiff& operator=(const VnTileDiff&) = delete;
	VnTileDiff(VnTileDiff&&) noexcept = default;
	VnTileDiff& operator=(VnTileDiff&&) noexcept = default;

	bool Initialize(ID3D11DeviceContext* context, VnDirtySize size) noexcept;

	VnTileDiffSubmit Submit(
		VnDirtyFrameToken from, VnDirtyFrameToken to,
		ID3D11ShaderResourceView* previous, ID3D11ShaderResourceView* current
	) noexcept;

	VnTileDiffResult Poll(VnDirtyFrameToken from, VnDirtyFrameToken to) noexcept;

private:
	struct Slot {
		Microsoft::WRL::ComPtr<ID3D11Buffer> staging;
		Microsoft::WRL::ComPtr<ID3D11Query> query;
		VnDirtyFrameToken from;
		VnDirtyFrameToken to;
		bool active = false;
	};

	bool _MatchesInput(ID3D11ShaderResourceView* view) const noexcept;
	HRESULT _QueryStatus(const Slot& slot) const noexcept;
	void _ReadRectangles(const uint32_t* changed, VnTileDiffResult& result) const noexcept;

	Microsoft::WRL::ComPtr<ID3D11Device> _device;
	Microsoft::WRL::ComPtr<ID3D11DeviceContext> _context;
	Microsoft::WRL::ComPtr<ID3D11ComputeShader> _shader;
	Microsoft::WRL::ComPtr<ID3D11Buffer> _constants;
	Microsoft::WRL::ComPtr<ID3D11Buffer> _tileBuffer;
	Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> _tileView;
	std::array<Slot, 3> _slots;
	VnDirtySize _size{};
	uint32_t _tilesX = 0;
	uint32_t _tilesY = 0;
};

}
