#include "IndirectPlan.h"

#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace {

constexpr unsigned PLAN_ARGS = 7 * 3;
constexpr unsigned ORIGIN_REGION_BYTES = 64;

void Require(HRESULT result, const char* description) {
    if (FAILED(result)) {
        throw std::runtime_error(std::string(description) + ": HRESULT " + std::to_string(result));
    }
}

ComPtr<ID3D11ComputeShader> Load(ID3D11Device* device, const fs::path& compiled) {
    std::ifstream file(compiled, std::ios::binary | std::ios::ate);
    const auto bytes = file.tellg();
    if (bytes <= 0) {
        throw std::runtime_error("Missing GPU plan bytecode");
    }
    std::vector<char> data(static_cast<size_t>(bytes));
    file.seekg(0);
    file.read(data.data(), bytes);
    if (!file) {
        throw std::runtime_error("Malformed GPU plan bytecode");
    }
    ComPtr<ID3D11ComputeShader> shader;
    Require(device->CreateComputeShader(data.data(), data.size(), nullptr, &shader),
            "Create indirect planner shader");
    return shader;
}

}

IndirectPlan::Buffer IndirectPlan::CreateBuffer(
    ID3D11Device* device, unsigned bytes, bool raw, bool indirectArguments
) {
    Buffer result;
    D3D11_BUFFER_DESC desc{};
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    desc.ByteWidth = bytes;
    desc.MiscFlags = raw ? D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS : 0;
    if (indirectArguments) {
        desc.MiscFlags |= D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
    }
    Require(device->CreateBuffer(&desc, nullptr, &result.resource), "Create indirect plan buffer");

    D3D11_SHADER_RESOURCE_VIEW_DESC sr{};
    sr.ViewDimension = raw ? D3D11_SRV_DIMENSION_BUFFEREX : D3D11_SRV_DIMENSION_BUFFER;
    sr.Format = raw ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R32_UINT;
    if (raw) {
        sr.BufferEx.NumElements = bytes / 4;
        sr.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
    } else {
        sr.Buffer.NumElements = bytes / 4;
    }
    Require(device->CreateShaderResourceView(result.resource.Get(), &sr, &result.view),
            "Create indirect plan SRV");

    D3D11_UNORDERED_ACCESS_VIEW_DESC ua{};
    ua.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ua.Format = sr.Format;
    ua.Buffer.NumElements = bytes / 4;
    ua.Buffer.Flags = raw ? D3D11_BUFFER_UAV_FLAG_RAW : 0;
    Require(device->CreateUnorderedAccessView(result.resource.Get(), &ua, &result.writable),
            "Create indirect plan UAV");
    return result;
}

void IndirectPlan::Initialize(ID3D11DeviceContext* context, const fs::path& compiledShaders,
                              unsigned width, unsigned height, unsigned fitWidth, unsigned fitHeight,
                              bool multiRegion) {
    _context = context;
    _width = width;
    _height = height;
    _fitWidth = fitWidth;
    _fitHeight = fitHeight;
    _multiRegion = multiRegion;
    if (!_width || !_height || _width > 8192 || _height > 8192
        || _fitWidth > 16384 || _fitHeight > 16384) {
        throw std::runtime_error("Indirect plan lies outside D3D11 texture bounds");
    }
    ComPtr<ID3D11Device> device;
    _context->GetDevice(&device);
    _comparison = Load(device.Get(), compiledShaders / L"compare.cso");
    _planner = Load(device.Get(), compiledShaders / L"plan.cso");
    _bounds = CreateBuffer(device.Get(), (_multiRegion ? 16 : 4) * sizeof(uint32_t), false, false);
    _origins = CreateBuffer(device.Get(), _multiRegion ? ORIGIN_REGION_BYTES * 2
        : 7 * 2 * sizeof(uint32_t), true, false);
    _args = CreateBuffer(device.Get(), RegionCount() * PLAN_ARGS * sizeof(uint32_t), true, true);
    if (_multiRegion) {
        D3D11_SHADER_RESOURCE_VIEW_DESC second{};
        _origins.view->GetDesc(&second);
        second.BufferEx.FirstElement = ORIGIN_REGION_BYTES / sizeof(uint32_t);
        second.BufferEx.NumElements = ORIGIN_REGION_BYTES / sizeof(uint32_t);
        Require(device->CreateShaderResourceView(_origins.resource.Get(), &second, &_secondOriginView),
                "Create second raw origin slice");
    }
    D3D11_BUFFER_DESC buffer{};
    buffer.Usage = D3D11_USAGE_DEFAULT;
    buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    buffer.ByteWidth = 8 * sizeof(uint32_t);
    Require(device->CreateBuffer(&buffer, nullptr, &_geometry), "Create planner constants");
}

void IndirectPlan::Prepare(ID3D11ShaderResourceView* previous, ID3D11ShaderResourceView* current,
                           bool forceFull) {
    UnbindOrigins();
    const uint32_t limits[]{_width, _height, _fitWidth, _fitHeight, _fitWidth != 0,
                            forceFull, 60, _multiRegion ? 256u : 0u};
    const uint32_t empty[]{UINT32_MAX, UINT32_MAX, 0, 0, UINT32_MAX, UINT32_MAX, 0, 0,
                           UINT32_MAX, UINT32_MAX, 0, 0, UINT32_MAX, UINT32_MAX, 0, 0};
    _context->UpdateSubresource(_geometry.Get(), 0, nullptr, limits, 0, 0);
    _context->UpdateSubresource(_bounds.resource.Get(), 0, nullptr, empty, 0, 0);
    _context->CSSetConstantBuffers(0, 1, _geometry.GetAddressOf());

    ID3D11ShaderResourceView* nullInputs[2]{};
    ID3D11UnorderedAccessView* nullTargets[2]{};
    if (!forceFull) {
        _context->CSSetShader(_comparison.Get(), nullptr, 0);
        ID3D11ShaderResourceView* textures[]{previous, current};
        _context->CSSetShaderResources(0, 2, textures);
        _context->CSSetUnorderedAccessViews(0, 1, _bounds.writable.GetAddressOf(), nullptr);
        _context->Dispatch((_width + 15) / 16, (_height + 15) / 16, 1);
        _context->CSSetShaderResources(0, 2, nullInputs);
        _context->CSSetUnorderedAccessViews(0, 1, nullTargets, nullptr);
    }

    _context->CSSetShader(_planner.Get(), nullptr, 0);
    _context->CSSetShaderResources(2, 1, _bounds.view.GetAddressOf());
    ID3D11UnorderedAccessView* planned[]{_origins.writable.Get(), _args.writable.Get()};
    _context->CSSetUnorderedAccessViews(1, 2, planned, nullptr);
    _context->Dispatch(1, 1, 1);
    _context->CSSetShaderResources(2, 1, nullInputs);
    _context->CSSetUnorderedAccessViews(1, 2, nullTargets, nullptr);
    BindRegion(0);
}

void IndirectPlan::BindRegion(unsigned region) const noexcept {
    _context->CSSetShaderResources(15, 1, region ? _secondOriginView.GetAddressOf()
                                                : _origins.view.GetAddressOf());
}

void IndirectPlan::Dispatch(unsigned pass, unsigned region) const noexcept {
    _context->DispatchIndirect(_args.resource.Get(), (region * PLAN_ARGS + pass * 3) * sizeof(uint32_t));
}

void IndirectPlan::UnbindOrigins() const noexcept {
    ID3D11ShaderResourceView* nullOrigin = nullptr;
    _context->CSSetShaderResources(15, 1, &nullOrigin);
}

std::vector<uint32_t> IndirectPlan::ReadbackArgumentsForTest() const {
    D3D11_BUFFER_DESC desc{};
    _args.resource->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.MiscFlags = 0;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Device> device;
    _context->GetDevice(&device);
    ComPtr<ID3D11Buffer> staging;
    Require(device->CreateBuffer(&desc, nullptr, &staging), "Create argument debug readback");
    _context->CopyResource(staging.Get(), _args.resource.Get());
    D3D11_MAPPED_SUBRESOURCE view{};
    Require(_context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &view),
            "Map argument debug readback");
    std::vector<uint32_t> values(RegionCount() * PLAN_ARGS);
    const auto* rawArguments = static_cast<const uint32_t*>(view.pData);
    for (unsigned region = 0; region < RegionCount(); ++region) {
        const unsigned first = region * PLAN_ARGS;
        std::memcpy(values.data() + first, rawArguments + first,
                    (_fitWidth ? PLAN_ARGS : PLAN_ARGS - 3) * sizeof(uint32_t));
    }
    _context->Unmap(staging.Get(), 0);
    return values;
}
