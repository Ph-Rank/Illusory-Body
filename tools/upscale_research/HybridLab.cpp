// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "BackendDescriptorStore.h"
#include "DeviceResources.h"
#include "EffectCompiler.h"
#include "EffectDrawer.h"
#include "EffectsProfiler.h"
#include "Logger.h"
#include "../shader_tests/LabAdapter.h"
#include "TextureHelper.h"
#include <d3dcompiler.h>
#include <functional>
#include <iostream>
#include <stdexcept>

namespace {

using namespace Magpie;
using winrt::com_ptr;
namespace fs = std::filesystem;

struct Rect {
    UINT left, top, right, bottom;
    UINT Width() const { return right - left; }
    UINT Height() const { return bottom - top; }
};

void Require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

Rect Expand(Rect r, UINT amount, UINT width, UINT height) {
    return { std::max(r.left, amount) - amount, std::max(r.top, amount) - amount,
        std::min(r.right + amount, width), std::min(r.bottom + amount, height) };
}

Rect Twice(Rect r) {
    return { r.left * 2, r.top * 2, r.right * 2, r.bottom * 2 };
}

UINT ReadUnsigned(const wchar_t* arg, UINT limit) {
    wchar_t* end = nullptr;
    const unsigned long value = std::wcstoul(arg, &end, 10);
    Require(arg != end && !*end && *arg != L'-' && value <= limit, "Invalid unsigned argument");
    return UINT(value);
}

D3D11_TEXTURE2D_DESC Describe(ID3D11Texture2D* texture) {
    D3D11_TEXTURE2D_DESC info{};
    texture->GetDesc(&info);
    return info;
}

com_ptr<ID3D11Texture2D> MakePatch(ID3D11Device* device, UINT width, UINT height,
    DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM, const D3D11_SUBRESOURCE_DATA* initial = nullptr) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    com_ptr<ID3D11Texture2D> texture;
    winrt::check_hresult(device->CreateTexture2D(&desc, initial, texture.put()));
    return texture;
}

void CopyPatch(ID3D11DeviceContext* context, ID3D11Texture2D* target, ID3D11Texture2D* source, Rect r) {
    const D3D11_BOX box{r.left, r.top, 0, r.right, r.bottom, 1};
    context->CopySubresourceRegion(target, 0, 0, 0, 0, source, 0, &box);
}

com_ptr<ID3D11Texture2D> MakeBgraFixture(DeviceResources& resources, ID3D11Texture2D* original) {
    auto desc = Describe(original);
    Require(desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM, "BGRA fixture conversion requires RGBA8 input");
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    auto* device = resources.GetD3DDevice();
    auto* context = resources.GetD3DDC();
    com_ptr<ID3D11Texture2D> staging;
    winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, staging.put()));
    context->CopyResource(staging.get(), original);
    D3D11_MAPPED_SUBRESOURCE map{};
    winrt::check_hresult(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &map));
    const auto unmap = wil::scope_exit([&] { context->Unmap(staging.get(), 0); });
    const UINT stride = desc.Width * 4;
    std::vector<uint8_t> storage(size_t(stride) * desc.Height);
    const auto* bytes = static_cast<const uint8_t*>(map.pData);
    for (UINT y = 0; y < desc.Height; ++y) {
        const auto* src = bytes + size_t(map.RowPitch) * y;
        auto* dest = storage.data() + size_t(stride) * y;
        for (UINT x = 0; x < stride; x += 4) {
            dest[x] = src[x + 2];
            dest[x + 1] = src[x + 1];
            dest[x + 2] = src[x];
            dest[x + 3] = src[x + 3];
        }
    }
    const D3D11_SUBRESOURCE_DATA initial{ .pSysMem = storage.data(), .SysMemPitch = stride };
    return MakePatch(device, desc.Width, desc.Height, DXGI_FORMAT_B8G8R8A8_UNORM, &initial);
}

EffectDesc Compile(const std::string& name, EffectCompilerFlags flags) {
    EffectDesc desc;
    desc.name = name;
    Require(EffectCompiler::Compile(desc, flags) == 0, "Native effect compile failed; see logs/hybrid-lab.log");
    Require((desc.flags & EffectFlags::UseDynamic) == 0, "HybridLab needs static effect constants");
    return desc;
}

void Prepare(EffectDrawer& effect, const EffectDesc& desc, ID3D11Texture2D* input,
    DeviceResources& resources, BackendDescriptorStore& descriptors, bool fixedChroma = false) {
    const auto size = Describe(input);
    EffectOption option{ .name = desc.name };
    option.scalingType = ScalingType::Absolute;
    option.scale = {float(size.Width * 2), float(size.Height * 2)};
    if (fixedChroma) option.parameters["preserveChroma"] = 1.0f;
    Require(effect.Initialize(desc, option, resources, descriptors, &input), "Cannot initialize native effect");
    const auto output = Describe(input);
    Require(output.Width == size.Width * 2 && output.Height == size.Height * 2 &&
        output.Format == DXGI_FORMAT_R8G8B8A8_UNORM, "Effect must write exact 2x RGBA8");
}

struct CompositeConstants {
    Rect core;
    UINT paintX, paintY, paintWidth, paintHeight;
    UINT cropX, cropY, feather;
    UINT padding{};
};
static_assert(sizeof(CompositeConstants) == 48);

class CompositeStage {
public:
    CompositeStage(DeviceResources& resources, BackendDescriptorStore& store, Rect core,
        Rect paint, Rect crop, UINT feather, ID3D11Texture2D* detail, ID3D11Texture2D* base)
        : _paint(paint), _base(base) {
        auto* device = resources.GetD3DDevice();
        _basePatch = MakePatch(device, paint.Width(), paint.Height());
        _inputs = { store.GetShaderResourceView(detail), store.GetShaderResourceView(_basePatch.get()) };
        _target = store.GetUnorderedAccessView(base);
        Require(_inputs[0] && _inputs[1] && _target, "Missing composite views");

        const D3D11_BUFFER_DESC desc{ .ByteWidth = sizeof(CompositeConstants),
            .Usage = D3D11_USAGE_IMMUTABLE, .BindFlags = D3D11_BIND_CONSTANT_BUFFER };
        const CompositeConstants geometry{core, paint.left, paint.top, paint.Width(), paint.Height(),
            crop.left, crop.top, feather};
        const D3D11_SUBRESOURCE_DATA data{ .pSysMem = &geometry };
        winrt::check_hresult(device->CreateBuffer(&desc, &data, _constants.put()));

        com_ptr<ID3DBlob> shader, diagnostic;
        const auto compiled = D3DCompileFromFile(L"HybridComposite.hlsl", nullptr, nullptr,
            "Composite", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_ENABLE_STRICTNESS,
            0, shader.put(), diagnostic.put());
        if (FAILED(compiled) && diagnostic) {
            std::cerr << static_cast<const char*>(diagnostic->GetBufferPointer()) << '\n';
        }
        winrt::check_hresult(compiled);
        winrt::check_hresult(device->CreateComputeShader(shader->GetBufferPointer(), shader->GetBufferSize(),
            nullptr, _shader.put()));
    }

    void Draw(ID3D11DeviceContext* context) const {
        CopyPatch(context, _basePatch.get(), _base, _paint);
        auto* constants = _constants.get();
        context->CSSetConstantBuffers(0, 1, &constants);
        context->CSSetShader(_shader.get(), nullptr, 0);
        context->CSSetShaderResources(0, UINT(_inputs.size()), _inputs.data());
        context->CSSetUnorderedAccessViews(0, 1, &_target, nullptr);
        context->Dispatch((_paint.Width() + 7) / 8, (_paint.Height() + 7) / 8, 1);
        ID3D11UnorderedAccessView* noUav = nullptr;
        const std::array<ID3D11ShaderResourceView*, 2> noSrvs{};
        context->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
        context->CSSetShaderResources(0, UINT(noSrvs.size()), noSrvs.data());
    }

private:
    Rect _paint;
    ID3D11Texture2D* _base;
    com_ptr<ID3D11Texture2D> _basePatch;
    std::array<ID3D11ShaderResourceView*, 2> _inputs{};
    ID3D11UnorderedAccessView* _target = nullptr;
    com_ptr<ID3D11Buffer> _constants;
    com_ptr<ID3D11ComputeShader> _shader;
};

class GpuTimer {
public:
    GpuTimer(ID3D11Device* device, ID3D11DeviceContext* context) : _context(context) {
        D3D11_QUERY_DESC desc{ .Query = D3D11_QUERY_TIMESTAMP_DISJOINT };
        winrt::check_hresult(device->CreateQuery(&desc, _clock.put()));
        desc.Query = D3D11_QUERY_TIMESTAMP;
        winrt::check_hresult(device->CreateQuery(&desc, _before.put()));
        winrt::check_hresult(device->CreateQuery(&desc, _after.put()));
    }

    template<class Draw>
    void Sample(const Draw& draw, std::vector<double>& values) {
        _context->Begin(_clock.get());
        _context->End(_before.get());
        draw();
        _context->End(_after.get());
        _context->End(_clock.get());
        _context->Flush();
        const auto clock = Read<D3D11_QUERY_DATA_TIMESTAMP_DISJOINT>(_clock.get());
        if (!clock.Disjoint && clock.Frequency) {
            const auto before = Read<uint64_t>(_before.get());
            const auto after = Read<uint64_t>(_after.get());
            if (after >= before) values.push_back(double(after - before) * 1000.0 / double(clock.Frequency));
        }
    }

private:
    template<class T>
    T Read(ID3D11Query* query) const {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        T value{};
        for (;;) {
            const HRESULT hr = _context->GetData(query, &value, UINT(sizeof(value)), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (hr == S_OK) return value;
            winrt::check_hresult(hr);
            Require(std::chrono::steady_clock::now() < deadline, "GPU timestamp query timed out");
            Sleep(0);
        }
    }

    ID3D11DeviceContext* _context;
    com_ptr<ID3D11Query> _clock, _before, _after;
};

void SavePng(DeviceResources& resources, ID3D11Texture2D* output, const fs::path& path) {
    auto desc = Describe(output);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    com_ptr<ID3D11Texture2D> staging;
    winrt::check_hresult(resources.GetD3DDevice()->CreateTexture2D(&desc, nullptr, staging.put()));
    auto* context = resources.GetD3DDC();
    context->CopyResource(staging.get(), output);
    D3D11_MAPPED_SUBRESOURCE map{};
    winrt::check_hresult(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &map));
    auto unmap = wil::scope_exit([&] { context->Unmap(staging.get(), 0); });
    Require(TextureHelper::SaveTexture(path.c_str(), desc.Width, desc.Height,
        EffectIntermediateTextureFormat::R8G8B8A8_UNORM,
        {static_cast<uint8_t*>(map.pData), size_t(map.RowPitch) * desc.Height}, map.RowPitch), "PNG save failed");
}

void PrintRect(const Rect& rect) {
    std::cout << '[' << rect.left << ',' << rect.top << ',' << rect.right << ',' << rect.bottom << ']';
}

}

int wmain(int argc, wchar_t** argv) {
    if (argc != 15 && argc != 16) {
        std::cerr << "Usage: HybridLab <scratch> <input.png> <new output dir> <ravu|ssim> "
                     "<left> <top> <right> <bottom> <source feather> <native|fp32> <samples> <halo 0..6> "
                     "<auto|intel|nvidia|amd|warp> <rgba|bgra> [second.png]\n";
        return 2;
    }
    try {
        const auto inputPath = fs::absolute(argv[2]);
        const auto out = fs::absolute(argv[3]);
        const auto nextPath = argc == 16 ? fs::absolute(argv[15]) : fs::path{};
        Require(!fs::exists(out), "Output directory must be new");
        fs::current_path(fs::absolute(argv[1]));
        Require(fs::exists(".vn-hybrid-lab") && fs::is_directory("effects"), "Expected marked scratch tree");
        fs::create_directory("logs");
        Logger::Get().Initialize(spdlog::level::info, LR"(logs\hybrid-lab.log)", 1000000, 1);
        winrt::init_apartment(winrt::apartment_type::single_threaded);
        const auto apartment = wil::scope_exit([] { winrt::uninit_apartment(); });
        DeviceResources resources;
        const auto adapter = Vn::Lab::InitializeAdapter(resources, argv[13]);
        auto* device = resources.GetD3DDevice();
        auto* context = resources.GetD3DDC();
        const std::wstring_view storage = argv[14];
        Require(storage == L"rgba" || storage == L"bgra", "Unknown fixture storage format");
        const auto load = [&](const fs::path& path) {
            auto image = TextureHelper::LoadTexture(path.c_str(), device);
            Require(bool(image), "Cannot load input image");
            return storage == L"bgra" ? MakeBgraFixture(resources, image.get()) : image;
        };
        const auto first = load(inputPath);
        const auto source = Describe(first.get());
        constexpr UINT limit = D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION / 2;
        Require(source.Width <= limit && source.Height <= limit
                && (source.Format == DXGI_FORMAT_R8G8B8A8_UNORM || source.Format == DXGI_FORMAT_B8G8R8A8_UNORM),
            "Expected source no larger than 8192 per axis and RGBA8 or BGRA8 UNORM");

        const std::wstring_view baseName = argv[4];
        Require(baseName == L"ravu" || baseName == L"ssim", "Unknown base effect");
        const Rect core{ReadUnsigned(argv[5], source.Width), ReadUnsigned(argv[6], source.Height),
            ReadUnsigned(argv[7], source.Width), ReadUnsigned(argv[8], source.Height)};
        Require(core.left < core.right && core.top < core.bottom, "Source rectangle must have positive area");
        const UINT feather = ReadUnsigned(argv[9], 64);
        const std::wstring_view precision = argv[10];
        Require(precision == L"fp32" || precision == L"native", "Unknown precision");
        const UINT samples = ReadUnsigned(argv[11], 100);
        const UINT halo = ReadUnsigned(argv[12], 6);
        Require(!samples || nextPath.empty(), "Choose alternating-frame verification or timestamps");
        const Rect support = Expand(core, feather, source.Width, source.Height);
        const Rect crop = Expand(support, halo, source.Width, source.Height);
        const Rect paint = Twice(support);

        const auto flags = precision == L"fp32" || !resources.IsFP16Supported()
            ? EffectCompilerFlags::NoFP16 : EffectCompilerFlags::None;
        const auto baseDesc = Compile(baseName == L"ravu" ? R"(RAVU\RAVU_Lite_AR_R3)" : "SSimSuperRes_2x", flags);
        const auto cunnyDesc = Compile(R"(CuNNy2\CuNNy-4x16-NVL)", flags);
        Require(cunnyDesc.passes.size() == 6, "Expected six stock CuNNy passes");
        auto input = first;
        com_ptr<ID3D11Texture2D> next;
        if (!nextPath.empty()) {
            next = load(nextPath);
            const auto size = Describe(next.get());
            Require(size.Width == source.Width && size.Height == source.Height && size.Format == source.Format,
                "Second image must have the same dimensions and format");
            input = MakePatch(device, source.Width, source.Height, source.Format);
            context->CopyResource(input.get(), first.get());
        }
        const auto inputPatch = MakePatch(device, crop.Width(), crop.Height(), source.Format);
        BackendDescriptorStore descriptors;
        descriptors.Initialize(device);
        EffectDrawer artwork, full, detail;
        Prepare(artwork, baseDesc, input.get(), resources, descriptors, baseName == L"ssim");
        Prepare(full, cunnyDesc, input.get(), resources, descriptors);
        Prepare(detail, cunnyDesc, inputPatch.get(), resources, descriptors);
        const CompositeStage composite(resources, descriptors, core, paint, crop, feather,
            detail.GetOutputTexture(), artwork.GetOutputTexture());

        EffectsProfiler unused;
        const auto drawBase = [&] { artwork.Draw(unused); };
        const auto drawFull = [&] { full.Draw(unused); };
        const auto drawHybrid = [&] {
            drawBase();
            CopyPatch(context, inputPatch.get(), input.get(), crop);
            detail.Draw(unused);
            composite.Draw(context);
        };
        const std::array<std::function<void()>, 3> draws{drawBase, drawFull, drawHybrid};
        std::array<std::vector<double>, 3> timing;
        if (samples) {
            for (UINT warmup = 0; warmup < 8; ++warmup) {
                for (const auto& draw : draws) draw();
            }
            GpuTimer timer(device, context);
            for (UINT round = 0; round < samples; ++round) {
                for (UINT offset = 0; offset < draws.size(); ++offset) {
                    const UINT i = (offset + round) % UINT(draws.size());
                    timer.Sample(draws[i], timing[i]);
                }
            }
        }

        const auto save = [&](const fs::path& directory) {
            fs::create_directories(directory);
            drawBase();
            SavePng(resources, artwork.GetOutputTexture(), directory / "base.png");
            drawFull();
            SavePng(resources, full.GetOutputTexture(), directory / "cunny.png");
            drawHybrid();
            SavePng(resources, artwork.GetOutputTexture(), directory / "hybrid.png");
        };
        save(out);
        if (next) {
            context->CopyResource(input.get(), next.get());
            save(out / "second");
            context->CopyResource(input.get(), first.get());
            save(out / "first-again");
        }
        std::cout << "{\"adapter_vendor\":" << adapter.VendorId << ",\"adapter_device\":" << adapter.DeviceId
            << ",\"storage_format\":" << UINT(source.Format)
            << ",\"no_fp16\":" << (flags == EffectCompilerFlags::NoFP16 ? "true" : "false") << ",\"core\":";
        PrintRect(core);
        std::cout << ",\"support\":";
        PrintRect(support);
        std::cout << ",\"crop\":";
        PrintRect(crop);
        std::cout << ",\"requested_samples\":" << samples << ",\"gpu_ms\":{";
        constexpr std::array names{"base", "cunny", "hybrid"};
        for (size_t path = 0; path < timing.size(); ++path) {
            std::cout << (path ? ",\"" : "\"") << names[path] << "\":[";
            for (size_t i = 0; i < timing[path].size(); ++i) std::cout << (i ? "," : "") << timing[path][i];
            std::cout << ']';
        }
        std::cout << "}}\n";
        return 0;
    } catch (const winrt::hresult_error& error) {
        std::cerr << winrt::to_string(error.message()) << '\n';
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    }
    return 1;
}
