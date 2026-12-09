#include "pch.h"
#include "EffectCompiler.h"
#include "EffectDesc.h"
#include "Logger.h"
#include "VnDirtyRegions.h"

#include <d3d11shader.h>
#include <d3dcompiler.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

using namespace Magpie;

namespace {

void Require(bool condition, const char* explanation) {
    if (!condition) {
        throw std::runtime_error(explanation);
    }
}

void VerifyBindings(const EffectDesc& effect, bool expectsOrigin, bool expectsIndirect = false) {
    for (const EffectPassDesc& pass : effect.passes) {
        winrt::com_ptr<ID3D11ShaderReflection> reflection;
        Require(SUCCEEDED(D3DReflect(pass.cso->GetBufferPointer(), pass.cso->GetBufferSize(),
                                    IID_PPV_ARGS(reflection.put()))),
                "Could not reflect compiled compute shader");
        D3D11_SHADER_INPUT_BIND_DESC slot{};
        const HRESULT found = reflection->GetResourceBindingDescByName("__VnDispatchOrigin", &slot);
        if (expectsOrigin) {
            Require(SUCCEEDED(found) && slot.BindPoint == 2 && slot.Type == D3D_SIT_CBUFFER,
                    "Compiled shader did not bind the VN origin to b2");
        } else {
            Require(FAILED(found), "Shader unexpectedly binds the VN b2 origin");
        }
        const HRESULT gpuFound = reflection->GetResourceBindingDescByName("__vnIndirectOrigins", &slot);
        if (expectsIndirect) {
            Require(SUCCEEDED(gpuFound) && slot.BindPoint == 15 && slot.Type == D3D_SIT_BYTEADDRESS,
                    "GPU-owned shader did not bind a raw origin SRV at t15");
        } else {
            Require(FAILED(gpuFound), "Shader unexpectedly reads indirect origins on t15");
        }
    }
}

void ExportPasses(const EffectDesc& effect, const std::filesystem::path& output) {
    std::filesystem::create_directories(output);
    for (size_t index = 0; index < effect.passes.size(); ++index) {
        std::ofstream file(output / ("pass" + std::to_string(index + 1) + ".cso"),
                           std::ios::binary);
        auto* blob = effect.passes[index].cso.get();
        file.write(static_cast<const char*>(blob->GetBufferPointer()), blob->GetBufferSize());
        Require(bool(file), "Could not export the actual EffectCompiler CSO");
    }
}

void CompareCompile(std::string_view name, std::string_view digest, size_t passes,
                    bool allowCpu = true, std::string_view exportSubdirectory = {},
                    bool fp16 = false) {
    const auto stockFlags = fp16 ? EffectCompilerFlags::None : EffectCompilerFlags::NoFP16;
    const auto vnFlags = stockFlags | EffectCompilerFlags::VnDispatchOrigin;
    const auto gpuFlags = stockFlags | EffectCompilerFlags::VnIndirectDispatch;
    const std::filesystem::path output = fp16 ? "emitted-min16" : "emitted-fp32";
    EffectDesc stock;
    stock.name = name;
    std::string_view information = "stale value";
    Require(!EffectCompiler::Compile(stock, stockFlags, nullptr, &information)
            && information.empty() && !EffectCompiler::HasVnDispatchOrigin(stock),
            "Stock compile or cleared output metadata failed");
    Require(stock.passes.size() == passes, "Stock effect compiled unexpected pass count");
    VerifyBindings(stock, false);
    if (!exportSubdirectory.empty()) {
        ExportPasses(stock, output / "full" / exportSubdirectory);
    }

    for (unsigned retry = 0; retry < 2; ++retry) {
        EffectDesc region;
        region.name = name;
        const uint32_t regionStatus = EffectCompiler::Compile(region, vnFlags, nullptr, &information);
        if (allowCpu) {
            Require(!regionStatus && information == digest && EffectCompiler::HasVnDispatchOrigin(region),
                    "VN compiler or expected source identity failed");
            Require(region.passes.size() == passes, "VN effect compiled unexpected pass count");
            VerifyBindings(region, true);
        } else {
            Require(regionStatus && information.empty() && !EffectCompiler::HasVnDispatchOrigin(region),
                    "GPU-only source was accepted for the b2 ABI");
        }

        EffectDesc gpu;
        gpu.name = name;
        Require(!EffectCompiler::Compile(gpu, gpuFlags, nullptr, &information)
                && information == digest && EffectCompiler::HasVnIndirectDispatch(gpu)
                && !EffectCompiler::HasVnDispatchOrigin(gpu),
                "GPU-owned compiler mode or source identity failed");
        Require(gpu.passes.size() == passes, "GPU-owned effect compiled unexpected pass count");
        VerifyBindings(gpu, false, true);
        if (!retry && !exportSubdirectory.empty()) {
            ExportPasses(gpu, output / "indirect" / exportSubdirectory);
        }
    }
    EffectDesc invalidCombined{};
    invalidCombined.name = name;
    Require(EffectCompiler::Compile(invalidCombined, vnFlags | gpuFlags, nullptr, &information)
            && information.empty(), "Combined CPU and GPU origin modes accepted");
}

void CompareBitmapFitIdentity() {
    constexpr auto plain = EffectCompilerFlags::NoFP16;
    constexpr auto checked = plain | EffectCompilerFlags::VerifyVnBitmapFit;
    EffectDesc stock;
    stock.name = "Bicubic";
    Require(!EffectCompiler::Compile(stock, plain) && stock.passes.size() == 1,
            "Could not compile ordinary Bicubic");

    EffectDesc verified;
    verified.name = "Bicubic";
    std::string_view identity;
    Require(!EffectCompiler::Compile(verified, checked, nullptr, &identity)
            && identity == VnDirtyGraph::BicubicSourceSha256 && verified.passes.size() == 1,
            "Bitmap fit did not authenticate the exact Bicubic source");
    VerifyBindings(verified, false);
    const auto& a = stock.passes[0].cso;
    const auto matchesStock = [&](const EffectDesc& effect) {
        const auto& other = effect.passes[0].cso;
        return a->GetBufferSize() == other->GetBufferSize()
            && std::memcmp(a->GetBufferPointer(), other->GetBufferPointer(), a->GetBufferSize()) == 0;
    };
    EffectDesc uncached;
    uncached.name = "Bicubic";
    Require(matchesStock(verified)
            && !EffectCompiler::Compile(uncached, checked | EffectCompilerFlags::NoCache, nullptr, &identity)
            && uncached.passes.size() == 1 && matchesStock(uncached),
            "A metadata-only bitmap identity check changed the ordinary Bicubic CSO");

    EffectDesc mixed;
    mixed.name = "Bicubic";
    Require(EffectCompiler::Compile(mixed, checked | EffectCompilerFlags::VnIndirectDispatch,
                                    nullptr, &identity) && identity.empty(),
            "Bitmap proof incorrectly combined with t15 regions");
    EffectDesc metadataOnly;
    metadataOnly.name = "Bicubic";
    Require(EffectCompiler::Compile(metadataOnly, checked | EffectCompilerFlags::NoCompile,
                                    nullptr, &identity) && identity.empty(),
            "Bitmap source verified without compiling the effect");
    EffectDesc wrong;
    wrong.name = R"(CuNNy2\CuNNy-4x16-NVL)";
    Require(EffectCompiler::Compile(wrong, checked, nullptr, &identity) && identity.empty(),
            "Unrelated source accepted for bitmap fit");
}

void CheckEditedSource(std::string_view name, const std::filesystem::path& asset) {
    std::string bytes;
    {
        std::ifstream original(asset, std::ios::in | std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(original), {});
    }
    Require(!bytes.empty(), "Missing original shader in scratch directory");
    const auto write = [&](std::string_view contents) {
        std::ofstream edited(asset, std::ios::binary);
        edited.write(contents.data(), contents.size());
        Require(bool(edited), "Could not write/restore private scratch shader");
    };

    std::string crlf;
    crlf.reserve(bytes.size() + 1024);
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (bytes[i] == '\n' && (!i || bytes[i - 1] != '\r')) {
            crlf += '\r';
        }
        crlf += bytes[i];
    }
    write(crlf);
    EffectDesc converted;
    converted.name = name;
    std::string_view convertedIdentity;
    const bool acceptsCrlf = !EffectCompiler::Compile(converted,
        EffectCompilerFlags::NoFP16 | EffectCompilerFlags::VnIndirectDispatch,
        nullptr, &convertedIdentity) && !convertedIdentity.empty();

    // An edit to the contents of an existing comment leaves the ordinary cache key unchanged.
    std::string edited = bytes;
    const auto comment = edited.find("https://github.com/");
    Require(comment != std::string::npos, "Expected shader attribution comment not found");
    edited.replace(comment, std::string_view("https").size(), "HTTPS");
    write(edited);
    bool refused = true;
    for (const auto mode : {EffectCompilerFlags::VnDispatchOrigin,
                            EffectCompilerFlags::VnIndirectDispatch,
                            EffectCompilerFlags::VerifyVnBitmapFit}) {
        if (mode == EffectCompilerFlags::VerifyVnBitmapFit && name != "Bicubic") {
            continue;
        }
        EffectDesc modified;
        modified.name = name;
        std::string_view information = "stale";
        const auto flags = EffectCompilerFlags::NoFP16 | mode;
        refused &= EffectCompiler::Compile(modified, flags, nullptr, &information) != 0
            && information.empty() && !EffectCompiler::HasVnDispatchOrigin(modified)
            && !EffectCompiler::HasVnIndirectDispatch(modified);
    }
    EffectDesc fallback;
    fallback.name = name;
    const bool canFallback = !EffectCompiler::Compile(fallback, EffectCompilerFlags::NoFP16)
        && !EffectCompiler::HasVnDispatchOrigin(fallback)
        && !EffectCompiler::HasVnIndirectDispatch(fallback);
    write(bytes);
    Require(acceptsCrlf && refused && canFallback,
            "Normalized/edited source guard or exact full-frame fallback failed");
}

}

int main() {
    // This harness runs only in its isolated copied-effects directory.
    try {
        Require(std::filesystem::exists(".vn-effect-abi-test-scratch")
                && std::filesystem::current_path().filename() == "compiler-abi-test",
                "Run in the marked test directory with a private copy of the assets");
        std::filesystem::create_directory("logs");
        Logger::Get().Initialize(spdlog::level::info, L"logs\\effect-abi.log", 500000, 1);
        constexpr std::string_view STOCK = R"(CuNNy2\CuNNy-4x16-NVL)";
        constexpr std::string_view DIALOGUE = R"(VisualNovel\CuNNy-4x16-NVL-Dialogue)";
        CompareCompile(DIALOGUE, VnDirtyGraph::CuNNySourceSha256, 6);
        for (bool fp16 : {false, true}) {
            CompareCompile(STOCK, VnDirtyGraph::StockCuNNySourceSha256, 6, false, "cunny", fp16);
            CompareCompile("Bicubic", VnDirtyGraph::BicubicSourceSha256, 1, true, "fit", fp16);
        }
        CompareBitmapFitIdentity();
        CheckEditedSource(DIALOGUE, "effects/VisualNovel/CuNNy-4x16-NVL-Dialogue.hlsl");
        CheckEditedSource(STOCK, "effects/CuNNy2/CuNNy-4x16-NVL.hlsl");
        CheckEditedSource("Bicubic", "effects/Bicubic.hlsl");
        Logger::Get().Flush();
        std::cout << "Actual EffectCompiler stock/b2/t15 reflection, opt-in cache and edited-source guard passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
