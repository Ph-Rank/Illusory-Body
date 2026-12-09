#include "VnBitmapStage.h"
#include "VnBitmapStageShader.h"
#include "VnDirtyRegions.h"

#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <vector>

using namespace Magpie;
using Microsoft::WRL::ComPtr;

namespace {

struct Pixel {
    uint8_t red;
    uint8_t green;
    uint8_t blue;
    uint8_t alpha;

    bool operator==(const Pixel&) const = default;
};

static_assert(sizeof(Pixel) == 4);
constexpr auto BICUBIC = VnDirtyGraph::BicubicSourceSha256;

void Require(bool condition, const char* explanation) {
    if (!condition) {
        throw std::runtime_error(explanation);
    }
}

struct Device {
    ComPtr<ID3D11Device> d3d;
    ComPtr<ID3D11DeviceContext> context;
};

Device MakeDevice(std::wstring_view selector) {
    const bool warp = selector == L"warp";
    ComPtr<IDXGIAdapter1> adapter;
    if (!warp && selector != L"default") {
        const auto vendor = std::stoul(std::wstring(selector), nullptr, 0);
        ComPtr<IDXGIFactory1> factory;
        Require(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))), "Create DXGI factory");
        for (UINT index = 0; ; ++index) {
            ComPtr<IDXGIAdapter1> current;
            const HRESULT status = factory->EnumAdapters1(index, &current);
            if (status == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            Require(SUCCEEDED(status), "Enumerate DXGI adapter");
            DXGI_ADAPTER_DESC1 desc{};
            Require(SUCCEEDED(current->GetDesc1(&desc)), "Describe DXGI adapter");
            if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && desc.VendorId == vendor) {
                adapter = std::move(current);
                break;
            }
        }
        Require(bool(adapter), "Requested hardware adapter is unavailable");
    }
    Device device;
    const auto driver = adapter ? D3D_DRIVER_TYPE_UNKNOWN
        : (warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE);
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    Require(SUCCEEDED(D3D11CreateDevice(adapter.Get(), driver, nullptr, 0, &level, 1,
        D3D11_SDK_VERSION, &device.d3d, nullptr, &device.context)), "Create test D3D11 device");
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> observed;
    DXGI_ADAPTER_DESC desc{};
    Require(SUCCEEDED(device.d3d.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&observed))
        && SUCCEEDED(observed->GetDesc(&desc)), "Identify actual DXGI adapter");
    std::cout << "adapter=" << std::hex << desc.VendorId << ':' << desc.DeviceId << std::dec << '\n';
    return device;
}

std::vector<Pixel> Pattern(UINT width, UINT height, UINT seed) {
    std::vector<Pixel> data(size_t(width) * height);
    for (size_t i = 0; i < data.size(); ++i) {
        data[i] = {uint8_t(i * 11 + seed), uint8_t(i * 27 + seed * 9),
                   uint8_t(i * 97 + seed * 3), uint8_t(i + seed * 7)};
    }
    return data;
}

ComPtr<ID3D11Texture2D> Texture(ID3D11Device* device, UINT width, UINT height,
    DXGI_FORMAT format, UINT bindings, const std::vector<Pixel>& pixels) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.BindFlags = bindings;
    const D3D11_SUBRESOURCE_DATA data{pixels.data(), width * UINT(sizeof(Pixel)), 0};
    ComPtr<ID3D11Texture2D> result;
    Require(SUCCEEDED(device->CreateTexture2D(&desc, pixels.empty() ? nullptr : &data, &result)),
            "Create fixture texture");
    return result;
}

std::vector<Pixel> FormatSource(std::vector<Pixel> pixels, DXGI_FORMAT format) {
    if (format == DXGI_FORMAT_B8G8R8A8_UNORM) {
        for (Pixel& pixel : pixels) {
            std::swap(pixel.red, pixel.blue);
        }
    }
    return pixels;
}

std::vector<Pixel> Readback(Device& device, ID3D11Texture2D* output) {
    D3D11_TEXTURE2D_DESC desc{};
    output->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    Require(SUCCEEDED(device.d3d->CreateTexture2D(&desc, nullptr, &staging)), "Create fixture staging");
    device.context->CopyResource(staging.Get(), output);
    std::vector<Pixel> data(size_t(desc.Width) * desc.Height);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    Require(SUCCEEDED(device.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)),
            "Map fixture output");
    const auto* rows = static_cast<const uint8_t*>(mapped.pData);
    for (UINT y = 0; y < desc.Height; ++y) {
        std::memcpy(data.data() + size_t(y) * desc.Width, rows + size_t(y) * mapped.RowPitch,
                    size_t(desc.Width) * sizeof(Pixel));
    }
    device.context->Unmap(staging.Get(), 0);
    return data;
}

void VerifyShaderABI() {
    ComPtr<ID3DBlob> code;
    Require(SUCCEEDED(D3DCompile(VN_BITMAP_STAGE_SHADER.data(), VN_BITMAP_STAGE_SHADER.size(),
        "BitmapTest", nullptr, nullptr, "Main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
        &code, nullptr)), "Compile exact bitmap shader for reflection");
    ComPtr<ID3D11ShaderReflection> reflection;
    Require(SUCCEEDED(D3DReflect(code->GetBufferPointer(), code->GetBufferSize(),
        IID_PPV_ARGS(&reflection))), "Reflect bitmap shader");
    D3D11_SHADER_DESC shader{};
    Require(SUCCEEDED(reflection->GetDesc(&shader)) && shader.BoundResources == 3,
            "Unexpected bitmap binding count");
    constexpr std::array bindings{
        std::pair{"Original", D3D_SIT_TEXTURE},
        std::pair{"Fitted", D3D_SIT_UAV_RWTYPED},
        std::pair{"BitmapRegion", D3D_SIT_CBUFFER},
    };
    for (const auto& [name, kind] : bindings) {
        D3D11_SHADER_INPUT_BIND_DESC slot{};
        Require(SUCCEEDED(reflection->GetResourceBindingDescByName(name, &slot))
                && slot.BindPoint == 0 && slot.Type == kind, "Unexpected bitmap resource ABI");
    }
    UINT x = 0, y = 0, z = 0;
    reflection->GetThreadGroupSize(&x, &y, &z);
    Require(x == 16 && y == 16 && z == 1, "Unexpected bitmap dispatch dimensions");
}

void VerifyPixels(const std::vector<Pixel>& output, const std::vector<Pixel>& input,
                  const std::vector<Pixel>& artwork, UINT width, UINT height, UINT scale,
                  VnBitmapRegion region) {
    const UINT outputWidth = width * scale;
    for (UINT y = 0; y < height * scale; ++y) {
        for (UINT x = 0; x < outputWidth; ++x) {
            const UINT sourceX = x / scale, sourceY = y / scale;
            const double u = (sourceX + 0.5) / width, v = (sourceY + 0.5) / height;
            const size_t index = size_t(y) * outputWidth + x;
            Pixel expected = artwork[index];
            if (u >= region.left && u < region.right && v >= region.top && v < region.bottom) {
                expected = input[size_t(sourceY) * width + sourceX];
                expected.alpha = 255;
            }
            Require(output[index] == expected, "Bitmap overlay differed from exact integer cells/Bicubic bytes");
        }
    }
}

void Positive(Device& device, DXGI_FORMAT sourceFormat, UINT scale, UINT width, UINT height,
              VnBitmapRegion region) {
    const UINT outWidth = width * scale, outHeight = height * scale;
    auto input = Pattern(width, height, 4);
    auto artwork = Pattern(outWidth, outHeight, 17);
    auto original = Texture(device.d3d.Get(), width, height, sourceFormat,
                            D3D11_BIND_SHADER_RESOURCE, FormatSource(input, sourceFormat));
    auto target = Texture(device.d3d.Get(), outWidth, outHeight, DXGI_FORMAT_R8G8B8A8_UNORM,
                          D3D11_BIND_UNORDERED_ACCESS, artwork);
    VnBitmapStage stage;
    Require(stage.Initialize(device.context.Get(), original.Get(), target.Get(), BICUBIC, region)
        == S_OK && stage.IsReady(), "A supported bitmap graph was refused");
    stage.DrawAfterFullFit();
    VerifyPixels(Readback(device, target.Get()), input, artwork, width, height, scale, region);

    input = Pattern(width, height, 89);
    artwork = Pattern(outWidth, outHeight, 55);
    const auto current = FormatSource(input, sourceFormat);
    device.context->UpdateSubresource(original.Get(), 0, nullptr, current.data(), width * 4, 0);
    device.context->UpdateSubresource(target.Get(), 0, nullptr, artwork.data(), outWidth * 4, 0);
    stage.DrawAfterFullFit();
    VerifyPixels(Readback(device, target.Get()), input, artwork, width, height, scale, region);

    Require(stage.Initialize(device.context.Get(), original.Get(), target.Get(), "edited", region)
        == S_FALSE && !stage.IsReady(), "An edited fit left a previously active bitmap stage");
    device.context->UpdateSubresource(target.Get(), 0, nullptr, artwork.data(), outWidth * 4, 0);
    stage.DrawAfterFullFit();
    Require(Readback(device, target.Get()) == artwork, "Inactive stage wrote into the ordinary fitted art");
}

void Negative(Device& device) {
    constexpr UINT width = 13, height = 7;
    constexpr auto rgba = DXGI_FORMAT_R8G8B8A8_UNORM;
    constexpr UINT inputBind = D3D11_BIND_SHADER_RESOURCE;
    constexpr UINT outputBind = D3D11_BIND_UNORDERED_ACCESS;
    constexpr VnBitmapRegion region{0.0f, 0.0f, 1.0f, 1.0f};
    auto original = Texture(device.d3d.Get(), width, height, rgba, inputBind, {});
    auto output = Texture(device.d3d.Get(), width * 2, height * 2, rgba, outputBind, {});
    VnBitmapStage stage;
    for (const auto& size : std::array{
        std::pair{width, height}, std::pair{width * 4, height * 4},
        std::pair{width * 2 + 1, height * 2}, std::pair{width * 2, height * 3},
    }) {
        auto wrong = Texture(device.d3d.Get(), size.first, size.second, rgba, outputBind, {});
        Require(stage.Initialize(device.context.Get(), original.Get(), wrong.Get(), BICUBIC, region)
                == S_FALSE, "Noncanonical bitmap fit geometry accepted");
    }
    for (const auto& wrong : std::array{
        VnBitmapRegion{0.0f, 0.2f, 0.8f, 0.2f}, VnBitmapRegion{-0.1f, 0, 1, 1},
        VnBitmapRegion{0.01f, 0.01f, 0.02f, 0.02f},
        VnBitmapRegion{std::numeric_limits<float>::infinity(), 0, 1, 1},
        VnBitmapRegion{0, 0, std::numeric_limits<float>::quiet_NaN(), 1},
    }) {
        Require(stage.Initialize(device.context.Get(), original.Get(), output.Get(), BICUBIC, wrong)
                == S_FALSE, "Invalid or subpixel-empty normalized bitmap region accepted");
    }
    auto linearView = Texture(device.d3d.Get(), width, height, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
                              inputBind, {});
    Require(stage.Initialize(device.context.Get(), linearView.Get(), output.Get(), BICUBIC, region)
            == S_FALSE, "An implicitly linearizing source was accepted");
    auto noUav = Texture(device.d3d.Get(), width * 2, height * 2, rgba, inputBind, {});
    Require(stage.Initialize(device.context.Get(), original.Get(), noUav.Get(), BICUBIC, region)
            == S_FALSE, "An output without UAV access was accepted");
    ComPtr<ID3D11DeviceContext> deferred;
    Require(SUCCEEDED(device.d3d->CreateDeferredContext(0, &deferred)), "Create deferred context");
    Require(stage.Initialize(deferred.Get(), original.Get(), output.Get(), BICUBIC, region)
            == S_FALSE, "Deferred context was accepted for bitmap output");
    Device other = MakeDevice(L"warp");
    auto foreign = Texture(other.d3d.Get(), width, height, rgba, inputBind, {});
    Require(stage.Initialize(device.context.Get(), foreign.Get(), output.Get(), BICUBIC, region)
            == S_FALSE, "Cross-device source was accepted");
}

std::vector<Pixel> ReadPixels(const std::filesystem::path& path, UINT width, UINT height) {
    std::vector<Pixel> data(size_t(width) * height);
    const auto count = std::streamsize(data.size() * sizeof(Pixel));
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    Require(file && file.tellg() == count, "Invalid input image dimensions or file");
    file.seekg(0);
    file.read(reinterpret_cast<char*>(data.data()), count);
    Require(bool(file), "Read native input image");
    return data;
}

void ApplyFixture(Device& device, wchar_t** argv) {
    const UINT width = std::stoul(argv[6]), height = std::stoul(argv[7]);
    const UINT outWidth = std::stoul(argv[8]), outHeight = std::stoul(argv[9]);
    Require(width > 0 && height > 0 && width <= 4096 && height <= 4096
        && outWidth > 0 && outHeight > 0 && outWidth <= 8192 && outHeight <= 8192,
        "Diagnostic fixture dimensions out of range");
    const std::wstring_view storage = argv[10];
    Require(storage == L"rgba" || storage == L"bgra", "Expected rgba or bgra storage");
    const auto format = storage == L"bgra" ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    const VnBitmapRegion region{std::stof(argv[11]), std::stof(argv[12]),
                                std::stof(argv[13]), std::stof(argv[14])};
    const auto input = ReadPixels(argv[3], width, height);
    const auto art = ReadPixels(argv[4], outWidth, outHeight);
    auto original = Texture(device.d3d.Get(), width, height, format,
                            D3D11_BIND_SHADER_RESOURCE, FormatSource(input, format));
    auto target = Texture(device.d3d.Get(), outWidth, outHeight, DXGI_FORMAT_R8G8B8A8_UNORM,
                          D3D11_BIND_UNORDERED_ACCESS, art);
    VnBitmapStage stage;
    const HRESULT status = stage.Initialize(device.context.Get(), original.Get(), target.Get(), BICUBIC, region);
    Require(SUCCEEDED(status), "Initialize bitmap fixture stage");
    stage.DrawAfterFullFit();
    const auto output = Readback(device, target.Get());
    if (stage.IsReady()) {
        VerifyPixels(output, input, art, width, height, outWidth / width, region);
    } else {
        Require(output == art, "Ineligible fixture changed the ordinary art");
    }
    std::ofstream file(std::filesystem::path(argv[5]), std::ios::binary);
    file.write(reinterpret_cast<const char*>(output.data()), std::streamsize(output.size() * sizeof(Pixel)));
    Require(bool(file), "Write protected fixture");
    std::cout << "bitmap=" << (stage.IsReady() ? "enabled" : "fallback") << '\n';
}

}

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc == 3 && std::wstring_view(argv[1]) == L"--self") {
            auto device = MakeDevice(argv[2]);
            VerifyShaderABI();
            Positive(device, DXGI_FORMAT_B8G8R8A8_UNORM, 2, 23, 11, {.065f, .127f, .733f, 1});
            Positive(device, DXGI_FORMAT_R8G8B8A8_UNORM, 3, 29, 19, {.25f, 0, 1, .735f});
            Positive(device, DXGI_FORMAT_B8G8R8A8_UNORM, 3, 8, 4, {.1875f, .125f, .9375f, .875f});
            Negative(device);
            std::cout << "Bitmap ABI, same-source updates, integer geometry and fallback passed.\n";
            return 0;
        }
        if (argc == 15 && std::wstring_view(argv[1]) == L"--overlay") {
            auto device = MakeDevice(argv[2]);
            ApplyFixture(device, argv);
            return 0;
        }
        std::cerr << "--self adapter | --overlay adapter source.rgba bicubic.rgba output.rgba "
                     "srcWidth srcHeight fitWidth fitHeight rgba|bgra left top right bottom\n";
        return 2;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
