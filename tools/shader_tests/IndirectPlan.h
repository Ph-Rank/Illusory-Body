#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <filesystem>
#include <vector>

// Test-only GPU-owned dirty plan. A tagged GPU completion and device-loss
// guard are required before promoting any of this to source runtime code.
class IndirectPlan final {
public:
    void Initialize(ID3D11DeviceContext* context, const std::filesystem::path& compiledShaders,
                    unsigned width, unsigned height, unsigned fitWidth, unsigned fitHeight,
                    bool multiRegion = false);
    void Prepare(ID3D11ShaderResourceView* previous, ID3D11ShaderResourceView* current,
                 bool forceFull);
    void BindRegion(unsigned region) const noexcept;
    void Dispatch(unsigned pass, unsigned region = 0) const noexcept;
    void UnbindOrigins() const noexcept;
    std::vector<uint32_t> ReadbackArgumentsForTest() const;
    unsigned RegionCount() const noexcept { return _multiRegion ? 2u : 1u; }

private:
    struct Buffer {
        Microsoft::WRL::ComPtr<ID3D11Buffer> resource;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> writable;
    };
    static Buffer CreateBuffer(ID3D11Device* device, unsigned bytes, bool raw,
                               bool indirectArguments);

    Microsoft::WRL::ComPtr<ID3D11DeviceContext> _context;
    Microsoft::WRL::ComPtr<ID3D11Buffer> _geometry;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> _comparison;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> _planner;
    Buffer _bounds;
    Buffer _origins;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> _secondOriginView;
    Buffer _args;
    unsigned _width = 0;
    unsigned _height = 0;
    unsigned _fitWidth = 0;
    unsigned _fitHeight = 0;
    bool _multiRegion = false;
};
