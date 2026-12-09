#include "IndirectPlan.h"

#include <windows.h>
#include <dxgi.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace {
void Check(HRESULT result, const char* operation) {
    if (FAILED(result)) {
        throw std::runtime_error(
            std::string(operation) + " failed with HRESULT " + std::to_string(result));
    }
}

std::vector<uint8_t> ReadBytes(const fs::path& path) {
    std::ifstream input(path, std::ios::in | std::ios::binary | std::ios::ate);
    if (!input) {
        throw std::runtime_error("Cannot open input or shader file");
    }
    const auto length = input.tellg();
    if (length <= 0) {
        throw std::runtime_error("Input or shader file is empty");
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(length));
    input.seekg(0);
    input.read(reinterpret_cast<char*>(bytes.data()), length);
    if (!input) {
        throw std::runtime_error("Cannot read input or shader file");
    }
    return bytes;
}

std::vector<uint8_t> ReadInput(const fs::path& path, DXGI_FORMAT format) {
    auto data = ReadBytes(path);
    if (format == DXGI_FORMAT_B8G8R8A8_UNORM) {
        if (data.size() % 4 != 0) {
            throw std::runtime_error("Source RGBA data is not pixel aligned");
        }
        for (size_t offset = 0; offset < data.size(); offset += 4) {
            std::swap(data[offset], data[offset + 2]);
        }
    }
    return data;
}

struct Texture {
    ComPtr<ID3D11Texture2D> surface;
    ComPtr<ID3D11ShaderResourceView> read;
    ComPtr<ID3D11UnorderedAccessView> write;
};

Texture CreateTexture(
    ID3D11Device* device, uint32_t width, uint32_t height, const uint8_t* initial,
    DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM, bool unorderedAccess = true
) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (!initial && unorderedAccess) {
        desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
    }

    D3D11_SUBRESOURCE_DATA data{};
    data.pSysMem = initial;
    data.SysMemPitch = width * 4;
    Texture result;
    Check(device->CreateTexture2D(&desc, initial ? &data : nullptr, &result.surface),
          "CreateTexture2D");
    Check(device->CreateShaderResourceView(result.surface.Get(), nullptr, &result.read),
          "CreateShaderResourceView");
    if (!initial && unorderedAccess) {
        Check(device->CreateUnorderedAccessView(result.surface.Get(), nullptr, &result.write),
              "CreateUnorderedAccessView");
    }
    return result;
}

struct alignas(16) Constants {
    uint32_t inputSize[2];
    uint32_t outputSize[2];
    float inputPixel[2];
    float outputPixel[2];
    float scale[2];
    float padScale[2];
    float bounds[4];
    float feather;
    float strength;
    int32_t dialogueMode;
    float padEnd;
};

static_assert(sizeof(Constants) == 80);

struct Options {
    fs::path shaderDir;
    fs::path source;
    fs::path output;
    unsigned width;
    unsigned height;
    std::array<float, 4> bounds;
    float feather;
    float strength;
    bool bilinear;
    bool warp;
    int32_t dialogueMode;
    unsigned fitWidth;
    unsigned fitHeight;
    unsigned timingSamples;
    fs::path partialDirectory;
    fs::path indirectDirectory;
    fs::path timingPeer;
    bool timingIndirect;
    uint32_t vendor;
    bool bgra;
    fs::path compiledShaderPlanner;
    bool multiRegion;
};

struct Region {
    unsigned left;
    unsigned top;
    unsigned right;
    unsigned bottom;
};

using Patch = std::array<Region, 7>;

fs::path EnvironmentPath(const wchar_t* variable) {
    const DWORD capacity = GetEnvironmentVariableW(variable, nullptr, 0);
    if (capacity == 0) {
        return {};
    }
    std::wstring path(capacity, L'\0');
    const DWORD written = GetEnvironmentVariableW(variable, path.data(), capacity);
    if (written == 0 || written >= capacity) {
        throw std::runtime_error("Could not read partial plan directory");
    }
    path.resize(written);
    return fs::path(path);
}

std::vector<std::vector<Patch>> ReadPlan(const fs::path& directory, bool includesFit) {
    std::ifstream plan(directory / "plan.txt");
    unsigned frameCount = 0;
    if (!(plan >> frameCount) || frameCount == 0 || frameCount > 12) {
        throw std::runtime_error("Invalid partial frame count");
    }
    std::vector<std::vector<Patch>> frames(frameCount);
    for (auto& patches : frames) {
        unsigned patchCount = 0;
        if (!(plan >> patchCount) || patchCount == 0 || patchCount > 64) {
            throw std::runtime_error("Invalid partial patch count");
        }
        patches.resize(patchCount);
        for (auto& patch : patches) {
            for (unsigned pass = 0; pass < (includesFit ? 7u : 6u); ++pass) {
                auto& region = patch[pass];
                if (!(plan >> region.left >> region.top >> region.right >> region.bottom)) {
                    throw std::runtime_error("Malformed partial pass region");
                }
            }
        }
    }
    return frames;
}

unsigned TimingSamples() {
    wchar_t value[8]{};
    const DWORD length = GetEnvironmentVariableW(L"VN_SHADER_TEST_GPU_ITERATIONS", value, 8);
    if (length == 0) {
        return 0;
    }
    if (length >= 8) {
        throw std::runtime_error("Invalid GPU timing sample count");
    }
    size_t parsed = 0;
    const unsigned count = std::stoul(value, &parsed);
    if (parsed != length || count > 300) {
        throw std::runtime_error("GPU timing sample count must be 0–300");
    }
    return count;
}

ComPtr<ID3D11Query> CreateQuery(ID3D11Device* device, D3D11_QUERY type) {
    D3D11_QUERY_DESC desc{type, 0};
    ComPtr<ID3D11Query> result;
    Check(device->CreateQuery(&desc, &result), "CreateQuery");
    return result;
}

template<typename T>
T ReadQuery(ID3D11DeviceContext* context, ID3D11Query* query) {
    T result{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    for (;;) {
        const HRESULT status = context->GetData(query, &result, sizeof(result), 0);
        Check(status, "GetData");
        if (status == S_OK) {
            return result;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error("GPU timestamp query timed out");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

uint32_t RequestedVendor() {
    const auto setting = EnvironmentPath(L"VN_SHADER_TEST_VENDOR").native();
    if (setting.empty()) {
        return 0;
    }
    size_t end = 0;
    const unsigned long value = std::stoul(setting, &end, 0);
    if (end != setting.size() || value > UINT16_MAX || value == 0) {
        throw std::runtime_error("Invalid requested DXGI adapter vendor");
    }
    return static_cast<uint32_t>(value);
}

ComPtr<IDXGIAdapter1> ChooseAdapter(uint32_t vendor) {
    ComPtr<IDXGIFactory1> factory;
    Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
    for (unsigned index = 0;; ++index) {
        ComPtr<IDXGIAdapter1> adapter;
        const auto status = factory->EnumAdapters1(index, &adapter);
        if (status == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        Check(status, "EnumAdapters1");
        DXGI_ADAPTER_DESC1 description{};
        Check(adapter->GetDesc1(&description), "GetDesc1");
        if (description.VendorId == vendor && (description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
            return adapter;
        }
    }
    throw std::runtime_error("Requested hardware vendor is not exposed by DXGI");
}

void Run(const Options& options) {
    const auto start = std::chrono::steady_clock::now();
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    if (options.warp && options.vendor) {
        throw std::runtime_error("WARP and explicit hardware vendor cannot be combined");
    }
    const auto requestedAdapter = options.vendor ? ChooseAdapter(options.vendor) : ComPtr<IDXGIAdapter1>{};
    Check(D3D11CreateDevice(
        requestedAdapter.Get(),
        requestedAdapter.Get() ? D3D_DRIVER_TYPE_UNKNOWN :
            (options.warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE),
        nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr, &context
    ), "D3D11CreateDevice");

    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC adapterDesc{};
    Check(device.As(&dxgiDevice), "IDXGIDevice query");
    Check(dxgiDevice->GetAdapter(&adapter), "GetAdapter");
    Check(adapter->GetDesc(&adapterDesc), "GetAdapter desc");
    D3D11_FEATURE_DATA_SHADER_MIN_PRECISION_SUPPORT minPrecision{};
    Check(device->CheckFeatureSupport(D3D11_FEATURE_SHADER_MIN_PRECISION_SUPPORT,
                                     &minPrecision, sizeof(minPrecision)),
          "Shader precision capability");
    std::cout << "GPU_ADAPTER " << adapterDesc.VendorId << ' ' << adapterDesc.DeviceId << ' '
              << minPrecision.AllOtherShaderStagesMinPrecision << '\n';

    const unsigned width = options.width;
    const unsigned height = options.height;
    const unsigned outWidth = width * 2;
    const unsigned outHeight = height * 2;
    const DXGI_FORMAT sourceFormat = options.bgra ? DXGI_FORMAT_B8G8R8A8_UNORM
                                                  : DXGI_FORMAT_R8G8B8A8_UNORM;
    const auto sourceBytes = ReadInput(options.source, sourceFormat);
    if (sourceBytes.size() != static_cast<size_t>(width) * height * 4) {
        throw std::runtime_error("Incorrect input RGBA byte count");
    }
    Texture source = CreateTexture(device.Get(), width, height, sourceBytes.data(), sourceFormat);
    Texture output = CreateTexture(device.Get(), outWidth, outHeight, nullptr);
    std::array<Texture, 8> features;
    if (!options.bilinear) {
        for (auto& texture : features) {
            texture = CreateTexture(device.Get(), width, height, nullptr);
        }
    }

    const Constants values{
        {width, height}, {outWidth, outHeight},
        {1.0f / width, 1.0f / height}, {1.0f / outWidth, 1.0f / outHeight},
        {2.0f, 2.0f}, {},
        {options.bounds[0], options.bounds[1], options.bounds[2], options.bounds[3]},
        options.feather, options.strength, options.dialogueMode, 0.0f,
    };
    D3D11_BUFFER_DESC constantsDesc{};
    constantsDesc.ByteWidth = sizeof(values);
    constantsDesc.Usage = D3D11_USAGE_DEFAULT;
    constantsDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA constantsData{};
    constantsData.pSysMem = &values;
    ComPtr<ID3D11Buffer> constants;
    Check(device->CreateBuffer(&constantsDesc, &constantsData, &constants), "CreateBuffer");
    ID3D11Buffer* constantBinding = constants.Get();

    std::array<ComPtr<ID3D11SamplerState>, 2> samplers;
    for (size_t index = 0; index < samplers.size(); ++index) {
        D3D11_SAMPLER_DESC samplerDesc{};
        samplerDesc.Filter = index == 0 ? D3D11_FILTER_MIN_MAG_MIP_POINT
                                        : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        samplerDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
        samplerDesc.MaxAnisotropy = 1;
        samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
        Check(device->CreateSamplerState(&samplerDesc, &samplers[index]), "CreateSamplerState");
    }
    ID3D11SamplerState* samplerBindings[] = {samplers[0].Get(), samplers[1].Get()};
    context->CSSetSamplers(0, 2, samplerBindings);

    struct Pass {
        std::array<ID3D11ShaderResourceView*, 5> reads{};
        std::array<ID3D11UnorderedAccessView*, 4> writes{};
        unsigned targetWidth = 0;
        unsigned targetHeight = 0;
        unsigned block = 0;
    };

    const unsigned passCount = options.bilinear ? 1 : 6;
    std::array<ComPtr<ID3D11ComputeShader>, 6> shaders;
    for (unsigned index = 0; index < passCount; ++index) {
        auto bytes = ReadBytes(options.shaderDir / (L"pass" + std::to_wstring(index + 1) + L".cso"));
        Check(device->CreateComputeShader(bytes.data(), bytes.size(), nullptr, &shaders[index]),
              "CreateComputeShader");
    }

    Texture fitted;
    Constants fitValues{};
    ComPtr<ID3D11Buffer> fitConstants;
    ComPtr<ID3D11ComputeShader> fitShader;
    ID3D11Texture2D* finalOutput = output.surface.Get();
    const unsigned readbackWidth = options.fitWidth ? options.fitWidth : outWidth;
    const unsigned readbackHeight = options.fitHeight ? options.fitHeight : outHeight;
    if (options.fitWidth && options.fitHeight) {
        auto fitBytes = ReadBytes(options.shaderDir.parent_path() / L"fit" / L"pass1.cso");
        Check(device->CreateComputeShader(fitBytes.data(), fitBytes.size(), nullptr, &fitShader),
              "Create fitted Bicubic shader");
        fitted = CreateTexture(device.Get(), readbackWidth, readbackHeight, nullptr);
        fitValues = Constants{
            {outWidth, outHeight}, {readbackWidth, readbackHeight},
            {1.0f / outWidth, 1.0f / outHeight},
            {1.0f / readbackWidth, 1.0f / readbackHeight},
            {static_cast<float>(readbackWidth) / outWidth,
             static_cast<float>(readbackHeight) / outHeight},
            {},
            {options.bounds[0], options.bounds[1], options.bounds[2], options.bounds[3]},
            options.feather, options.strength, options.dialogueMode, 0.0f,
        };
        if (!options.compiledShaderPlanner.empty()) {
            // Actual MagpieFX packs the two dynamic Bicubic parameters directly after __scale.
            fitValues.padScale[0] = 0.33f;
            fitValues.padScale[1] = 0.33f;
        }
        constantsData.pSysMem = &fitValues;
        Check(device->CreateBuffer(&constantsDesc, &constantsData, &fitConstants),
              "Create fitted constants");
        finalOutput = fitted.surface.Get();
    }

    ID3D11ShaderResourceView* nullReads[5]{};
    ID3D11UnorderedAccessView* nullWrites[4]{};
    const uint32_t zeroOrigin[4]{};
    D3D11_BUFFER_DESC originDesc{};
    originDesc.ByteWidth = sizeof(zeroOrigin);
    originDesc.Usage = D3D11_USAGE_DEFAULT;
    originDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA originInitial{};
    originInitial.pSysMem = zeroOrigin;
    ComPtr<ID3D11Buffer> groupOrigin;
    Check(device->CreateBuffer(&originDesc, &originInitial, &groupOrigin),
          "Create group origin buffer");
    ID3D11Buffer* originBinding = groupOrigin.Get();
    context->CSSetConstantBuffers(2, 1, &originBinding);

    auto dispatchGroups = [&](unsigned outputWidth, unsigned outputHeight, unsigned block,
                              const Region* patch) {
        if (patch) {
            if (patch->left >= patch->right || patch->top >= patch->bottom
                || patch->right > outputWidth || patch->bottom > outputHeight
                || patch->left % block != 0 || patch->top % block != 0) {
                throw std::runtime_error("Invalid partial tile geometry");
            }
            const uint32_t tile[4]{patch->left / block, patch->top / block, 0, 0};
            context->UpdateSubresource(groupOrigin.Get(), 0, nullptr, tile, 0, 0);
            outputWidth = patch->right - patch->left;
            outputHeight = patch->bottom - patch->top;
        }
        context->Dispatch((outputWidth + block - 1) / block,
                          (outputHeight + block - 1) / block, 1);
    };
    auto drawIndirect = [](const IndirectPlan* plan, unsigned pass) {
        if (plan->RegionCount() == 1) {
            plan->Dispatch(pass);
            return;
        }
        for (unsigned region = 0; region < plan->RegionCount(); ++region) {
            plan->BindRegion(region);
            plan->Dispatch(pass, region);
        }
    };
    auto drawNative = [&](const Patch* patch, const IndirectPlan* indirect) {
        context->CSSetConstantBuffers(0, 1, &constantBinding);
        if (!options.compiledShaderPlanner.empty()) {
            context->CSSetSamplers(0, 2, samplerBindings);
        }
        for (unsigned index = 0; index < passCount; ++index) {
            Pass pass;
            pass.targetWidth = width;
            pass.targetHeight = height;
            pass.block = 8;
            if (options.bilinear || index == 5) {
                pass.targetWidth = outWidth;
                pass.targetHeight = outHeight;
                pass.block = 16;
                pass.reads[0] = source.read.Get();
                pass.writes[0] = output.write.Get();
                if (!options.bilinear) {
                    for (unsigned offset = 0; offset < 4; ++offset) {
                        pass.reads[1 + offset] = features[offset].read.Get();
                    }
                }
            } else {
                if (index == 0) {
                    pass.reads[0] = source.read.Get();
                }
                for (unsigned offset = 0; offset < 4; ++offset) {
                    if (index > 0) {
                        pass.reads[offset] = features[(index % 2 == 0 ? 4 : 0) + offset].read.Get();
                    }
                    pass.writes[offset] = features[(index % 2 == 0 ? 0 : 4) + offset].write.Get();
                }
            }

            context->CSSetShaderResources(0, static_cast<UINT>(pass.reads.size()), pass.reads.data());
            context->CSSetUnorderedAccessViews(0, static_cast<UINT>(pass.writes.size()),
                                              pass.writes.data(), nullptr);
            context->CSSetShader(shaders[index].Get(), nullptr, 0);
            if (indirect) {
                drawIndirect(indirect, index);
            } else {
                dispatchGroups(pass.targetWidth, pass.targetHeight, pass.block,
                               patch ? &(*patch)[index] : nullptr);
            }
            context->CSSetShaderResources(0, 5, nullReads);
            context->CSSetUnorderedAccessViews(0, 4, nullWrites, nullptr);
        }
    };
    auto drawFit = [&](const Patch* patch, const IndirectPlan* indirect) {
        auto* fitBuffer = fitConstants.Get();
        ID3D11ShaderResourceView* fitInputs[]{output.read.Get(), source.read.Get()};
        auto* fitOutput = fitted.write.Get();
        context->CSSetConstantBuffers(0, 1, &fitBuffer);
        if (!options.compiledShaderPlanner.empty()) {
            // The standalone fixture wrapper uses s1. EffectCompiler emits Bicubic at s0.
            context->CSSetSamplers(0, 1, samplerBindings + 1);
        }
        context->CSSetShaderResources(0, 2, fitInputs);
        context->CSSetUnorderedAccessViews(0, 1, &fitOutput, nullptr);
        context->CSSetShader(fitShader.Get(), nullptr, 0);
        if (indirect) {
            drawIndirect(indirect, 6);
        } else {
            dispatchGroups(readbackWidth, readbackHeight, 16, patch ? &(*patch)[6] : nullptr);
        }
        context->CSSetShaderResources(0, 5, nullReads);
        context->CSSetUnorderedAccessViews(0, 4, nullWrites, nullptr);
    };
    auto dispatch = [&](const Patch* patch = nullptr, const IndirectPlan* indirect = nullptr) {
        drawNative(patch, indirect);
        if (fitShader) {
            drawFit(patch, indirect);
        }
    };

    Texture indirectReference;
    IndirectPlan indirect;
    if (!options.indirectDirectory.empty() || options.timingIndirect) {
        if (options.bilinear || !options.partialDirectory.empty()
            || (!options.indirectDirectory.empty() && options.timingSamples)
            || (options.timingIndirect && !options.timingSamples)) {
            throw std::runtime_error("Invalid combination of indirect test modes");
        }
        indirectReference = CreateTexture(device.Get(), width, height, nullptr, sourceFormat, false);
        const auto planDirectory = options.compiledShaderPlanner.empty()
            ? options.shaderDir.parent_path() / L"planner" : options.compiledShaderPlanner;
        indirect.Initialize(context.Get(), planDirectory,
                            width, height, options.fitWidth, options.fitHeight, options.multiRegion);
        indirect.Prepare(nullptr, source.read.Get(), true);
        dispatch(nullptr, &indirect);
        indirect.UnbindOrigins();
        context->CopyResource(indirectReference.surface.Get(), source.surface.Get());
    }
    if (options.timingSamples == 0 && options.indirectDirectory.empty()) {
        dispatch();
    }
    if (options.timingSamples != 0) {
        Texture peer;
        Texture initial;
        if (!options.timingPeer.empty()) {
            const auto bytes = ReadInput(options.timingPeer, sourceFormat);
            if (bytes.size() != sourceBytes.size()) {
                throw std::runtime_error("Timing peer has the wrong byte count");
            }
            peer = CreateTexture(device.Get(), width, height, bytes.data(), sourceFormat);
            initial = CreateTexture(device.Get(), width, height, sourceBytes.data(), sourceFormat);
        }
        const auto uploadBeforeTiming = [&](unsigned stage) {
            if (peer.surface) {
                context->CopyResource(source.surface.Get(), (stage % 2 ? initial : peer).surface.Get());
            }
        };
        const auto drawTimed = [&] {
            if (!options.timingIndirect) {
                dispatch();
                return;
            }
            indirect.Prepare(indirectReference.read.Get(), source.read.Get(), false);
            dispatch(nullptr, &indirect);
            indirect.UnbindOrigins();
            context->CopyResource(indirectReference.surface.Get(), source.surface.Get());
        };
        constexpr unsigned warmup = 8;
        for (unsigned i = 0; i < warmup; ++i) {
            uploadBeforeTiming(i);
            drawTimed();
        }
        auto disjoint = CreateQuery(device.Get(), D3D11_QUERY_TIMESTAMP_DISJOINT);
        struct Timestamps {
            ComPtr<ID3D11Query> start;
            ComPtr<ID3D11Query> end;
        };
        std::vector<Timestamps> measurements;
        measurements.reserve(options.timingSamples);
        std::vector<double> submissionTimes;
        submissionTimes.reserve(options.timingSamples);
        for (unsigned i = 0; i < options.timingSamples; ++i) {
            measurements.push_back({CreateQuery(device.Get(), D3D11_QUERY_TIMESTAMP),
                                    CreateQuery(device.Get(), D3D11_QUERY_TIMESTAMP)});
        }
        context->Begin(disjoint.Get());
        unsigned stage = 0;
        for (const auto& measurement : measurements) {
            uploadBeforeTiming(stage++);
            context->End(measurement.start.Get());
            const auto submittedFrom = std::chrono::steady_clock::now();
            drawTimed();
            submissionTimes.push_back(std::chrono::duration<double, std::micro>(
                std::chrono::steady_clock::now() - submittedFrom).count());
            context->End(measurement.end.Get());
        }
        context->End(disjoint.Get());
        context->Flush();
        const auto clock = ReadQuery<D3D11_QUERY_DATA_TIMESTAMP_DISJOINT>(context.Get(), disjoint.Get());
        if (clock.Disjoint || clock.Frequency == 0) {
            throw std::runtime_error("GPU disjoint timestamps cannot be compared");
        }
        std::cout << "GPU_MS";
        for (const auto& measurement : measurements) {
            const auto begin = ReadQuery<uint64_t>(context.Get(), measurement.start.Get());
            const auto end = ReadQuery<uint64_t>(context.Get(), measurement.end.Get());
            if (end <= begin) {
                throw std::runtime_error("GPU timestamps did not advance");
            }
            std::cout << ' ' << (1000.0 * (end - begin) / clock.Frequency);
        }
        std::cout << '\n';
        std::cout << "CPU_US";
        for (const double microseconds : submissionTimes) {
            std::cout << ' ' << microseconds;
        }
        std::cout << '\n';
    }

    D3D11_TEXTURE2D_DESC readbackDesc{};
    finalOutput->GetDesc(&readbackDesc);
    readbackDesc.Usage = D3D11_USAGE_STAGING;
    readbackDesc.BindFlags = 0;
    readbackDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> readback;
    Check(device->CreateTexture2D(&readbackDesc, nullptr, &readback), "Create readback texture");
    auto writeOutput = [&](const fs::path& outputPath) {
        context->CopyResource(readback.Get(), finalOutput);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        Check(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Map readback");
        std::ofstream file(outputPath, std::ios::out | std::ios::binary);
        for (uint32_t row = 0; row < readbackHeight; ++row) {
            const auto* rowData = static_cast<const char*>(mapped.pData) + row * mapped.RowPitch;
            file.write(rowData, readbackWidth * 4);
        }
        context->Unmap(readback.Get(), 0);
        if (!file) {
            throw std::runtime_error("Could not write readback output");
        }
    };
    writeOutput(options.output);
    if (!options.partialDirectory.empty()) {
        if (options.bilinear || options.timingSamples != 0) {
            throw std::runtime_error("Partial replay requires six CuNNy passes without timing");
        }
        const auto frames = ReadPlan(options.partialDirectory, static_cast<bool>(fitShader));
        for (size_t index = 0; index < frames.size(); ++index) {
            const std::wstring number = std::to_wstring(index + 1);
            const auto uploaded = ReadInput(options.partialDirectory / (L"source_" + number + L".rgba"), sourceFormat);
            if (uploaded.size() != sourceBytes.size()) {
                throw std::runtime_error("Partial source has the wrong byte count");
            }
            context->UpdateSubresource(source.surface.Get(), 0, nullptr, uploaded.data(), width * 4, 0);
            for (const auto& patch : frames[index]) {
                dispatch(&patch);
            }
            writeOutput(options.partialDirectory / (L"partial_" + number + L".rgba"));
        }
    }
    if (!options.indirectDirectory.empty()) {
        std::ifstream frames(options.indirectDirectory / L"frames.txt");
        unsigned count = 0;
        if (!(frames >> count) || !count || count > 12) {
            throw std::runtime_error("Invalid indirect frame count");
        }
        for (unsigned index = 1; index <= count; ++index) {
            const std::wstring number = std::to_wstring(index);
            const auto uploaded = ReadInput(options.indirectDirectory / (L"source_" + number + L".rgba"), sourceFormat);
            if (uploaded.size() != sourceBytes.size()) {
                throw std::runtime_error("Indirect source has the wrong byte count");
            }
            context->UpdateSubresource(source.surface.Get(), 0, nullptr, uploaded.data(), width * 4, 0);
            indirect.Prepare(indirectReference.read.Get(), source.read.Get(), false);
            dispatch(nullptr, &indirect);
            indirect.UnbindOrigins();
            context->CopyResource(indirectReference.surface.Get(), source.surface.Get());
            writeOutput(options.indirectDirectory / (L"indirect_" + number + L".rgba"));
            std::ofstream planOutput(options.indirectDirectory / (L"args_" + number + L".txt"));
            for (uint32_t value : indirect.ReadbackArgumentsForTest()) {
                planOutput << value << '\n';
            }
            if (!planOutput) {
                throw std::runtime_error("Could not write indirect diagnostic arguments");
            }
        }
    }
    context->ClearState();
    context->Flush();
    const double elapsed = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count();
    std::cout << "Read back " << readbackWidth << 'x' << readbackHeight
              << " in " << elapsed << " ms wall time including setup/readback.\n";
}
}

int wmain(int argc, wchar_t** argv) {
    if (argc != 14 && argc != 16) {
        std::cerr << "Expected shader directory, source, output, width, height, four bounds, "
                     "feather, strength, render type (0 neural, 1 bilinear, 2 neural range clamp), warp flag, and optional fitted dimensions.\n";
        return 2;
    }
    try {
        Options options{
            argv[1], argv[2], argv[3], static_cast<unsigned>(std::stoul(argv[4])),
            static_cast<unsigned>(std::stoul(argv[5])),
            {std::stof(argv[6]), std::stof(argv[7]), std::stof(argv[8]), std::stof(argv[9])},
            std::stof(argv[10]), std::stof(argv[11]), std::wstring(argv[12]) == L"1",
            std::wstring(argv[13]) == L"1",
            std::wstring(argv[12]) == L"2" ? 1 : 0,
            argc == 16 ? static_cast<unsigned>(std::stoul(argv[14])) : 0,
            argc == 16 ? static_cast<unsigned>(std::stoul(argv[15])) : 0,
            TimingSamples(), EnvironmentPath(L"VN_SHADER_TEST_PARTIAL_DIR"),
            EnvironmentPath(L"VN_SHADER_TEST_INDIRECT_DIR"),
            EnvironmentPath(L"VN_SHADER_TEST_TIMING_PEER"),
            EnvironmentPath(L"VN_SHADER_TEST_TIMING_GPU_PLAN") == L"1", RequestedVendor(),
            EnvironmentPath(L"VN_SHADER_TEST_BGRA8") == L"1",
            EnvironmentPath(L"VN_SHADER_TEST_COMPILED_PLANNER"),
            EnvironmentPath(L"VN_SHADER_TEST_MULTI_PLAN") == L"1",
        };
        if (options.width == 0 || options.height == 0 || options.width > 8192
            || options.height > 8192) {
            throw std::runtime_error("Invalid input dimensions");
        }
        if ((argc == 16 && (!options.fitWidth || !options.fitHeight))
            || options.fitWidth > 16384 || options.fitHeight > 16384) {
            throw std::runtime_error("Invalid fitted dimensions");
        }
        Run(options);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
