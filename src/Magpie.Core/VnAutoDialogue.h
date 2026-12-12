// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <d3d11.h>
#include <wrl/client.h>

namespace Magpie {

class VnIndirectState;

class VnAutoDialogue {
public:
	HRESULT Initialize(ID3D11DeviceContext* context, ID3D11Texture2D* original, ID3D11Texture2D* enhanced,
		ID3D11Texture2D* workingImage = nullptr, bool allowIndirect = false) noexcept;
	ID3D11Texture2D* Draw(const VnIndirectState* changes = nullptr) const noexcept;
	ID3D11Texture2D* Output() const noexcept { return _output.Get(); }
	void BindOriginal(ID3D11ShaderResourceView* original) noexcept { _source = original; }
	bool SupportsRegions() const noexcept { return _regionGeometry != nullptr; }

private:
	Microsoft::WRL::ComPtr<ID3D11DeviceContext> _context;
	Microsoft::WRL::ComPtr<ID3D11ComputeShader> _classify, _resolve, _composite;
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> _source, _enhanced, _fragments, _mask, _working;
	Microsoft::WRL::ComPtr<ID3D11SamplerState> _linear;
	Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> _writeFragments, _writeMask, _writeOutput;
	Microsoft::WRL::ComPtr<ID3D11Texture2D> _output;
	Microsoft::WRL::ComPtr<ID3D11Buffer> _geometry, _regionGeometry;
	UINT _tilesX = 0, _tilesY = 0, _resolveX = 0, _resolveY = 0, _outputX = 0, _outputY = 0;
};

}
