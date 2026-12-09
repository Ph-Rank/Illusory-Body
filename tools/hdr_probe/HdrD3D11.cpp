// SPDX-License-Identifier: GPL-3.0-only

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;

void Check(HRESULT result, const char* operation) {
    if (FAILED(result)) {
        throw std::runtime_error(std::string(operation) + " failed with HRESULT "
                                 + std::to_string(result));
    }
}

unsigned ParseUnsigned(const wchar_t* value) {
    size_t end = 0;
    const auto parsed = std::stoul(value, &end, 0);
    if (value[0] == L'-' || value[end] != L'\0') {
        throw std::invalid_argument("Invalid unsigned argument");
    }
    return parsed;
}

float ParseFloat(const wchar_t* value, float low, float high) {
    size_t end = 0;
    const float parsed = std::stof(value, &end);
    if (!std::isfinite(parsed) || parsed < low || parsed > high || value[end] != L'\0') {
        throw std::invalid_argument("Invalid floating point argument");
    }
    return parsed;
}

ComPtr<IDXGIAdapter1> FindAdapter(unsigned vendor) {
    ComPtr<IDXGIFactory1> factory;
    Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "Create DXGI factory");
    for (unsigned index = 0; ; ++index) {
        ComPtr<IDXGIAdapter1> adapter;
        const HRESULT enumerated = factory->EnumAdapters1(index, &adapter);
        if (enumerated == DXGI_ERROR_NOT_FOUND) {
            return {};
        }
        Check(enumerated, "Enumerate adapter");
        DXGI_ADAPTER_DESC1 desc{};
        Check(adapter->GetDesc1(&desc), "Read adapter descriptor");
        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && desc.VendorId == vendor) {
            return adapter;
        }
    }
}

void WriteAdapter(ID3D11Device* device) {
    ComPtr<IDXGIDevice> dxgi;
    Check(device->QueryInterface(IID_PPV_ARGS(&dxgi)), "Read device DXGI interface");
    ComPtr<IDXGIAdapter> adapter;
    Check(dxgi->GetAdapter(&adapter), "Read actual DXGI adapter");
    DXGI_ADAPTER_DESC desc{};
    Check(adapter->GetDesc(&desc), "Read actual DXGI adapter descriptor");
    std::cout << "adapter=" << std::hex << desc.VendorId << ':' << desc.DeviceId << std::dec << '\n';
}

struct alignas(16) Settings {
    unsigned width;
    unsigned height;
    float scale;
    float knee;
    unsigned useShoulder;
    unsigned padding[3]{};
};

static_assert(sizeof(Settings) == 32);

std::vector<uint8_t> ReadHalfTexture(const std::filesystem::path& path, const Settings& settings) {
    const size_t size = size_t(settings.width) * settings.height * 8;
    std::ifstream source(path, std::ios::binary | std::ios::ate);
    if (!source || source.tellg() != std::streamoff(size)) {
        throw std::runtime_error("Input size must equal width × height × 8 bytes");
    }
    source.seekg(0);
    std::vector<uint8_t> bytes(size);
    source.read(reinterpret_cast<char*>(bytes.data()), std::streamsize(size));
    if (!source) {
        throw std::runtime_error("Read FP16 input");
    }
    return bytes;
}

void Convert(const std::filesystem::path& shader, const std::filesystem::path& input,
             const std::filesystem::path& output, const Settings& settings, const wchar_t* selection) {
    const bool warp = std::wstring_view(selection) == L"warp";
    ComPtr<IDXGIAdapter1> requested;
    if (!warp && std::wstring_view(selection) != L"default") {
        requested = FindAdapter(ParseUnsigned(selection));
        if (!requested) {
            throw std::runtime_error("The requested hardware adapter is not available");
        }
    }
    constexpr D3D_FEATURE_LEVEL featureLevel = D3D_FEATURE_LEVEL_11_0;
    const auto driver = requested ? D3D_DRIVER_TYPE_UNKNOWN
        : (warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE);
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    Check(D3D11CreateDevice(requested.Get(), driver, nullptr, 0, &featureLevel, 1,
                            D3D11_SDK_VERSION, &device, nullptr, &context), "Create D3D11 device");
    WriteAdapter(device.Get());

    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> errors;
    const HRESULT compiled = D3DCompileFromFile(shader.c_str(), nullptr, nullptr, "Main", "cs_5_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS, 0, &code, &errors);
    if (errors) {
        std::cerr.write(static_cast<const char*>(errors->GetBufferPointer()),
                        std::streamsize(errors->GetBufferSize()));
    }
    Check(compiled, "Compile scRGB conversion");
    ComPtr<ID3D11ComputeShader> compute;
    Check(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr,
                                     &compute), "Create scRGB conversion shader");

    const auto data = ReadHalfTexture(input, settings);
    D3D11_TEXTURE2D_DESC texture{};
    texture.Width = settings.width;
    texture.Height = settings.height;
    texture.MipLevels = 1;
    texture.ArraySize = 1;
    texture.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    texture.SampleDesc.Count = 1;
    texture.Usage = D3D11_USAGE_IMMUTABLE;
    texture.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA upload{data.data(), settings.width * 8, 0};
    ComPtr<ID3D11Texture2D> source;
    Check(device->CreateTexture2D(&texture, &upload, &source), "Create FP16 source texture");
    ComPtr<ID3D11ShaderResourceView> read;
    Check(device->CreateShaderResourceView(source.Get(), nullptr, &read), "Create FP16 source SRV");

    texture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texture.Usage = D3D11_USAGE_DEFAULT;
    texture.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    ComPtr<ID3D11Texture2D> destination;
    Check(device->CreateTexture2D(&texture, nullptr, &destination), "Create SDR output texture");
    ComPtr<ID3D11UnorderedAccessView> write;
    Check(device->CreateUnorderedAccessView(destination.Get(), nullptr, &write), "Create SDR output UAV");

    D3D11_BUFFER_DESC constantDesc{};
    constantDesc.ByteWidth = sizeof(Settings);
    constantDesc.Usage = D3D11_USAGE_IMMUTABLE;
    constantDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA constants{&settings, 0, 0};
    ComPtr<ID3D11Buffer> buffer;
    Check(device->CreateBuffer(&constantDesc, &constants, &buffer), "Create conversion settings");
    context->CSSetShader(compute.Get(), nullptr, 0);
    context->CSSetConstantBuffers(0, 1, buffer.GetAddressOf());
    context->CSSetShaderResources(0, 1, read.GetAddressOf());
    context->CSSetUnorderedAccessViews(0, 1, write.GetAddressOf(), nullptr);
    context->Dispatch((settings.width + 15) / 16, (settings.height + 15) / 16, 1);
    context->ClearState();

    texture.Usage = D3D11_USAGE_STAGING;
    texture.BindFlags = 0;
    texture.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    Check(device->CreateTexture2D(&texture, nullptr, &staging), "Create diagnostic SDR readback");
    context->CopyResource(staging.Get(), destination.Get());
    std::ofstream rgba(output, std::ios::binary);
    if (!rgba) {
        throw std::runtime_error("Open output RGBA file");
    }
    D3D11_MAPPED_SUBRESOURCE map{};
    Check(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map), "Read back composited SDR texture");
    const auto* row = static_cast<const char*>(map.pData);
    for (unsigned y = 0; y < settings.height; ++y) {
        rgba.write(row + size_t(y) * map.RowPitch, settings.width * 4);
    }
    context->Unmap(staging.Get(), 0);
    if (!rgba) {
        throw std::runtime_error("Write output RGBA file");
    }
}

const wchar_t* ModeName(DISPLAYCONFIG_ADVANCED_COLOR_MODE mode) {
    switch (mode) {
    case DISPLAYCONFIG_ADVANCED_COLOR_MODE_SDR: return L"SDR";
    case DISPLAYCONFIG_ADVANCED_COLOR_MODE_WCG: return L"WCG";
    case DISPLAYCONFIG_ADVANCED_COLOR_MODE_HDR: return L"HDR";
    default: return L"unknown";
    }
}

std::vector<DISPLAYCONFIG_PATH_INFO> ReadDisplayPaths() {
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        UINT32 pathCount = 0, modeCount = 0;
        auto status = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
        if (status != ERROR_SUCCESS) {
            throw std::runtime_error("GetDisplayConfigBufferSizes status " + std::to_string(status));
        }
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
        status = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(),
                                    &modeCount, modes.data(), nullptr);
        if (status == ERROR_SUCCESS) {
            paths.resize(pathCount);
            return paths;
        }
        if (status != ERROR_INSUFFICIENT_BUFFER) {
            throw std::runtime_error("QueryDisplayConfig status " + std::to_string(status));
        }
    }
    throw std::runtime_error("Display topology changed during every read attempt");
}

bool DescribeDisplays() {
    const auto paths = ReadDisplayPaths();
    for (const auto& path : paths) {
        const auto& source = path.sourceInfo;
        const auto& target = path.targetInfo;
        DISPLAYCONFIG_SOURCE_DEVICE_NAME name{};
        name.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(name), source.adapterId,
                       source.id};
        const auto nameStatus = DisplayConfigGetDeviceInfo(&name.header);

        DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2 color{};
        color.header = {DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2, sizeof(color),
                        target.adapterId, target.id};
        const auto colorStatus = DisplayConfigGetDeviceInfo(&color.header);

        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL, sizeof(white), target.adapterId,
                        target.id};
        const auto whiteStatus = DisplayConfigGetDeviceInfo(&white.header);

        std::wcout << L"display=" << (nameStatus == ERROR_SUCCESS ? name.viewGdiDeviceName : L"unknown")
                   << L" target=" << target.id << L" advanced_status=" << colorStatus
                   << L" mode=" << (colorStatus == ERROR_SUCCESS ? ModeName(color.activeColorMode) : L"unknown")
                   << L" white_status=" << whiteStatus;
        if (whiteStatus == ERROR_SUCCESS) {
            std::wcout << L" platform_sdr_white_nits=" << white.SDRWhiteLevel * (80.0 / 1000.0);
        }
        std::wcout << L'\n';
    }
    return !paths.empty();
}

bool DescribeDxgiOutputs() {
    ComPtr<IDXGIFactory1> factory;
    Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "Create display DXGI factory");
    bool attachedOutput = false;
    for (unsigned index = 0; ; ++index) {
        ComPtr<IDXGIAdapter1> adapter;
        const HRESULT adapterStatus = factory->EnumAdapters1(index, &adapter);
        if (adapterStatus == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        Check(adapterStatus, "Enumerate display adapter");
        for (unsigned output = 0; ; ++output) {
            ComPtr<IDXGIOutput> display;
            const HRESULT outputStatus = adapter->EnumOutputs(output, &display);
            if (outputStatus == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            Check(outputStatus, "Enumerate DXGI output");
            ComPtr<IDXGIOutput6> advanced;
            if (FAILED(display.As(&advanced))) {
                continue;
            }
            DXGI_OUTPUT_DESC1 info{};
            Check(advanced->GetDesc1(&info), "Read active DXGI color space");
            if (!info.AttachedToDesktop) {
                continue;
            }
            attachedOutput = true;
            std::wcout << L"dxgi_display=" << info.DeviceName << L" color_space=" << int(info.ColorSpace)
                       << L" bits_per_color=" << info.BitsPerColor
                       << L" max_luminance_nits=" << info.MaxLuminance << L'\n';
        }
    }
    return attachedOutput;
}

int DisplayDiagnostic() {
    bool examined = false;
    for (const auto read : {DescribeDisplays, DescribeDxgiOutputs}) {
        try {
            examined |= read();
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
        }
    }
    return examined ? 0 : 1;
}

}

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc == 2 && std::wstring_view(argv[1]) == L"--displays") {
            return DisplayDiagnostic();
        }
        if (argc != 10) {
            std::cerr << "HdrD3D11.exe shader input.fp16 output.rgba width height white-nits "
                         "clip|shoulder knee default|warp|vendor-id\n"
                         "HdrD3D11.exe --displays\n";
            return 2;
        }
        const std::wstring_view policy = argv[7];
        if (policy != L"clip" && policy != L"shoulder") {
            throw std::invalid_argument("Unknown conversion policy");
        }
        const Settings settings{ParseUnsigned(argv[4]), ParseUnsigned(argv[5]),
            80.0f / ParseFloat(argv[6], 1.0f, 10000.0f), ParseFloat(argv[8], 0.0f, 0.999f),
            policy == L"shoulder"};
        if (!settings.width || !settings.height || settings.width > 4096 || settings.height > 4096) {
            throw std::invalid_argument("Use a diagnostic texture between 1 and 4096 pixels per dimension");
        }
        Convert(argv[1], argv[2], argv[3], settings, argv[9]);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
