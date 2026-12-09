// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "VnDirtyRegions.h"
#include "VnTileDiff.h"

namespace Magpie {

// Called only on the backend D3D11 thread. Its reference texture corresponds
// to the last successfully drawn input, even if the capture API skipped frames.
class VnPartialState final {
public:
	~VnPartialState() noexcept;

	bool Initialize(ID3D11DeviceContext* context, ID3D11Texture2D* source,
		VnDirtyGraph graph, uint64_t generation) noexcept;

	VnDirtyPlan Plan(bool compare) noexcept;
	void Commit(VnDirtyPlanKind drawn) noexcept;
	void Invalidate() noexcept { _rendered = {}; }

private:
	VnDirtyGraph _graph{};
	VnTileDiff _tileDiff;
	Microsoft::WRL::ComPtr<ID3D11DeviceContext> _context;
	Microsoft::WRL::ComPtr<ID3D11Texture2D> _source;
	Microsoft::WRL::ComPtr<ID3D11Texture2D> _previous;
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> _sourceView;
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> _previousView;

	VnDirtyFrameToken _rendered{};
	VnDirtyFrameToken _candidate{};
	uint64_t _full = 0;
	uint64_t _partial = 0;
	uint64_t _unchanged = 0;
	uint64_t _finished = 0;
	uint64_t _busy = 0;
	uint64_t _errors = 0;
	uint64_t _timedOut = 0;
};

}
