#pragma once
#include "EffectDesc.h"
#include "SmallVector.h"
#include "VnDirtyRegions.h"
// Conan 的 muparser 不含 UNICODE 支持
#pragma push_macro("_UNICODE")
#undef _UNICODE
#pragma warning(suppress: 4310) // 忽略“类型强制转换截断常量值”警告
#include <muParser.h>
#pragma pop_macro("_UNICODE")

namespace Magpie {

struct EffectOption;
class DeviceResources;
class BackendDescriptorStore;
class EffectsProfiler;

class EffectDrawer {
public:
	EffectDrawer() = default;
	EffectDrawer(const EffectDrawer&) = delete;
	EffectDrawer(EffectDrawer&&) = default;

	~EffectDrawer();

	bool Initialize(
		const EffectDesc& desc,
		const EffectOption& option,
		DeviceResources& deviceResources,
		BackendDescriptorStore& descriptorStore,
		ID3D11Texture2D** inOutTexture
	) noexcept;

	void Draw(EffectsProfiler& profiler) const noexcept;

	bool SupportsVnRegions() const noexcept { return bool(_vnOriginDynamic); }
	uint32_t PassCount() const noexcept { return uint32_t(_dispatches.size()); }
	bool SupportsVnIndirect() const noexcept { return bool(_vnIndirectZero); }
	bool DrawIndirect(ID3D11Buffer* arguments, ID3D11ShaderResourceView* origins,
		uint32_t firstPass) const noexcept;

	// The caller must fall back to a complete draw if this fails. A runtime
	// buffer failure can leave a partly updated output texture.
	bool DrawRegion(std::span<const VnDirtyDispatch> dispatches) const noexcept;

	void DrawForExport(const EffectDesc& desc, uint32_t passIdx) const noexcept;

	// Switch the source of an existing graph without reallocating any
	// intermediate surface. Only equivalent shader inputs are accepted.
	bool RebindSource(ID3D11Texture2D* source) noexcept;

	bool ResizeTextures(
		const EffectDesc& desc,
		const EffectOption& option,
		DeviceResources& deviceResources,
		ID3D11Texture2D** inOutTexture
	) noexcept;

	ID3D11Texture2D* GetOutputTexture() const noexcept {
		return _textures[1].get();
	}

	ID3D11Texture2D* GetTexture(uint32_t idx) const noexcept {
		return _textures[idx].get();
	}

private:
	SIZE _CalcOutputSize(
		const EffectDesc& desc,
		const EffectOption& option,
		SIZE inputSize
	) const noexcept;

	bool _UpdatePassResources(const EffectDesc& desc) noexcept;

	bool _UpdateConstants(
		const EffectDesc& desc,
		const EffectOption& option,
		DeviceResources& deviceResources,
		SIZE inputSize,
		SIZE outputSize
	) noexcept;

	void _PrepareForDraw() const noexcept;

	void _DrawPass(uint32_t i) const noexcept;
	void _DrawPass(uint32_t i, uint32_t groupsX, uint32_t groupsY) const noexcept;
	void _BindPass(uint32_t i) const noexcept;
	void _UnbindPassOutputs(uint32_t i) const noexcept;
	void _BindZeroVnOrigin() const noexcept;

	SmallVector<uint32_t> _CalcPassesToDrawForExport(
		const EffectDesc& desc,
		uint32_t passIdx
	) const noexcept;

	ID3D11DeviceContext* _d3dDC = nullptr;
	BackendDescriptorStore* _descriptorStore = nullptr;

	SmallVector<ID3D11SamplerState*> _samplers;
	SmallVector<winrt::com_ptr<ID3D11Texture2D>> _textures;
	std::vector<SmallVector<ID3D11ShaderResourceView*>> _srvs;
	// 后半部分为空，用于解绑
	std::vector<SmallVector<ID3D11UnorderedAccessView*>> _uavs;

	winrt::com_ptr<ID3D11Buffer> _constantBuffer;
	winrt::com_ptr<ID3D11Buffer> _vnOriginZero;
	winrt::com_ptr<ID3D11Buffer> _vnOriginDynamic;
	winrt::com_ptr<ID3D11ShaderResourceView> _vnIndirectZero;
	uint32_t _vnOriginSlot = 15;
	bool _vnFitPass = false;

	SmallVector<winrt::com_ptr<ID3D11ComputeShader>> _shaders;

	SmallVector<std::pair<uint32_t, uint32_t>> _dispatches;

	static inline mu::Parser _exprParser;
};

}
