// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <string_view>

namespace Magpie {

// Coordinates are normalized to the cropped original texture. The right and
// bottom boundaries exclude texels whose centers land exactly on the boundary.
struct VnBitmapRegion {
	float left;
	float top;
	float right;
	float bottom;
};

// Grid phase uses the verified upright pre-crop texture, modulo 2.
// Crop coordinates are the exact top-left copied into the original.
struct VnBitmapGridOrigin {
	UINT phaseX;
	UINT phaseY;
	UINT cropLeft;
	UINT cropTop;
};

class VnBitmapStage final {
public:
	VnBitmapStage() = default;
	VnBitmapStage(const VnBitmapStage&) = delete;
	VnBitmapStage& operator=(const VnBitmapStage&) = delete;
	VnBitmapStage(VnBitmapStage&&) noexcept = default;
	VnBitmapStage& operator=(VnBitmapStage&&) noexcept = default;

	// S_OK enables the stage. S_FALSE covers unsupported inputs and geometry.
	// On any failure the caller can still draw the ordinary fitted output.
	[[nodiscard]] HRESULT Initialize(
		ID3D11DeviceContext* context,
		ID3D11Texture2D* original,
		ID3D11Texture2D* fitted,
		std::string_view verifiedBicubicSourceSha256,
		VnBitmapRegion region
	) noexcept;

	[[nodiscard]] HRESULT InitializeEffective2x(
		ID3D11DeviceContext* context,
		ID3D11Texture2D* original,
		ID3D11Texture2D* fitted,
		std::string_view verifiedBicubicSourceSha256,
		VnBitmapRegion region,
		VnBitmapGridOrigin gridOrigin
	) noexcept;

	// Call on the same immediate context after the ordinary full Bicubic draw
	// and before publication. Reinitialize when the crop or settings change.
	// An inactive stage issues no commands.
	void DrawAfterFullFit() const noexcept;
	bool IsReady() const noexcept { return bool(_shader); }

private:
	void _DrawEffective() const noexcept;
	Microsoft::WRL::ComPtr<ID3D11DeviceContext> _context;
	Microsoft::WRL::ComPtr<ID3D11ComputeShader> _shader;
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> _original;
	Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> _fitted;
	Microsoft::WRL::ComPtr<ID3D11Buffer> _constants;
	Microsoft::WRL::ComPtr<ID3D11ComputeShader> _validate;
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> _checked;
	Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> _checking;
	UINT _groupsX = 0;
	UINT _groupsY = 0;
};

}
