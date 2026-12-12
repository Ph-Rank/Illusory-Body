// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "BackendDescriptorStore.h"
#include "DeviceResources.h"
#include "EffectCompiler.h"
#include "EffectDrawer.h"
#include "EffectsProfiler.h"
#include "FrameSourceBase.h"
#include "GraphicsFence.h"
#include "Logger.h"
#include "LabAdapter.h"
#include "Presets.h"
#include "ScalingOptions.h"
#include <chrono>
#include "StrHelper.h"
#include "TextureHelper.h"
#include "VnAutoDialogue.h"
#include "VnSamplingRestore.h"
#include "VnIndirectState.h"
#include "VnAnimeModel.h"
#include "VnQuality.h"
#include <cmath>
#include <iostream>
#include <stdexcept>

namespace {

using namespace Magpie;
namespace fs = std::filesystem;

void Require(bool ok, const char* message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

// Benchmark the exact still-image effects selected by the automatic
// player. A test must fail on shader failure, never hide it with fallback.
bool ConfigurePlayer(Vn::Profile& profile, const DeviceResources& resources, bool fp32,
    ID3D11Texture2D* source, D3D11_TEXTURE2D_DESC size, SIZE output, std::vector<EffectOption>& chain) {
    if (profile.effect == Vn::Effect::CuNNy) {
        if (auto fit = VnQuality::CuNNyFit(chain, source, output))
            chain.back() = std::move(*fit);
    } else if (profile.effect == Vn::Effect::Anime4KDenoise) {
        if (resources.IsWarp()) {
            profile.effect = Vn::Effect::Anime4KSmall;
            chain = Vn::MakeEffects(profile);
            return false;
        }
        const auto quality = VnQuality::HardwareQuality(resources, source, output, fp32, GraphicsPreference::Automatic);
        bool enhanced = false;
        for (const auto& [tier, name] : VnQuality::EnhancedModels) {
            if (tier <= quality) {
                chain.front().name = name;
                enhanced = true;
                break;
            }
        }
        const SIZE model{LONG(size.Width * 2), LONG(size.Height * 2)};
        if (model.cx != output.cx || model.cy != output.cy) {
            const auto plan = VnQuality::PlanOutputFit(model, output, enhanced);
            chain.emplace_back(plan.detail ? EffectOption{ .name = "VisualNovel\\VnOutputFit" } :
                VnQuality::BicubicFit(ScalingType::Absolute));
            return true;
        }
    }
    return false;
}

Vn::Effect ReadPreset(std::wstring_view name) {
    constexpr std::pair<std::wstring_view, Vn::Effect> presets[] = {
        { L"cunny", Vn::Effect::CuNNy },
        { L"cunny-fast", Vn::Effect::CuNNyFast },
        { L"dialogue-clamp", Vn::Effect::DialogueClamp },
        { L"dialogue-bilinear", Vn::Effect::DialogueBilinear },
        { L"lanczos", Vn::Effect::Lanczos },
        { L"pixel-art", Vn::Effect::PixelArt },
        { L"fsrcnnx-lineart", Vn::Effect::FsrcnnxLineArt },
        { L"anime4k-small", Vn::Effect::Anime4KSmall },
        { L"anime4k-denoise", Vn::Effect::Anime4KDenoise },
        { L"artcnn", Vn::Effect::ArtCnn },
        { L"ravu-lite", Vn::Effect::RavuLite },
    };
    for (const auto& [token, preset] : presets) {
        if (name == token) {
            return preset;
        }
    }
    throw std::runtime_error("Unknown preset");
}

std::string_view Restoration(std::wstring_view name) noexcept {
    if (name == L"restore" || name == L"restore-cunny") {
        return R"(Anime4K\Anime4K_Restore_S)";
    }
    if (name == L"restore-soft" || name == L"restore-soft-cunny") {
        return R"(Anime4K\Anime4K_Restore_Soft_S)";
    }
    return {};
}

unsigned ReadUnsigned(const wchar_t* value, unsigned limit) {
    wchar_t* end = nullptr;
    const unsigned long result = std::wcstoul(value, &end, 10);
    Require(value != end && !*end && *value != L'-' && result <= limit, "Invalid integer argument");
    return unsigned(result);
}

winrt::com_ptr<ID3D11Query> Query(ID3D11Device* device, D3D11_QUERY type) {
    const D3D11_QUERY_DESC desc{ .Query = type };
    winrt::com_ptr<ID3D11Query> query;
    winrt::check_hresult(device->CreateQuery(&desc, query.put()));
    return query;
}

template<class T>
T ReadQuery(ID3D11DeviceContext* context, ID3D11Query* query) {
    using namespace std::chrono;
    const auto timeout = steady_clock::now() + seconds(10);
    T value{};
    for (;;) {
        const HRESULT hr = context->GetData(query, &value, UINT(sizeof(value)), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr == S_OK) {
            return value;
        }
        winrt::check_hresult(hr);
        Require(steady_clock::now() < timeout, "GPU timestamp query timed out");
        Sleep(0);
    }
}

std::vector<double> Render(ID3D11Device* device, ID3D11DeviceContext* context,
    const std::vector<EffectDrawer>& graph, unsigned sampleCount, const VnAutoDialogue* dialogue,
    std::vector<double>* ordinary = nullptr) {
    EffectsProfiler unused;
    const auto draw = [&](bool protect) {
        for (const auto& effect : graph) {
            effect.Draw(unused);
        }
        if (protect && dialogue) dialogue->Draw();
    };

    std::vector<double> samples;
    if (!sampleCount) {
        draw(true);
        return samples;
    }
    for (unsigned index = 0; index < 8; ++index) {
        draw(true);
        if (ordinary) draw(false);
    }
    const auto disjoint = Query(device, D3D11_QUERY_TIMESTAMP_DISJOINT);
    const auto before = Query(device, D3D11_QUERY_TIMESTAMP);
    const auto after = Query(device, D3D11_QUERY_TIMESTAMP);
    samples.reserve(sampleCount);
    const auto measure = [&](bool protect, std::vector<double>& result) {
        context->Begin(disjoint.get());
        context->End(before.get());
        draw(protect);
        context->End(after.get());
        context->End(disjoint.get());
        context->Flush();
        const auto clock = ReadQuery<D3D11_QUERY_DATA_TIMESTAMP_DISJOINT>(context, disjoint.get());
        if (!clock.Disjoint && clock.Frequency) {
            const auto start = ReadQuery<uint64_t>(context, before.get());
            const auto end = ReadQuery<uint64_t>(context, after.get());
            if (end >= start) {
                result.push_back(double(end - start) * 1000.0 / double(clock.Frequency));
            }
        }
    };
    for (unsigned index = 0; index < sampleCount; ++index) {
        if (ordinary && index % 2 == 0) measure(false, *ordinary);
        measure(true, samples);
        if (ordinary && index % 2 != 0) measure(false, *ordinary);
    }
    return samples;
}

void SavePng(DeviceResources& resources, ID3D11Texture2D* output, const fs::path& outputFile) {
    D3D11_TEXTURE2D_DESC desc{};
    output->GetDesc(&desc);
    Require(desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM, "Unexpected effect graph output format");
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    winrt::com_ptr<ID3D11Texture2D> staging;
    winrt::check_hresult(resources.GetD3DDevice()->CreateTexture2D(&desc, nullptr, staging.put()));
    auto* context = resources.GetD3DDC();
    context->CopyResource(staging.get(), output);
    D3D11_MAPPED_SUBRESOURCE map{};
    winrt::check_hresult(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &map));
    auto unmap = wil::scope_exit([&] { context->Unmap(staging.get(), 0); });
    Require(TextureHelper::SaveTexture(outputFile.c_str(), desc.Width, desc.Height,
        EffectIntermediateTextureFormat::R8G8B8A8_UNORM,
        { static_cast<uint8_t*>(map.pData), size_t(map.RowPitch) * desc.Height }, map.RowPitch),
        "Cannot save effect PNG");
}

// Each sequence is rendered by one persistent graph, just like a running game.
// A separate invocation with ordinary shaders produces independent reference frames.
// Capture tests use exact, synthetic 2x bilinear inputs. Poison the previous
// surface after every handoff to catch stale INPUT bindings in any pass.
// Frame preparation and readback stay outside the timed render loop.
std::vector<uint8_t> ReadRgba(DeviceResources& resources, ID3D11Texture2D* texture) {
    auto* device = resources.GetD3DDevice();
    auto* context = resources.GetD3DDC();
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    Require(desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM, "Expected RGBA capture reference");
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = desc.BindFlags = 0;
    winrt::com_ptr<ID3D11Texture2D> copy;
    winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, copy.put()));
    context->CopyResource(copy.get(), texture);
    D3D11_MAPPED_SUBRESOURCE data{};
    winrt::check_hresult(context->Map(copy.get(), 0, D3D11_MAP_READ, 0, &data));
    auto done = wil::scope_exit([&] { context->Unmap(copy.get(), 0); });
    const size_t pitch = desc.Width * 4;
    std::vector<uint8_t> pixels(pitch * desc.Height);
    for (UINT y = 0; y < desc.Height; ++y)
        memcpy(pixels.data() + pitch * y, static_cast<const uint8_t*>(data.pData) + size_t(y) * data.RowPitch, pitch);
    return pixels;
}

winrt::com_ptr<ID3D11Texture2D> AsCapture(DeviceResources& resources, ID3D11Texture2D* rgba) {
    D3D11_TEXTURE2D_DESC size{};
    rgba->GetDesc(&size);
    auto bytes = ReadRgba(resources, rgba);
    for (size_t i = 0; i < bytes.size(); i += 4) std::swap(bytes[i], bytes[i + 2]);
    size.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    const D3D11_SUBRESOURCE_DATA upload{.pSysMem = bytes.data(), .SysMemPitch = size.Width * 4};
    winrt::com_ptr<ID3D11Texture2D> capture;
    winrt::check_hresult(resources.GetD3DDevice()->CreateTexture2D(&size, &upload, capture.put()));
    return capture;
}

// The real output and duplicate detector run against two GPU textures. The
// source returns scripted acquisition outcomes without opening a game window.
class CropSource final : public FrameSourceBase {
public:
    explicit CropSource(ID3D11Texture2D* initial) { _output.copy_from(initial); }
    const char* Name() const noexcept override { return "Lab crop"; }
    FrameSourceWaitType WaitType() const noexcept override { return FrameSourceWaitType::NoWait; }
    bool CanRotateOutput() const noexcept override { return enabled; }

    bool Reads(ID3D11Texture2D* texture) const {
        winrt::com_ptr<ID3D11Resource> resource;
        _outputSrv->GetResource(resource.put());
        return _output.get() == texture && resource.get() == texture;
    }

    ID3D11Texture2D* incoming = nullptr;
    bool enabled = true;
    FrameSourceState result = FrameSourceState::NewFrame;
private:
    bool _Initialize() noexcept override { return true; }
    FrameSourceState _Update() noexcept override {
        if (incoming) _deviceResources->GetD3DDC()->CopyResource(_output.get(), incoming);
        return result;
    }
};

// Exercise the full transition matrix, including a rejected in-place
// write before a rotating retry. Always deliver the same authored stream.
void CheckDetectionPolicy(DeviceResources& resources, ID3D11Texture2D* a, ID3D11Texture2D* b) {
    using State = FrameSourceState;
    using Mode = DuplicateFrameDetectionMode;
    auto* device = resources.GetD3DDevice();
    BackendDescriptorStore store;
    store.Initialize(device);
    D3D11_TEXTURE2D_DESC td{};
    a->GetDesc(&td);
    winrt::com_ptr<ID3D11Texture2D> one, two;
    winrt::check_hresult(device->CreateTexture2D(&td, nullptr, one.put()));
    winrt::check_hresult(device->CreateTexture2D(&td, nullptr, two.put()));
    for (auto policy : { FrameDetection{Mode::Always}, FrameDetection{Mode::Dynamic},
                         FrameDetection{Mode::Dynamic, true}, FrameDetection{Mode::Never} }) {
        CropSource source(one.get());
        Require(source.Initialize(resources, store, policy), "Cannot initialize test detector");
        const auto step = [&](ID3D11Texture2D* pixels, bool rotate, State expected, State result = State::NewFrame) {
            auto* current = source.GetOutput();
            auto* spare = current == one.get() ? two.get() : one.get();
            source.incoming = pixels;
            source.result = result;
            const auto observed = rotate ? source.UpdateInto(spare) : source.Update();
            Require(observed == expected && source.Reads(rotate && observed == State::NewFrame ? spare : current),
                    "Incorrect frame state, saved history or published texture");
        };
        const auto repeat = policy.mode == Mode::Never ? State::NewFrame : State::Waiting;
        step(a, false, State::NewFrame);
        step(b, true, State::NewFrame);
        for (auto fault : {State::Waiting, State::BlackOpening, State::Error}) {
            step(a, false, fault, fault);
            step(a, true, fault, fault);
            step(b, true, repeat);
            step(a, true, State::NewFrame);
            step(a, false, repeat);
            step(b, false, State::NewFrame);
            step(b, true, repeat);
        }
        // Sixteen changes, one skipped check. Then ten changes and two
        // skipped checks. With statistics enabled all three must be counted.
        auto* last = b;
        for (unsigned pass = 1; pass <= 2; ++pass) {
            for (unsigned i = 0; i < (pass == 1 ? 16u : 10u); ++i) {
                last = last == a ? b : a;
                step(last, (i & 2) != 0, State::NewFrame);
            }
            for (unsigned i = 0; i < pass; ++i) {
                step(last, i == 0, policy.mode == Mode::Always ? State::Waiting : State::NewFrame);
            }
        }
        step(last, true, repeat);
        const uint32_t expected = policy.statistics ? 3u : 0u;
        Require(source.GetStatisticsForDynamicDetection() == std::pair{expected, expected},
                "Dynamic duplicate prediction counters changed");
    }
}

void CheckCropHistory(DeviceResources& resources, ID3D11Texture2D* capture) {
    using State = FrameSourceState;
    auto* device = resources.GetD3DDevice();
    auto* context = resources.GetD3DDC();
    BackendDescriptorStore descriptors;
    descriptors.Initialize(device);
    D3D11_TEXTURE2D_DESC desc{};
    capture->GetDesc(&desc);
    winrt::com_ptr<ID3D11Texture2D> spare;
    winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, spare.put()));
    context->CopyResource(spare.get(), capture);
    CropSource source(capture);
    Require(source.Initialize(resources, descriptors, {DuplicateFrameDetectionMode::Dynamic, false, true}) &&
        source.Update() == State::NewFrame && source.Reads(capture),
        "Could not seed capture history");
    source.enabled = false;
    Require(source.UpdateInto(spare.get()) == State::Error && source.Reads(capture), "Fixed source accepted a spare");
    source.enabled = true;
    Require(source.UpdateInto(capture) == State::Error && source.UpdateInto(nullptr) == State::Error,
        "Missing or aliased capture target");
    for (auto result : {State::Waiting, State::Error, State::BlackOpening}) {
        source.result = result;
        Require(source.UpdateInto(spare.get()) == result && source.Reads(capture), "Unpublished input escaped");
    }
    source.result = State::NewFrame;
    Require(source.UpdateInto(spare.get()) == State::Waiting && source.Reads(capture),
        "An identical crop replaced the source");
    std::vector<uint32_t> black(size_t(desc.Width) * desc.Height, 0xff000000u);
    context->UpdateSubresource(spare.get(), 0, nullptr, black.data(), desc.Width * 4, 0);
    Require(source.UpdateInto(spare.get()) == State::NewFrame && source.Reads(spare.get()),
        "A changed crop was ignored");
    Require(source.UpdateInto(capture) == State::NewFrame && source.Reads(capture),
        "Failed to rotate back to the original crop");
    CheckDetectionPolicy(resources, capture, spare.get());
}

void CheckCapture(DeviceResources& resources, const fs::path& file, const fs::path& outputFolder,
    ID3D11Texture2D* original, std::vector<EffectDrawer>& graph) {
    auto* device = resources.GetD3DDevice();
    auto* context = resources.GetD3DDC();
    auto draw = [&] {
        EffectsProfiler unused;
        for (auto& pass : graph) pass.Draw(unused);
        return ReadRgba(resources, graph.back().GetOutputTexture());
    };
    D3D11_TEXTURE2D_DESC size{};
    original->GetDesc(&size);
    auto authored = TextureHelper::LoadTexture(file.c_str(), device);
    Require(bool(authored) && fs::create_directory(outputFolder), "Missing test capture or occupied output path");
    context->CopyResource(original, authored.get());
    const auto reference = draw();
    auto bytes = ReadRgba(resources, original);
    auto capture = AsCapture(resources, original);
    CheckCropHistory(resources, capture.get());
    VnSamplingRestore bgra, rgba;
    Require(bgra.Initialize(context, capture.get()) == S_OK && rgba.Initialize(context, original) == S_OK,
        "Could not create grid detector");
    Require(bgra.Output() == capture.get() && rgba.Output() == original, "Eager copy before grid activation");
    auto& model = graph.front();
    Require(!model.RebindSource(nullptr) && !model.RebindSource(model.GetOutputTexture()) &&
        model.GetTexture(0) == original && model.RebindSource(bgra.Output()), "Source guard or BGRA binding failed");
    std::vector<uint8_t> poison(bytes.size(), 0);
    context->UpdateSubresource(original, 0, nullptr, poison.data(), size.Width * 4, 0);
    bgra.Draw();
    Require(draw() == reference, "Direct BGRA changed effect pixels");
    context->CopyResource(original, authored.get());

    const auto wait = [&](VnSamplingRestore& stage) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!stage.Poll()) {
            Require(std::chrono::steady_clock::now() < deadline, "Expected bilinear source grid not detected");
            context->Flush();
            Sleep(1);
        }
        const SIZE grid = stage.RecoveredSize();
        Require(UINT(grid.cx) * 2 == size.Width && UINT(grid.cy) * 2 == size.Height && !stage.Poll(),
            "Wrong grid or repeated source change");
        stage.Draw();
        return ReadRgba(resources, stage.Output());
    };
    const auto recovered = wait(bgra);
    Require(recovered == wait(rgba) && recovered != ReadRgba(resources, original), "Different or ineffective reconstruction");
    for (size_t i = 3; i < bytes.size(); i += 4)
        Require(recovered[i] == bytes[i], "Grid reconstruction changed alpha");
    Require(model.RebindSource(bgra.Output()), "Could not switch to recovered surface");
    context->UpdateSubresource(capture.get(), 0, nullptr, poison.data(), size.Width * 4, 0);
    const auto first = draw();
    Require(model.RebindSource(rgba.Output()), "Could not replace the recovered input");
    context->UpdateSubresource(bgra.Output(), 0, nullptr, poison.data(), size.Width * 4, 0);
    Require(draw() == first && first != reference, "Stale effect resource on source transition");
    Require(model.RebindSource(original) && draw() == reference, "Cannot return to captured pixels");
    std::cout << "{\"direct\":true,\"recovered\":true,\"alpha\":true,\"restored\":true,\"rotation\":true}\n";
}

// Source timings include a resident GPU copy and the real duplicate gate.
// They deliberately exclude WGC, composition and presentation.
enum class SourceTiming { Off, Detect, Submit, Fused };

void RenderSequence(DeviceResources& resources, const std::vector<fs::path>& frames, const fs::path& folder,
    ID3D11Texture2D* source, std::vector<EffectDrawer>& graph, VnAutoDialogue& ink,
    VnIndirectState* changes, const DXGI_ADAPTER_DESC3& adapter, bool noFp16, unsigned repeats, bool rotate, SourceTiming measure, bool useFence) {
    auto* device = resources.GetD3DDevice();
    auto* context = resources.GetD3DDC();
    D3D11_TEXTURE2D_DESC original{};
    source->GetDesc(&original);
    const auto clock = Query(device, D3D11_QUERY_TIMESTAMP_DISJOINT);
    const auto begin = Query(device, D3D11_QUERY_TIMESTAMP);
    const auto end = Query(device, D3D11_QUERY_TIMESTAMP);
    winrt::com_ptr<ID3D11Fence> fence;
    wil::unique_event_nothrow gpuDone;
    uint64_t signal = 0;
    if (useFence) {
        Require(repeats && measure != SourceTiming::Off, "Fence timing needs a resident capture sequence");
        winrt::check_hresult(device->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put())));
        Require(gpuDone.try_create(wil::EventOptions::None, nullptr), "Cannot create GPU timer event");
    }
    winrt::com_ptr<ID3D11Buffer> arguments, compareArguments;
    if (changes && !repeats) {
        auto stagingFor = [&](ID3D11Buffer* plan) {
            D3D11_BUFFER_DESC staging{};
            plan->GetDesc(&staging);
            staging.Usage = D3D11_USAGE_STAGING;
            staging.BindFlags = staging.MiscFlags = 0;
            staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            winrt::com_ptr<ID3D11Buffer> result;
            winrt::check_hresult(device->CreateBuffer(&staging, nullptr, result.put()));
            return result;
        };
        arguments = stagingFor(changes->Arguments());
        compareArguments = stagingFor(changes->CompareArguments());
    }
    Require(fs::create_directory(folder), "Sequence output directory must be new");
    std::cout << fmt::format(R"({{"adapter_vendor":{},"adapter_device":{},"no_fp16":{},"frames":[)",
                             adapter.VendorId, adapter.DeviceId, noFp16);
    const auto loadFrame = [&](size_t i) {
        auto frame = TextureHelper::LoadTexture(frames[i].c_str(), device);
        Require(bool(frame), "Cannot load authored sequence frame");
        D3D11_TEXTURE2D_DESC input{};
        if (original.Format == DXGI_FORMAT_B8G8R8A8_UNORM) frame = AsCapture(resources, frame.get());
        frame->GetDesc(&input);
        Require(input.Width == original.Width && input.Height == original.Height && input.Format == original.Format,
            "All sequence frames must have the same extent and format");
        return frame;
    };
    VnSamplingRestore sampling;
    auto* probe = rotate && sampling.Initialize(context, source) == S_OK ? &sampling : nullptr;
    const VnCaptureInputs readers{graph.front(), &ink, probe};
    const bool timedSource = measure != SourceTiming::Off;
    BackendDescriptorStore store;
    std::optional<CropSource> capture;
    if (timedSource) {
        Require((repeats || measure == SourceTiming::Fused) && changes && original.Format == DXGI_FORMAT_B8G8R8A8_UNORM,
                "Source timings require a positive repeat count and a region graph with BGRA input");
        store.Initialize(device);
        capture.emplace(source);
        Require(rotate || measure != SourceTiming::Fused, "Fused detection needs retained BGRA");
        const auto mode = measure != SourceTiming::Submit ? DuplicateFrameDetectionMode::Dynamic :
            DuplicateFrameDetectionMode::Never;
        Require(capture->Initialize(resources, store, {mode, false, true}), "Cannot initialize the capture timer");
    }
    const auto acquire = [&](ID3D11Texture2D* pixels) {
        auto* spare = changes ? changes->SpareCapture() : nullptr;
        if (!capture) {
            context->CopyResource(spare ? spare : source, pixels);
        } else {
            capture->incoming = pixels;
            const bool fused = measure == SourceTiming::Fused;
            const auto result = fused ? changes->UpdateCapture(*capture, readers) :
                (spare ? capture->UpdateInto(spare) : capture->Update());
            if (result == FrameSourceState::Waiting) return false;
            Require(result == FrameSourceState::NewFrame, "Capture benchmark failed to acquire the surface");
        }
        if (spare) {
            if (measure != SourceTiming::Fused)
                Require(changes->AcceptCapture(spare, readers), "Could not rotate the capture");
            source = spare;
        }
        return true;
    };
    const auto draw = [&] {
        if (changes) {
            Require(changes->Plan() && changes->DrawArtwork(graph), "Verified effect graph did not dispatch");
        } else {
            EffectsProfiler unused;
            for (const auto& effect : graph) effect.Draw(unused);
        }
        auto* output = ink.Draw(changes);
        if (changes) changes->Commit(rotate ? source : nullptr);
        return output;
    };

    // Correctness captures deliberately read every frame back. For timings
    // keep the whole animation on the device, without PNG I/O or plan readback.
    std::vector<winrt::com_ptr<ID3D11Texture2D>> resident;
    if (repeats) {
        const auto bytes = uint64_t(original.Width) * original.Height * 4 * frames.size();
        Require(bytes <= (256ull << 20), "Timed sequence exceeds the 256 MiB input budget");
        resident.reserve(frames.size());
        for (size_t i = 0; i < frames.size(); ++i) resident.push_back(loadFrame(i));
        for (size_t i = 0; i < std::max<size_t>(frames.size(), 16u); ++i) {
            context->ClearState();
            if (acquire(resident[i % frames.size()].get())) draw();
        }
        // Re-establish the same last -> first transition for every lap.
        context->ClearState();
        if (acquire(resident.back().get())) draw();
    }
    for (size_t i = 0; i < frames.size() * (repeats ? repeats : 1u); ++i) {
        auto frame = repeats ? resident[i % frames.size()] : loadFrame(i);
        context->ClearState();
        bool deferred = false;
        if (rotate && !repeats && i) {
            auto* spare = changes->SpareCapture();
            Require(spare && spare != source && !changes->AcceptCapture(source, readers),
                    "History accepted the active surface as a spare");
            if (i % 7 == 1) {
                draw(); // Idle redraw, no new frame.
                Require(changes->SpareCapture() == spare, "Redraw consumed the pending capture");
                context->ClearState();
            }
            if (i % 3 == 2) {
                deferred = acquire(loadFrame(0).get()); // An undrawn intermediate capture.
                Require(deferred == !changes->SpareCapture(), "Uncommitted input replaced history");
            }
        }
        using Timer = std::chrono::steady_clock;
        if (!timedSource) acquire(frame.get());
        const auto issued = Timer::now();
        context->Begin(clock.get());
        context->End(begin.get());
        const bool changed = !timedSource || acquire(frame.get()) || deferred;
        const auto acquired = Timer::now();
        if (!repeats && measure == SourceTiming::Fused && changed && i % 9 == 4) {
            // An abandoned forced plan must not leave stale prepared bounds.
            Require(changes->Plan(true), "Failed to prepare an unused complete plan");
            context->ClearState();
        }
        Require(!probe || probe->CanRotate(source), "Sampling probe retained an obsolete input");
        auto* output = changed ? draw() : ink.Output();
        const auto submitted = Timer::now();
        context->End(end.get());
        context->End(clock.get());
        if (arguments) context->CopyResource(arguments.get(), changes->Arguments());
        if (i && compareArguments) context->CopyResource(compareArguments.get(), changes->CompareArguments());
        if (fence) {
            // Mirror the player's completion barrier. Fetch GPU timestamps
            // only afterwards so polling the query cannot inflate the wait.
            winrt::check_hresult(Graphics::CompleteGpuWork(device, context, fence.get(), signal, gpuDone.get(), 5000));
        } else {
            context->Flush();
        }
        const auto synchronized = Timer::now();
        const auto stamp = ReadQuery<D3D11_QUERY_DATA_TIMESTAMP_DISJOINT>(context, clock.get());
        const uint64_t start = ReadQuery<uint64_t>(context, begin.get()), finish = ReadQuery<uint64_t>(context, end.get());
        const auto completed = Timer::now();
        const auto elapsed = stamp.Frequency && !stamp.Disjoint && finish >= start ?
            fmt::format("{:.6f}", double(finish - start) * 1000.0 / double(stamp.Frequency)) : "null";
        std::cout << (i ? "," : "") << fmt::format(R"({{"i":{},"gpu_ms":{})", i, elapsed);
        if (timedSource) {
            auto micros = [&](auto t) { return std::chrono::duration<double, std::micro>(t - issued).count(); };
            std::cout << fmt::format(R"(,"draw":{},"acquire_us":{:.3f},"issued_us":{:.3f},"complete_us":{:.3f})",
                                     changed, micros(acquired), micros(submitted), micros(completed));
            if (fence) std::cout << fmt::format(R"(,"fence_us":{:.3f})", micros(synchronized));
        }
        if (arguments) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            winrt::check_hresult(context->Map(arguments.get(), 0, D3D11_MAP_READ, 0, &mapped));
            const auto* numbers = static_cast<const UINT*>(mapped.pData);
            std::cout << ",\"groups\":[";
            for (UINT pass = 0; pass < changes->PassCount(); ++pass) {
                std::cout << (pass ? "," : "") << (changed ?
                    fmt::format("[{},{},{}]", numbers[pass * 3], numbers[pass * 3 + 1], numbers[pass * 3 + 2]) : "[0,0,0]");
            }
            std::cout << ']';
            context->Unmap(arguments.get(), 0);
            if (i) {
                winrt::check_hresult(context->Map(compareArguments.get(), 0, D3D11_MAP_READ, 0, &mapped));
                const auto* tiles = static_cast<const UINT*>(mapped.pData);
                std::cout << fmt::format(",\"compared_tiles\":[{},{}]", tiles[0], tiles[1]);
                context->Unmap(compareArguments.get(), 0);
            }
        }
        std::cout << '}';
        if (!repeats) SavePng(resources, output, folder / frames[i].filename());
    }
    std::cout << "]}\n";
}

}

int wmain(int argc, wchar_t** argv) {
    std::wstring_view adapterName = L"auto";
    if (argc > 2 && std::wstring_view(argv[1]) == L"--adapter") {
        adapterName = argv[2];
        argv += 2;
        argc -= 2;
    }
    const bool player = argc > 1 && std::wstring_view(argv[1]) == L"--player";
    if (player) {
        ++argv;
        --argc;
    }
    std::wstring_view tail = argc > 1 ? std::wstring_view(argv[argc - 1]) : std::wstring_view{};
    const bool useFence = tail.starts_with(L"--sequence-regions-bgra-") && tail.ends_with(L"-fence");
    if (useFence) tail.remove_suffix(6);
    auto measure = SourceTiming::Off;
    if (tail == L"--sequence-regions-bgra-rotate-fused") {
        measure = SourceTiming::Fused;
        tail.remove_suffix(6);
    } else if (tail.starts_with(L"--sequence-regions-bgra") && (tail.ends_with(L"-detect") || tail.ends_with(L"-submit"))) {
        measure = tail.ends_with(L"-detect") ? SourceTiming::Detect : SourceTiming::Submit;
        tail.remove_suffix(7);
    }
    const bool rotate = tail == L"--sequence-regions-bgra-rotate";
    if (rotate) tail.remove_suffix(7);
    const bool captureBgra = tail == L"--sequence-regions-bgra" || tail == L"--sequence-full-bgra";
    if (captureBgra) tail.remove_suffix(5);
    const bool partialSequence = tail == L"--sequence-regions";
    const bool captureCheck = tail == L"--check-capture";
    const bool sequence = partialSequence || tail == L"--sequence-full" || captureCheck;
    if (sequence) --argc;
    const bool fitted = argc > 3 && std::wstring_view(argv[argc - 3]) == L"--fitted-from";
    if (fitted) argc -= 3;
    const auto fitArgs = argv + argc;
    const auto dialogueOption = argc > 1 ? std::wstring_view(argv[argc - 1]) : std::wstring_view{};
    const bool paired = dialogueOption == L"--compare-dialogue";
    const bool singleProtected = paired || dialogueOption == L"--auto-dialogue";
    const bool protect = player ? (argc > 2 && std::wstring_view(argv[2]) != L"pixel-art") : singleProtected || sequence;
    if (singleProtected) --argc;
    if (argc != 9 && argc != 13) {
        std::cerr << "Usage: EffectLab [--adapter auto|intel|nvidia|amd|warp] [--player] <scratch directory containing effects> <preset> "
                     "<input.png> <new output.png> <width or 0> <height or 0> <samples> <native|fp32> "
                     "[dialogue left top right bottom] [--auto-dialogue|--compare-dialogue] [--fitted-from width height]\n"
                     "--player applies automatic fitting and dialogue protection to anime4k-denoise, cunny, ravu-lite or pixel-art.\n"
                     "Use --check-capture to verify an exact 2x bilinear grid and RGBA/BGRA handoff.\n"
                     "For a directory of PNG frames and a new output directory, append --sequence-full or --sequence-regions.\n"
                     "Append -bgra to either sequence option to use the capture format.\n"
                     "Add --player to an anime4k-denoise or cunny sequence to use the player fit and hardware policy.\n"
                     "Use --sequence-regions-bgra-rotate-fused to share capture comparisons with region planning.\n"
                     "Use --sequence-regions-bgra-rotate to keep the committed WGC crop.\n"
                     "For resident BGRA region timings append -detect or -submit to include capture with or without duplicate detection.\n"
                     "Append -fence to -fused, -detect or -submit timings for the player completion barrier.\n"
                     "Use zero samples for per-frame comparisons or a positive lap count for resident GPU timings.\n";
        return 2;
    }
    try {
        Require(!player || (!captureCheck && !fitted && !singleProtected && argc == 9),
                "Player mode selects the dialogue policy automatically");
        const fs::path inputFile = fs::absolute(argv[3]);
        const fs::path outputFile = fs::absolute(argv[4]);
        Require(!fs::exists(outputFile) && (sequence || outputFile.extension() == L".png"), "Output must be new");
        std::vector<fs::path> frames;
        if (sequence) {
            for (const auto& entry : fs::directory_iterator(inputFile)) {
                if (entry.is_regular_file() && entry.path().extension() == L".png") frames.push_back(entry.path());
            }
            std::ranges::sort(frames);
            Require(!frames.empty() && frames.size() <= 128, "Expected a short PNG sequence");
        }
        fs::current_path(fs::absolute(argv[1]));
        Require(fs::exists(".vn-effect-lab") && fs::is_directory("effects"), "Expected a marked scratch effects directory");
        fs::create_directory("logs");
        Logger::Get().Initialize(spdlog::level::info, LR"(logs\effect-lab.log)", 1000000, 1);

        winrt::init_apartment(winrt::apartment_type::single_threaded);
        auto apartment = wil::scope_exit([] { winrt::uninit_apartment(); });
        DeviceResources resources;
        const auto adapter = Vn::Lab::InitializeAdapter(resources, adapterName);
        auto* device = resources.GetD3DDevice();
        auto input = TextureHelper::LoadTexture(sequence ? frames.front().c_str() : inputFile.c_str(), device);
        Require(bool(input), "Could not load the source image");
        D3D11_TEXTURE2D_DESC size{};
        input->GetDesc(&size);
        if (sequence) {
            size.Usage = D3D11_USAGE_DEFAULT;
            if (captureBgra) size.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            input = nullptr;
            winrt::check_hresult(device->CreateTexture2D(&size, nullptr, input.put()));
        }
        constexpr unsigned limit = D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION;
        const unsigned width = ReadUnsigned(argv[5], limit);
        const unsigned height = ReadUnsigned(argv[6], limit);
        Require((width == 0) == (height == 0), "Specify both output dimensions, or both zero for native 2x");
        const unsigned samples = ReadUnsigned(argv[7], 200);
        if (paired) Require(samples && !sequence, "Paired dialogue timings require a still image and nonzero samples");
        const std::wstring_view precision = argv[8];
        Require(precision == L"fp32" || precision == L"native", "Unknown precision");

        Vn::Profile profile;
        const std::wstring_view preset = argv[2];
        Require(!player || preset == L"anime4k-denoise" || preset == L"cunny" || preset == L"ravu-lite" || preset == L"pixel-art",
                "Expected a player preset");
        const VnAnimeModel* anime = nullptr;
        if (sequence) {
            if (preset == L"anime4k-denoise") anime = &VnAnimeModels[0];
            if (preset == L"anime4k-vl") anime = &VnAnimeModels[1];
            if (preset == L"anime4k-ul") anime = &VnAnimeModels[2];
            Require((preset == L"cunny" || anime) && !fitted && argc == 9,
                    "Expected a CuNNy or Anime4K sequence preset");
        }
        const std::string_view restoration = Restoration(preset);
        const bool bilinear = preset == L"bilinear" || (!restoration.empty() && !preset.ends_with(L"-cunny"));
        if (!bilinear && restoration.empty()) {
            profile.effect = anime ? Vn::Effect::Anime4KDenoise : ReadPreset(preset);
        }
        if (argc == 13) {
            Require(profile.effect == Vn::Effect::DialogueClamp || profile.effect == Vn::Effect::DialogueBilinear,
                "Dialogue bounds require a dialogue preset");
            auto& bounds = profile.dialogue.bounds;
            for (size_t index = 0; index < bounds.size(); ++index) {
                const wchar_t* argument = argv[index + 9];
                wchar_t* end = nullptr;
                const float value = std::wcstof(argument, &end);
                Require(end != argument && !*end && std::isfinite(value) && value >= 0 && value <= 1,
                    "Dialogue bounds must be finite and in [0,1]");
                bounds[index] = value;
            }
            Require(bounds[0] < bounds[2] && bounds[1] < bounds[3], "Dialogue bounds must be ordered");
        }
        auto chain = bilinear ? std::vector<EffectOption>{ EffectOption{.name = "Bilinear"} }
                              : Vn::MakeEffects(profile);
        if (!restoration.empty()) {
            chain.insert(chain.begin(), EffectOption{.name = std::string(restoration)});
        }
        const SIZE target{LONG(width ? width : size.Width * 2), LONG(height ? height : size.Height * 2)};
        const bool playerFit = player && ConfigurePlayer(profile, resources, precision == L"fp32", input.get(), size, target, chain);
        if (player && anime) {
            // ConfigurePlayer has already selected the model and its fit.
            // A tier substituted by the device must be validated as itself.
            anime = FindVnAnimeModel(chain.front().name);
            Require(anime != nullptr, "Player selected an unsupported sequence model");
        } else if (anime) {
            chain.front().name = anime->name;
            const SIZE doubled{int(size.Width * 2), int(size.Height * 2)};
            if (target.cx != doubled.cx || target.cy != doubled.cy) {
                chain.emplace_back(VnQuality::PlanOutputFit(doubled, target, anime != &VnAnimeModels[0]).detail
                    ? EffectOption{.name = "VisualNovel\\VnOutputFit"} : VnQuality::BicubicFit(ScalingType::Absolute));
            }
        } else if (!player && !bilinear && profile.effect == Vn::Effect::Anime4KDenoise && width &&
            (width != size.Width * 2 || height != size.Height * 2)) {
            chain.emplace_back().name = "Bicubic";
        }
        chain.back().scalingType = ScalingType::Absolute;
        chain.back().scale = {float(target.cx), float(target.cy)};
        if (fitted) {
            const auto w = ReadUnsigned(fitArgs[1], limit), h = ReadUnsigned(fitArgs[2], limit);
            Require(protect && w && h && w < size.Width && h < size.Height, "Invalid original game size");
            chain.insert(chain.begin(), EffectOption{.name = "Bicubic", .scalingType = ScalingType::Absolute,
                .scale = {float(w), float(h)}});
        }
        const auto flags = precision == L"fp32" || !resources.IsFP16Supported()
            ? EffectCompilerFlags::NoFP16 : EffectCompilerFlags::None;
        BackendDescriptorStore descriptors;
        descriptors.Initialize(device);
        ID3D11Texture2D* output = input.get();
        ID3D11Texture2D* working = nullptr;
        std::vector<EffectDrawer> graph;
        graph.reserve(chain.size());
        std::array<std::string_view, 2> digests{};
        Require(!partialSequence || chain.size() <= digests.size(), "Regional graph has too many effects");
        for (const auto& option : chain) {
            EffectDesc desc;
            desc.name = option.name;
            const bool regional = partialSequence;
            auto passFlags = flags;
            if ((playerFit || (anime && chain.size() == 2)) && &option == &chain.back()) {
                passFlags = EffectCompilerFlags::NoFP16;
                if (!option.parameters.empty()) passFlags |= EffectCompilerFlags::InlineParams;
            }
            if (regional) passFlags |= EffectCompilerFlags::VnIndirectDispatch;
            Require(EffectCompiler::Compile(desc, passFlags, (player || anime) ? &option.parameters : nullptr,
                regional ? &digests[graph.size()] : nullptr) == 0, "Magpie effect compile failed");
            Require((desc.flags & EffectFlags::UseDynamic) == 0, "EffectLab requires static effect constants");
            Require(graph.emplace_back().Initialize(desc, option, resources, descriptors, &output),
                "Magpie effect drawer initialization failed");
            if (fitted && graph.size() == 1) working = output;
        }

        if (captureCheck) {
            Require(!samples && frames.size() == 1, "Expected one bilinear 2x PNG in a directory and zero repeats");
            CheckCapture(resources, frames.front(), outputFile, input.get(), graph);
            return 0;
        }
        VnAutoDialogue dialogue;
        if (protect) {
            winrt::check_hresult(dialogue.Initialize(resources.GetD3DDC(), input.get(), output, working, partialSequence));
            if (dialogue.Output()) output = dialogue.Output();
        }
        if (sequence) {
            Require(dialogue.Output() && (graph.size() == 2 || (anime && graph.size() == 1)),
                    "Expected an artwork graph and automatic ink");
            VnIndirectState changes;
            if (partialSequence && anime) {
                Require(changes.InitializeAnime4K(resources.GetD3DDC(), graph, digests[0], digests[1], true),
                        "Cannot plan verified Anime4K changes");
            } else if (partialSequence) {
                D3D11_TEXTURE2D_DESC finalTexture{};
                output->GetDesc(&finalTexture);
                const VnDirtyGraph geometry{
                    .cunnySourceSha256 = digests[0], .bicubicSourceSha256 = digests[1], .magpieFxVersion = 4,
                    .source = {int(size.Width), int(size.Height)}, .cunnyOutput = {2 * int(size.Width), 2 * int(size.Height)},
                    .finalOutput = {int(finalTexture.Width), int(finalTexture.Height)}, .indirectDispatchABI = VnDirtyGraph::IndirectDispatchABI
                };
                Require(dialogue.SupportsRegions() && changes.Initialize(resources.GetD3DDC(), input.get(), geometry, true) && changes.PlansDialogue(),
                    "Cannot plan verified artwork and ink changes");
            }
            RenderSequence(resources, frames, outputFile, input.get(), graph, dialogue, partialSequence ? &changes : nullptr,
                           adapter, flags == EffectCompilerFlags::NoFP16, samples, rotate, measure, useFence);
            return 0;
        }
        if (player) {
            D3D11_TEXTURE2D_DESC actual{};
            output->GetDesc(&actual);
            Require(actual.Width == UINT(target.cx) && actual.Height == UINT(target.cy), "Incorrect player output dimensions");
        }
        if (paired) Require(bool(dialogue.Output()), "Expected the automatic dialogue pass for paired timing");
        std::vector<double> ordinary;
        const auto elapsed = Render(device, resources.GetD3DDC(), graph, samples, dialogue.Output() ? &dialogue : nullptr,
                                    paired ? &ordinary : nullptr);
        SavePng(resources, output, outputFile);
        std::cout << fmt::format(R"({{"adapter_vendor":{},"adapter_device":{},"no_fp16":{},)"
                                R"("requested_samples":{},"gpu_ms":[)",
            adapter.VendorId, adapter.DeviceId, flags == EffectCompilerFlags::NoFP16, samples);
        const auto printTimings = [](const std::vector<double>& timings) {
            for (size_t index = 0; index < timings.size(); ++index) std::cout << (index ? "," : "") << timings[index];
            std::cout << ']';
        };
        printTimings(elapsed);
        if (player) {
            std::cout << fmt::format(R"(,"output":[{},{}],"dialogue":{},"effects":[)", target.cx, target.cy, bool(dialogue.Output()));
            for (size_t i = 0; i < chain.size(); ++i) {
                auto name = chain[i].name;
                std::replace(name.begin(), name.end(), '\\', '/');
                std::cout << (i ? "," : "") << '"' << name << '"';
            }
            std::cout << ']';
        }
        if (paired) {
            std::cout << ",\"ordinary_gpu_ms\":[";
            printTimings(ordinary);
        }
        std::cout << "}\n";
        return 0;
    } catch (const winrt::hresult_error& error) {
        std::cerr << winrt::to_string(error.message()) << '\n';
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    }
    return 1;
}
