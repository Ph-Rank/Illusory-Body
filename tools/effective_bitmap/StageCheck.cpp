// SPDX-License-Identifier: GPL-3.0-only
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;
using Path = std::filesystem::path;

void Require(bool value, const char* why) {
    if (!value) {
        throw std::runtime_error(why);
    }
}

struct Vec {
    UINT x;
    UINT y;
    bool operator==(const Vec&) const = default;
};

struct Box {
    Vec leftTop;
    Vec rightBottom;
};

struct alignas(16) Constants {
    Vec source;
    Vec fitted;
    Vec cells;
    UINT pad[2]{};
};

static_assert(sizeof(Constants) == 32);

std::optional<Constants> Plan(Vec source, Vec fit, Box selected, Vec cropOrigin, Vec absolutePhase) {
    if (!source.x || !source.y || source.x > 16384 || source.y > 16384 ||
        fit.x > 16384 || fit.y > 16384 || source.x * 3 != fit.x * 2 || source.y * 3 != fit.y * 2 ||
        selected.leftTop.x >= selected.rightBottom.x || selected.leftTop.y >= selected.rightBottom.y ||
        selected.rightBottom.x > source.x || selected.rightBottom.y > source.y ||
        absolutePhase.x > 1 || absolutePhase.y > 1) {
        return std::nullopt;
    }
    const Vec phase{ (absolutePhase.x ^ cropOrigin.x) & 1u, (absolutePhase.y ^ cropOrigin.y) & 1u };
    const Vec left{ selected.leftTop.x + ((selected.leftTop.x ^ phase.x) & 1u),
                    selected.leftTop.y + ((selected.leftTop.y ^ phase.y) & 1u) };
    const Vec right{ selected.rightBottom.x - ((selected.rightBottom.x ^ phase.x) & 1u),
                     selected.rightBottom.y - ((selected.rightBottom.y ^ phase.y) & 1u) };
    if ((left.x & 1) || (left.y & 1) || left.x >= right.x || left.y >= right.y) {
        return std::nullopt;
    }
    return Constants{ left, {left.x * 3 / 2, left.y * 3 / 2},
                      {(right.x - left.x) / 2, (right.y - left.y) / 2} };
}

struct Device {
    ComPtr<ID3D11Device> gpu;
    ComPtr<ID3D11DeviceContext> context;
    UINT vendor;
    UINT identifier;
};

Device Open(std::wstring_view selector) {
    Device d{};
    ComPtr<IDXGIAdapter1> adapter;
    const bool warp = selector == L"warp";
    if (!warp) {
        const auto id = std::stoul(std::wstring(selector), nullptr, 0);
        ComPtr<IDXGIFactory1> factory;
        Require(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))), "create DXGI factory");
        for (UINT index = 0; ; ++index) {
            ComPtr<IDXGIAdapter1> current;
            const HRESULT status = factory->EnumAdapters1(index, &current);
            if (status == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            Require(SUCCEEDED(status), "enumerate hardware");
            DXGI_ADAPTER_DESC1 desc{};
            Require(SUCCEEDED(current->GetDesc1(&desc)), "identify hardware");
            if (desc.VendorId == id && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                adapter = std::move(current);
                break;
            }
        }
        Require(bool(adapter), "requested hardware unavailable");
    }
    const D3D_FEATURE_LEVEL feature = D3D_FEATURE_LEVEL_11_0;
    Require(SUCCEEDED(D3D11CreateDevice(adapter.Get(), warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN,
        nullptr, 0, &feature, 1, D3D11_SDK_VERSION, &d.gpu, nullptr, &d.context)), "create D3D11 device");
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> used;
    DXGI_ADAPTER_DESC desc{};
    Require(SUCCEEDED(d.gpu.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&used)) &&
            SUCCEEDED(used->GetDesc(&desc)), "identify the actual D3D11 adapter");
    d.vendor = desc.VendorId;
    d.identifier = desc.DeviceId;
    return d;
}

ComPtr<ID3D11ComputeShader> Compile(Device& d, const Path& path, const char* entry) {
    ComPtr<ID3DBlob> bytecode, errors;
    const HRESULT status = D3DCompileFromFile(path.c_str(), nullptr, nullptr, entry, "cs_5_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS, 0, &bytecode, &errors);
    if (errors) {
        std::cerr << static_cast<const char*>(errors->GetBufferPointer()) << '\n';
    }
    Require(SUCCEEDED(status), "compile effective bitmap shader");
    ComPtr<ID3D11ComputeShader> shader;
    Require(SUCCEEDED(d.gpu->CreateComputeShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(),
        nullptr, &shader)), "create effective bitmap shader");
    return shader;
}

struct Pixel {
    uint8_t r;
    uint8_t g;
    uint8_t b;
    uint8_t a;
    bool operator==(const Pixel&) const = default;
};

static_assert(sizeof(Pixel) == 4);

ComPtr<ID3D11Texture2D> Texture(Device& d, Vec size, DXGI_FORMAT format, UINT bindings, bool staging = false) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = size.x;
    desc.Height = size.y;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.BindFlags = bindings;
    if (staging) {
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    }
    ComPtr<ID3D11Texture2D> tex;
    Require(SUCCEEDED(d.gpu->CreateTexture2D(&desc, nullptr, &tex)), "create image texture");
    return tex;
}

ComPtr<ID3D11Buffer> Buffer(Device& d, UINT bytes, UINT bindings, const void* immutable = nullptr) {
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = bytes;
    desc.BindFlags = bindings;
    const D3D11_SUBRESOURCE_DATA initial{immutable, 0, 0};
    if (immutable) {
        desc.Usage = D3D11_USAGE_IMMUTABLE;
    }
    ComPtr<ID3D11Buffer> buffer;
    Require(SUCCEEDED(d.gpu->CreateBuffer(&desc, immutable ? &initial : nullptr, &buffer)), "create GPU buffer");
    return buffer;
}

struct Stage {
    ComPtr<ID3D11ShaderResourceView> image, checked;
    ComPtr<ID3D11UnorderedAccessView> paint, checking;
    ComPtr<ID3D11Buffer> criteria, constants;
    Constants plan;

    Stage(Device& d, ID3D11Texture2D* source, ID3D11Texture2D* output, Constants selected) : plan(selected) {
        criteria = Buffer(d, 16, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE);
        constants = Buffer(d, sizeof(Constants), D3D11_BIND_CONSTANT_BUFFER, &plan);
        D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_UINT;
        uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        uav.Buffer.NumElements = 4;
        D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_UINT;
        srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        srv.Buffer.NumElements = 4;
        Require(SUCCEEDED(d.gpu->CreateUnorderedAccessView(criteria.Get(), &uav, &checking)) &&
                SUCCEEDED(d.gpu->CreateShaderResourceView(criteria.Get(), &srv, &checked)),
                "create validation buffer views");
        Require(SUCCEEDED(d.gpu->CreateShaderResourceView(source, nullptr, &image)) &&
                SUCCEEDED(d.gpu->CreateUnorderedAccessView(output, nullptr, &paint)), "create image views");
    }

    void DrawAfterFit(Device& d, ID3D11ComputeShader* validate, ID3D11ComputeShader* paintInk) {
        auto* ctx = d.context.Get();
        const UINT clear[4]{};
        ID3D11UnorderedAccessView* emptyUav = nullptr;
        ID3D11ShaderResourceView* emptySrv[2]{};
        ID3D11Buffer* emptyBuffer = nullptr;
        const UINT groupsX = (plan.cells.x + 7) / 8;
        const UINT groupsY = (plan.cells.y + 7) / 8;
        ctx->ClearUnorderedAccessViewUint(checking.Get(), clear);
        ctx->CSSetShader(validate, nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, constants.GetAddressOf());
        ctx->CSSetShaderResources(0, 1, image.GetAddressOf());
        ctx->CSSetUnorderedAccessViews(0, 1, checking.GetAddressOf(), nullptr);
        ctx->Dispatch(groupsX, groupsY, 1);
        ctx->CSSetUnorderedAccessViews(0, 1, &emptyUav, nullptr);
        ctx->CSSetShader(paintInk, nullptr, 0);
        ctx->CSSetShaderResources(1, 1, checked.GetAddressOf());
        ctx->CSSetUnorderedAccessViews(1, 1, paint.GetAddressOf(), nullptr);
        ctx->Dispatch(groupsX, groupsY, 1);
        ctx->CSSetUnorderedAccessViews(1, 1, &emptyUav, nullptr);
        ctx->CSSetShaderResources(0, 2, emptySrv);
        ctx->CSSetConstantBuffers(0, 1, &emptyBuffer);
        ctx->CSSetShader(nullptr, nullptr, 0);
    }
};

void Upload(Device& d, ID3D11Texture2D* tex, Vec size, const std::vector<Pixel>& pixels) {
    d.context->UpdateSubresource(tex, 0, nullptr, pixels.data(), size.x * UINT(sizeof(Pixel)), 0);
}

std::vector<Pixel> Readback(Device& d, ID3D11Texture2D* staged, Vec size) {
    D3D11_MAPPED_SUBRESOURCE map{};
    Require(SUCCEEDED(d.context->Map(staged, 0, D3D11_MAP_READ, 0, &map)), "read offscreen proof result");
    std::vector<Pixel> data(size_t(size.x) * size.y);
    const auto* memory = static_cast<const uint8_t*>(map.pData);
    for (UINT y = 0; y < size.y; ++y) {
        std::memcpy(data.data() + size_t(y) * size.x, memory + size_t(y) * map.RowPitch, size_t(size.x) * sizeof(Pixel));
    }
    d.context->Unmap(staged, 0);
    return data;
}

constexpr Vec AuthorSize{37, 29};
constexpr Pixel Ink{250, 231, 208, 255};
constexpr Pixel Panel{20, 31, 41, 255};

Pixel Artist(Vec where, UINT seed) {
    const auto [x, y] = where;
    if (6 <= x && x < 30 && 4 <= y && y < 18) {
        return ((3 * x + 7 * y + seed) % 11) < 4 ? Ink : Panel;
    }
    return {uint8_t(19 * x + seed), uint8_t(11 * y + 7 * seed),
            uint8_t(x * 13 + y * 5), uint8_t(11 + x + y)};
}

enum Change { Clean, RGBMismatch, PartialCell, ThirdColor, PointAA, Mono, Muted, DifferentInk };

struct Fixture {
    const char* label;
    Vec crop;
    Vec phase;
    Vec input;
    Vec fit;
    Box region;
    Change change;
    bool expectGeometry;
    bool expectPatch;
};

std::vector<Pixel> Capture(Fixture test) {
    std::vector<Pixel> data(size_t(test.input.x) * test.input.y);
    for (UINT y = 0; y < test.input.y; ++y) {
        for (UINT x = 0; x < test.input.x; ++x) {
            const Vec pos{ (std::max(x + test.crop.x, test.phase.x) - test.phase.x) / 2,
                           (std::max(y + test.crop.y, test.phase.y) - test.phase.y) / 2 };
            Pixel rgb = Artist(pos, test.change == DifferentInk ? 1 : 0);
            const bool active = 6 <= pos.x && pos.x < 30 && 4 <= pos.y && pos.y < 18;
            if (active && test.change == Mono) {
                rgb = Panel;
            }
            if (active && test.change == Muted) {
                rgb = rgb == Ink ? Pixel{76, 77, 78, 255} : Pixel{74, 75, 76, 255};
            }
            if (active && test.change == PointAA && (pos.x % 5 == 0) && pos.y % 3 == 0) {
                rgb = Pixel{146, 137, 120, 255};
            }
            rgb.a = uint8_t(x * 17 + y * 13);
            data[size_t(y) * test.input.x + x] = rgb;
        }
    }
    if (test.change == RGBMismatch) {
        data[size_t(13) * test.input.x + 19].r ^= 1;
    } else if (test.change == PartialCell) {
        data[size_t(test.region.leftTop.y) * test.input.x + test.region.leftTop.x].r ^= 1;
    } else if (test.change == ThirdColor) {
        for (UINT y = 12; y < 14; ++y) {
            for (UINT x = 18; x < 20; ++x) {
                data[size_t(y) * test.input.x + x] = {199, 3, 177, uint8_t(x + y)};
            }
        }
    }
    return data;
}

std::vector<Pixel> Baseline(Vec size, UINT seed) {
    std::vector<Pixel> data(size_t(size.x) * size.y);
    for (size_t i = 0; i < data.size(); ++i) {
        data[i] = {uint8_t(i * 17 + seed), uint8_t(i * 31 + seed * 2),
                   uint8_t(i * 59 + seed * 3), uint8_t(i * 13 - seed)};
    }
    return data;
}

std::vector<Pixel> Expected(Fixture fixture, const Constants& grid, const std::vector<Pixel>& base) {
    std::vector<Pixel> answer = base;
    if (fixture.expectPatch) {
        for (UINT y = 0; y < grid.cells.y * 3; ++y) {
            for (UINT x = 0; x < grid.cells.x * 3; ++x) {
                const UINT srcX = (grid.source.x + fixture.crop.x - fixture.phase.x) / 2 + x / 3;
                const UINT srcY = (grid.source.y + fixture.crop.y - fixture.phase.y) / 2 + y / 3;
                Require(srcX < AuthorSize.x && srcY < AuthorSize.y, "fixture outside authored chart");
                Pixel expected = Artist({srcX, srcY}, fixture.change == DifferentInk ? 1 : 0);
                expected.a = 255;
                answer[size_t(grid.fitted.y + y) * fixture.fit.x + grid.fitted.x + x] = expected;
            }
        }
    }
    return answer;
}

struct PendingFrame {
    const char* label;
    Vec size;
    ComPtr<ID3D11Texture2D> readback;
    std::vector<Pixel> expected;
};

PendingFrame QueueFrame(Device& device, const Fixture& fixture, const Constants& plan, Stage& stage,
                        ID3D11Texture2D* input, ID3D11Texture2D* output, ID3D11ComputeShader* validate,
                        ID3D11ComputeShader* paint, DXGI_FORMAT fmt, UINT seed) {
    auto inputPixels = Capture(fixture);
    if (fmt == DXGI_FORMAT_B8G8R8A8_UNORM) {
        for (auto& pix : inputPixels) {
            std::swap(pix.r, pix.b);
        }
    }
    const auto fitted = Baseline(fixture.fit, seed);
    Upload(device, input, fixture.input, inputPixels);
    Upload(device, output, fixture.fit, fitted);
    stage.DrawAfterFit(device, validate, paint);
    auto staged = Texture(device, fixture.fit, DXGI_FORMAT_R8G8B8A8_UNORM, 0, true);
    device.context->CopyResource(staged.Get(), output);
    return {fixture.label, fixture.fit, std::move(staged), Expected(fixture, plan, fitted)};
}

void Verify(Device& device, const PendingFrame& frame) {
    if (Readback(device, frame.readback.Get(), frame.size) != frame.expected) {
        std::cerr << "fixture: " << frame.label << '\n';
        throw std::runtime_error("GPU fitted RGB/alpha differs from independent authored truth or outside sentinel");
    }
}

constexpr Vec Full{74, 58};
constexpr Vec FullFit{111, 87};
constexpr Box RawSelection{{11, 7}, {61, 37}};
constexpr Box EvenSelection{{9, 3}, {59, 33}};
constexpr Box OddSelection{{10, 6}, {60, 36}};
constexpr std::array Cases{
    Fixture{"clean", {}, {}, Full, FullFit, RawSelection, Clean, true, true},
    Fixture{"outside-partial-cell", {}, {}, Full, FullFit, RawSelection, PartialCell, true, true},
    Fixture{"even-crop", {2, 4}, {}, {70, 50}, {105, 75}, EvenSelection, Clean, true, true},
    Fixture{"odd-crop", {1, 1}, {}, {72, 56}, {108, 84}, OddSelection, Clean, false, false},
    Fixture{"odd-phase-aligned-by-crop", {1, 1}, {1, 1}, {72, 56}, {108, 84}, RawSelection, Clean, true, true},
    Fixture{"odd-global-phase", {}, {1, 1}, Full, FullFit, OddSelection, Clean, false, false},
    Fixture{"off-by-one-fit", {}, {}, Full, {112, 87}, RawSelection, Clean, false, false},
    Fixture{"one-rgb-mismatch", {}, {}, Full, FullFit, RawSelection, RGBMismatch, true, false},
    Fixture{"third-code", {}, {}, Full, FullFit, RawSelection, ThirdColor, true, false},
    Fixture{"exactly-duplicated-aa", {}, {}, Full, FullFit, RawSelection, PointAA, true, false},
    Fixture{"one-code", {}, {}, Full, FullFit, RawSelection, Mono, true, false},
    Fixture{"too-little-separation", {}, {}, Full, FullFit, RawSelection, Muted, true, false}
};

void Run(const Path& shader, std::wstring_view selector) {
    Device device = Open(selector);
    const auto validate = Compile(device, shader, "Validate");
    const auto paint = Compile(device, shader, "Paint");
    int count = 0, untouchedByGeometry = 0, temporal = 0;
    for (const auto& format : {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM}) {
        for (const auto& fixture : Cases) {
            const auto planned = Plan(fixture.input, fixture.fit, fixture.region, fixture.crop, fixture.phase);
            Require(bool(planned) == fixture.expectGeometry, "unexpected geometry");
            if (!planned) {
                ++untouchedByGeometry;
                continue;
            }
            const auto source = Texture(device, fixture.input, format, D3D11_BIND_SHADER_RESOURCE);
            const auto fitted = Texture(device, fixture.fit, DXGI_FORMAT_R8G8B8A8_UNORM,
                                        D3D11_BIND_UNORDERED_ACCESS);
            Stage stage(device, source.Get(), fitted.Get(), *planned);
            Verify(device, QueueFrame(device, fixture, *planned, stage, source.Get(), fitted.Get(),
                                     validate.Get(), paint.Get(), format, 1));
            ++count;
            if (fixture.change == Clean && fixture.input == Full) {
                const auto fresh = Fixture{"second ink", {}, {}, Full, FullFit, RawSelection, DifferentInk, true, true};
                const auto noGo = Fixture{"second invalid", {}, {}, Full, FullFit, RawSelection, RGBMismatch, true, false};
                std::vector<PendingFrame> queue;
                for (const auto& next : {fresh, noGo, fixture}) {
                    queue.push_back(QueueFrame(device, next, *planned, stage, source.Get(), fitted.Get(),
                                               validate.Get(), paint.Get(), format, next.change == Clean ? 1 : 2));
                }
                for (const auto& pending : queue) {
                    Verify(device, pending);
                    ++temporal;
                }
            }
        }
    }
    std::cout << "{\"vendor\":" << device.vendor << ",\"device\":" << device.identifier
              << ",\"validated_renders\":" << count << ",\"geometry_abstentions\":" << untouchedByGeometry
              << ",\"temporal_followups\":" << temporal
              << ",\"temporal_draws_queued_before_any_readback\":true,\"outside_rgba_exact\":true}\n";
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    try {
        Require(argc == 3, "Usage: StageCheck <EffectiveBitmap.hlsl> <warp|0x8086|0x10de>");
        Run(argv[1], argv[2]);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
