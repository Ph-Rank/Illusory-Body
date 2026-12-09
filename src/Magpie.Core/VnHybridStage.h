// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "BackendDescriptorStore.h"
#include "EffectDrawer.h"
#include "VnIndirectState.h"

namespace Magpie {

struct VnHybridRegion;

class VnHybridStage final {
public:
	[[nodiscard]] bool Initialize(DeviceResources& resources, ID3D11Texture2D* source, ID3D11Texture2D* art,
		const EffectDesc& detail, std::string_view verifiedDigest, const VnHybridRegion& region) noexcept;
	bool Matches(ID3D11Texture2D* source, ID3D11Texture2D* art) const noexcept {
		return _source.get() == source && _art.get() == art;
	}
	void Draw(bool forceFull) noexcept;
	void Invalidate() noexcept {
		if (_detailRegions) {
			_detailRegions->Invalidate();
		}
	}

private:
	ID3D11DeviceContext* _context = nullptr;
	winrt::com_ptr<ID3D11Texture2D> _source;
	winrt::com_ptr<ID3D11Texture2D> _art;
	winrt::com_ptr<ID3D11Texture2D> _crop;
	winrt::com_ptr<ID3D11Texture2D> _artPatch;
	winrt::com_ptr<ID3D11ComputeShader> _composite;
	winrt::com_ptr<ID3D11Buffer> _geometry;
	std::array<ID3D11ShaderResourceView*, 2> _inputs{};
	ID3D11UnorderedAccessView* _output = nullptr;
	D3D11_BOX _cropBox{};
	D3D11_BOX _paintBox{};
	SIZE _dispatch{};
	BackendDescriptorStore _descriptors;
	EffectDrawer _detail;
	std::unique_ptr<VnIndirectState> _detailRegions;
};

}
