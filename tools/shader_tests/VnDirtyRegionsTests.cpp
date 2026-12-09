#include "VnDirtyRegions.h"
#include "VnTileDiff.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

using namespace Magpie;
using Microsoft::WRL::ComPtr;

namespace {

constexpr std::string_view CUNNY =
    "052d4b2e5f5b341decd28279a4c7f35e1906142520b0094d1217860587292625";
constexpr std::string_view STOCK_CUNNY =
    "df0f8c5d233777997d32d6dc064b88e6181c26dbf4987fd1471cf569d700fd81";
constexpr std::string_view BICUBIC =
    "fa22650a790347c067de76cf15fcc28a4d0685b106c9996006b32da6b400e574";
constexpr VnDirtyFrameToken A{1, 1};
constexpr VnDirtyFrameToken B{1, 2};
constexpr VnDirtyFrameToken C{1, 3};
constexpr VnDirtyFrameToken D{1, 4};

void Require(bool condition, const char* reason) {
    if (!condition) {
        throw std::runtime_error(reason);
    }
}

void Planner() {
    VnDirtyGraph graph{CUNNY, {}, 4, VnDirtyGraph::DispatchOriginABI,
                       {800, 600}, {1600, 1200}, {1600, 1200}};
    Require(IsCanonicalVnDirtyGraph(graph), "valid canonical graph rejected");
    Require(PlanVnDirtyRegions(graph, A, B, {VnDirtyDamageStatus::Ready, A, B, {}}).kind
            == VnDirtyPlanKind::Empty, "empty exact diff not reused");
    Require(PlanVnDirtyRegions(graph, A, B, {VnDirtyDamageStatus::Pending, A, B, {}}).kind
            == VnDirtyPlanKind::Full, "pending GPU result used");
    Require(PlanVnDirtyRegions(graph, A, B, {VnDirtyDamageStatus::Ready, A, C, {}}).kind
            == VnDirtyPlanKind::Full, "different captured revision accepted");
    Require(PlanVnDirtyRegions(graph, A, {2, 2}, {}).kind == VnDirtyPlanKind::Full,
            "capture generation changed without full render");

    std::array changes{VnDirtyRect{45, 503, 225, 521}};
    const auto plan = PlanVnDirtyRegions(graph, A, B, {VnDirtyDamageStatus::Ready, A, B, changes});
    Require(plan.kind == VnDirtyPlanKind::Partial && plan.patchCount == 1,
            "sparse subtitle must keep one exact patch");
    Require(plan.fullGroups == 45000 && plan.scheduledGroups == 1676,
            "planner groups differ from the independent Python reference");
    Require(plan.patches[0].changedOutput == VnDirtyRect{64, 992, 464, 1056},
            "unexpected final two-times aligned rectangle");
    Require(PlanVnDirtyRegions(graph, A, B, {VnDirtyDamageStatus::Ready, A, B, changes}, 3).kind
            == VnDirtyPlanKind::Full, "dispatch work bound ignored");

    std::array merge{VnDirtyRect{-20, -10, 6, 8}, VnDirtyRect{6, 2, 13, 11},
                     VnDirtyRect{600, 580, 800, 600}};
    const auto merged = PlanVnDirtyRegions(graph, A, B,
                                          {VnDirtyDamageStatus::Ready, A, B, merge});
    Require(merged.kind == VnDirtyPlanKind::Partial && merged.patchCount == 2,
            "adjacent and off-canvas bounds failed");
    Require(merged.patches[0].changedOutput.left == 0 && merged.patches[0].changedOutput.top == 0,
            "aligned edge tile did not include input origin");

    graph.cunnySourceSha256 = "unexpected";
    Require(!IsCanonicalVnDirtyGraph(graph), "unknown source hash accepted");
    graph.cunnySourceSha256 = CUNNY;
    graph.dispatchOriginABI = 0;
    Require(!IsCanonicalVnDirtyGraph(graph), "unpatched shader accepted");
    graph.dispatchOriginABI = VnDirtyGraph::DispatchOriginABI;
    graph.cunnyOutput = {1600, 1199};
    Require(!IsCanonicalVnDirtyGraph(graph), "unrelated shader output geometry accepted");

    graph.cunnyOutput = {1600, 1200};
    graph.bicubicSourceSha256 = BICUBIC;
    graph.finalOutput = {1200, 900};
    const auto fitted = PlanVnDirtyRegions(graph, A, B,
                                          {VnDirtyDamageStatus::Ready, A, B, changes});
    Require(fitted.kind == VnDirtyPlanKind::Partial && fitted.hasBicubic,
            "known bicubic final stage rejected");
    Require(fitted.patches[0].bicubic.groupsX > 0 && fitted.patches[0].bicubic.groupsY > 0,
            "Bicubic sample footprint missing");
    graph.finalOutput = {2400, 1800};
    Require(IsCanonicalVnDirtyGraph(graph), "aspect-fit Bicubic upscale wrongly rejected");
    const auto enlarged = PlanVnDirtyRegions(graph, A, B,
                                            {VnDirtyDamageStatus::Ready, A, B, changes});
    Require(enlarged.kind == VnDirtyPlanKind::Partial && enlarged.hasBicubic,
            "aspect-fit Bicubic upscale did not plan a partial draw");
    graph.finalOutput = {2401, 1800};
    Require(IsCanonicalVnDirtyGraph(graph), "one output pixel of aspect rounding rejected");
    graph.finalOutput = {2403, 1800};
    Require(!IsCanonicalVnDirtyGraph(graph), "non-aspect-fit output wrongly accepted");
    graph.finalOutput = {17000, 12750};
    Require(!IsCanonicalVnDirtyGraph(graph), "oversized D3D texture wrongly accepted");
}

void IndirectGraphIdentity() {
    VnDirtyGraph graph{STOCK_CUNNY, BICUBIC, 4, 0,
                       {800, 600}, {1600, 1200}, {2400, 1800}};
    Require(!IsCanonicalVnIndirectGraph(graph), "stock GPU graph accepted without t15 ABI");
    graph.indirectDispatchABI = VnDirtyGraph::IndirectDispatchABI;
    Require(IsCanonicalVnIndirectGraph(graph), "stock GPU graph rejected with its exact t15 ABI");
    graph.dispatchOriginABI = VnDirtyGraph::DispatchOriginABI;
    Require(!IsCanonicalVnDirtyGraph(graph), "stock GPU graph accepted for b2 CPU planning");
    graph.cunnySourceSha256 = CUNNY;
    Require(IsCanonicalVnIndirectGraph(graph), "dialogue GPU graph regressed");
    graph.cunnySourceSha256 = "edited";
    Require(!IsCanonicalVnIndirectGraph(graph), "unverified GPU shader accepted");
    graph.cunnySourceSha256 = STOCK_CUNNY;
    graph.bicubicSourceSha256 = "edited";
    Require(!IsCanonicalVnIndirectGraph(graph), "unverified final GPU shader accepted");
    graph.bicubicSourceSha256 = BICUBIC;
    graph.finalOutput = {2499, 1800};
    Require(!IsCanonicalVnIndirectGraph(graph), "unsupported GPU fit geometry accepted");
}

ComPtr<ID3D11ShaderResourceView> CreateView(
    ID3D11Device* device, UINT width, UINT height, DXGI_FORMAT format, const uint32_t* pixels
) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA initial{};
    initial.pSysMem = pixels;
    initial.SysMemPitch = width * sizeof(uint32_t);
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11ShaderResourceView> result;
    Require(SUCCEEDED(device->CreateTexture2D(&desc, &initial, &texture)),
            "create fixture texture");
    Require(SUCCEEDED(device->CreateShaderResourceView(texture.Get(), nullptr, &result)),
            "create fixture SRV");
    return result;
}

VnTileDiffResult PollTest(
    ID3D11DeviceContext* context, VnTileDiff& diff, VnDirtyFrameToken from, VnDirtyFrameToken to
) {
    // Harness may flush/wait. The implementation's Poll never does either.
    context->Flush();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    do {
        auto result = diff.Poll(from, to);
        if (result.status != VnDirtyDamageStatus::Pending) {
            return result;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (std::chrono::steady_clock::now() < deadline);
    throw std::runtime_error("timed out waiting for standalone diagnostic result");
}

void TileComparison(bool warp) {
    constexpr int width = 39;
    constexpr int height = 31;
    constexpr auto levels = D3D_FEATURE_LEVEL_11_0;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    Require(SUCCEEDED(D3D11CreateDevice(nullptr,
        warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &levels, 1,
        D3D11_SDK_VERSION, &device, nullptr, &context)), "create fixture device");

    std::vector<uint32_t> start(width * height, 0xff123456);
    auto modified = start;
    modified[1 * width + 1] = 0xff123455;
    modified[6 * width + 18] = 0xff123457;
    modified[19 * width + 1] = 0x7f123456;
    modified[25 * width + 18] = 0xaa123456;
    modified[(height - 1) * width + width - 1] = 0xff120456;

    VnTileDiff diff;
    Require(diff.Initialize(context.Get(), {width, height}), "initialize hardware tile diff");
    auto previous = CreateView(device.Get(), width, height, DXGI_FORMAT_B8G8R8A8_UNORM, start.data());
    auto current = CreateView(device.Get(), width, height, DXGI_FORMAT_B8G8R8A8_UNORM, modified.data());
    auto invalid = CreateView(device.Get(), width, height, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, start.data());

    Require(diff.Submit(A, B, previous.Get(), invalid.Get()) == VnTileDiffSubmit::Error,
            "unsupported format comparison accepted");
    ComPtr<ID3D11Device> foreignDevice;
    Require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
        &levels, 1, D3D11_SDK_VERSION, &foreignDevice, nullptr, nullptr)),
        "create separate D3D11 device");
    auto foreign = CreateView(foreignDevice.Get(), width, height, DXGI_FORMAT_B8G8R8A8_UNORM, start.data());
    Require(diff.Submit(A, B, previous.Get(), foreign.Get()) == VnTileDiffSubmit::Error,
            "different D3D11 device resource accepted");
    Require(diff.Submit(B, A, previous.Get(), current.Get()) == VnTileDiffSubmit::Error,
            "reversed generation accepted");
    Require(diff.Submit(A, B, previous.Get(), current.Get()) == VnTileDiffSubmit::Queued,
            "first comparison not queued");
    Require(diff.Submit(A, B, previous.Get(), current.Get()) == VnTileDiffSubmit::Queued,
            "duplicate comparison did not retain slot");
    Require(diff.Submit(B, C, current.Get(), current.Get()) == VnTileDiffSubmit::Queued,
            "exact duplicate comparison not queued");
    Require(diff.Submit(C, D, current.Get(), previous.Get()) == VnTileDiffSubmit::Queued,
            "reverse input comparison not queued");
    Require(diff.Poll(A, C).status == VnDirtyDamageStatus::Error,
            "token mismatch found a stale result");

    const auto changed = PollTest(context.Get(), diff, A, B);
    Require(changed.status == VnDirtyDamageStatus::Ready && changed.rectCount == 2,
            "unexpected sparse plan rectangle count");
    Require(changed.rects[0] == VnDirtyRect{0, 0, 32, 16}
            && changed.rects[1] == VnDirtyRect{0, 16, 39, 31},
            "adjacent/cropped tile runs were not preserved");
    Require(diff.Poll(A, B).status == VnDirtyDamageStatus::Error,
            "already consumed tile diff returned as reusable");
    const auto unchanged = PollTest(context.Get(), diff, B, C);
    Require(unchanged.status == VnDirtyDamageStatus::Ready && unchanged.rectCount == 0,
            "identical pixels triggered a difference");
    const auto flipped = PollTest(context.Get(), diff, C, D);
    Require(flipped.status == VnDirtyDamageStatus::Ready
            && flipped.rectCount == changed.rectCount && flipped.rects[1] == changed.rects[1],
            "interleaved staging/query slot read wrong token");
    context->ClearState();
    context->Flush();
}

}

int main(int argc, char** argv) {
    try {
        Planner();
        IndirectGraphIdentity();
        TileComparison(argc == 2 && std::string_view(argv[1]) == "--warp");
        std::cout << "Dirty planner, D3D11 fixture comparisons and ring token guards passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
