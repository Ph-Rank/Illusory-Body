# CuNNy D3D11 shader checks

This diagnostic builds the CuNNy 4x16 NVL passes with Windows SDK FXC
and executes them with the same pass order, texture formats and thread
group shape used by MagpieFX. It runs on the default hardware adapter
or WARP with `--warp`. It exercises shader math and the 2× compute
output without opening or capturing a window.

From a Developer PowerShell configured for x64 at the root:

```powershell
New-Item -ItemType Directory work/shader_tests -Force
Push-Location work/shader_tests
cl.exe /nologo /std:c++20 /utf-8 /EHsc /O2 /W4 ../../tools/shader_tests/CunnyD3D11.cpp ../../tools/shader_tests/IndirectPlan.cpp /Fe:CunnyD3D11.exe /link d3d11.lib dxgi.lib
Pop-Location
```

Run the verifier with Python, NumPy, and Pillow on the path, replacing
the FXC path with your installed Windows SDK tool.

```powershell
python -B tools/shader_tests/verify_dialogue.py --fxc 'C:/Program Files (x86)/Windows Kits/10/bin/10.0.26100.0/x64/fxc.exe' --runner work/shader_tests/CunnyD3D11.exe --work work/shader_tests/fp32 --dataset work/visual_bench/dataset
```

The default uses full precision. Add `--min-precision` and a separate work
directory to exercise the shader's min16float declarations. Actual precision
depends on the hardware and driver.

The verifier checks strength zero, invalid bounds, bilinear and local-range
clamp endpoints, no changes outside the feather, and output alpha. It uses
an odd-size synthetic signal to check padded thread edges. A fitted route
runs the upstream Bicubic sampling function after CuNNy, then checks exact
endpoint behavior and pixels away from its sampling footprint. The optional
dataset also produces four actual shader output PNGs per fixture for the
visual benchmark. The fit implementation validates the shader stages using
standalone bindings. The application must independently validate its
composition, scaling geometry and capture/input behavior.


`time_variants.py` measures only GPU timestamp intervals after eight warmup
dispatches for each order-rotated comparison. It records full samples,
median, p95 and the actual adapter ID. Keep desktop scaling and stream tests
idle for representative results and record the observed conditions with
`--conditions`. Pass the FXC-built `cso` subfolder from the verifier as
`--shader-root`. Use `--fit` to include the upstream Bicubic pass.

`roi_planner.py` exercises the backward tile dependency planner with a
controlled CPU graph. `verify_partial.py` confirms it on the actual FXC
CuNNy passes. It takes the same SDK, runner and optional dataset arguments
as `verify_dialogue.py` and writes to a separate work directory. It verifies
both consecutive and coalesced frame updates and checks that omitting an
earlier dirty rectangle produces stale bytes. See [DIRTY-REGIONS.md](DIRTY-REGIONS.md)
for the application integration design and validation boundaries.

The Windows SDK compiles the production tile comparison and pass planning shaders in
`src/Magpie.Core/shaders` into the player at build time.
`check_ink_regions.py` exercises its ten production passes, the four spatial
regions, overlapping filter neighborhoods, repeated frames and sampled fade
detection. It compares each complete RGBA image against a separately rendered
full frame. The optional `--baseline-lab` records dispatch counts from an
earlier executable on the same images.

`verify_indirect.py` uses the frozen single-rectangle planner in
`single_region_v1.hlsl` to test the original GPU-only calls. Stock and
indirect results match byte-for-byte on sparse, identical, and dense input
changes, including 3× outputs via the canonical Bicubic shader. Its diagnostic
readback is after compute, never in the plan path. `time_indirect.py` tracks
GPU timestamps for both paths. `live_compare.py` compares isolated copies of
the local candidate with an original fixture; it needs a free foreground
desktop, working WGC capture, and a candidate supporting `--measure`.

Use `--stock-effect` to compile the original CuNNy kernel with the standalone
FXC wrapper. For the exact application shader bytecode, build
`CunnyEffectAbiTests.cpp` against the current `Magpie.Core.lib` and its native
dependencies. Run the executable from a private `compiler-abi-test` directory
marked by an empty `.vn-effect-abi-test-scratch` file. Its `effects` directory
must contain copies of `CuNNy2/CuNNy-4x16-NVL.hlsl`,
`VisualNovel/CuNNy-4x16-NVL-Dialogue.hlsl`, `Bicubic.hlsl`, and `StubDefs.hlsli`.
The test modifies and restores those copies. It verifies resource slots,
source identity, and cache behavior, then exports full and t15 bytecode in
`emitted-fp32` and `emitted-min16`.

Pass `--compiled-work` with the scratch directory to execute those compiled
shaders. Set `VN_SHADER_TEST_BGRA8=1` to use the capture-style BGRA8 texture
instead of the diagnostic's RGBA8 default. Set `VN_SHADER_TEST_VENDOR` to a
DXGI vendor ID such as `0x10DE` or `0x8086` to require that hardware. For
WARP, clear `VN_SHADER_TEST_VENDOR` and pass `--warp`.

`multiregion_planner.py` compares one bounding rectangle with horizontal and
vertical two-rectangle proposals, including the retained CuNNy and Bicubic
footprints. `verify_multiregion.py` runs the candidate planner against the
same Magpie bytecode. It takes the `--compiled-work` directory from the
ABI test and the original fixtures via `--dataset`. Set `--timing-conditions`
to record the GPU compute and CPU command submission intervals on a quiet
hardware adapter.

## Measure the four player presets

Build the developer host with `tools/build/Build-Dev.ps1 -BuildEffectLab`.
From a scratch directory with a copy of the package's `effects` folder, create
a blank `.vn-effect-lab` marker. Use a new output file for each run.

```powershell
& $lab --adapter nvidia --player . anime4k-denoise $source .\frame.png 2880 1620 64 native
```

The other preset names are `cunny`, `ravu-lite` and `pixel-art`. Supply the
effective picture dimensions, without letterboxing. The player and the lab
use the same Anime4K budget, CuNNy fitting parameters and output filter
selection. The lab reports the effects actually dispatched and whether
automatic dialogue protection ran. It fails if an effect cannot be created.
The interactive player can retry with a lighter model.

Times cover the warm GPU passes for a complete still frame. They exclude
capture, source grid detection, region updates, display, input and loading.
Record power state, output dimensions, model and adapter with any comparison.
For performance regressions, keep the input file and selected model fixed.

## Frame transfer test

Run this test from an x64 Developer PowerShell at the repository root.
It needs only MSVC and the Windows SDK. It opens no windows and captures no desktop pixels.
The synchronous run verifies each copy. The concurrent run uses the player’s composition queue
and a second D3D11 device. It can skip superseded requests. Every accepted image must match its
publication, including after rebinds. A checkpoint every 16 submissions verifies the latest frame.
This exercises texture transfer independently of the Windows compositor.

```powershell
New-Item -ItemType Directory -Force work/shader_tests | Out-Null
cl.exe /nologo /utf-8 /std:c++20 /O2 /EHsc /W4 /WX /permissive- /Fowork/shader_tests/GpuFrameTests.obj /Fework/shader_tests/GpuFrameTests.exe tools/shader_tests/GpuFrameTests.cpp /link D3D11.lib DXGI.lib D3DCompiler.lib Ole32.lib
if ($LASTEXITCODE) { throw "Compilation failed" }
& .\work\shader_tests\GpuFrameTests.exe
if ($LASTEXITCODE) { throw "Hardware transfer failed" }
& .\work\shader_tests\GpuFrameTests.exe --warp
if ($LASTEXITCODE) { throw "WARP transfer failed" }
```

Each run creates a producer and a consumer on the same adapter. Hardware
runs exercise every distinct local DXGI adapter LUID, including devices
with matching names. The test checks unsignalled events, stale completion,
the device loss sentinel, unpublished texture keys and every output pixel
across four sizes. The transfer interval includes rendering a solid color,
the two GPU fences and the keyed texture exchange. Readback and validation
happen after the timer stops. These microseconds measure only this synthetic
transfer. Shader inference, capture, compositor latency and input require
separate measurements.

## Render worker coordination

From the same Developer PowerShell, restore the solution's WIL dependency
first. This test also works without a display or D3D device.

~~~powershell
New-Item -ItemType Directory -Force work/shader_tests | Out-Null
$wil = (Get-ChildItem -Directory packages/Microsoft.Windows.ImplementationLibrary.* | Sort-Object Name -Descending | Select-Object -First 1).FullName + '/include'
cl.exe /nologo /utf-8 /std:c++20 /O2 /EHsc /W4 /WX /permissive- /DNOMINMAX /DUNICODE /D_UNICODE /Isrc/Magpie.Core /I"$wil" /Fowork/shader_tests/RenderThreadTests.obj /Fework/shader_tests/RenderThreadTests.exe tools/shader_tests/RenderThreadTests.cpp /link User32.lib
if ($LASTEXITCODE) { throw "Compilation failed" }
& .\work\shader_tests\RenderThreadTests.exe
if ($LASTEXITCODE) { throw "Render thread tests failed" }
~~~

This exercises the production wait and job admission code with real Win32
threads and handles. It checks 5,000 consecutive exchanges, an empty detached
reply, a worker exiting without a reply, a late reply after timeout, concurrent
shutdown, and pending messages that have already been peeked. Resize and
screenshot behavior in a live application require a separate test.

## Dispatcher and capture lifetime

The [core checks](../build/README.md#core-regression-checks) also run
`DispatcherTests.cpp` and `CaptureRetirementTests.cpp`. The dispatcher
test uses real Windows worker threads, an STA queue and a pending batch of
callbacks. It exercises termination before startup, failed apartment setup,
timer and relay wake order, preserving the owner quit message and rejecting
work after shutdown. Each repeated shutdown must finish within five seconds.
The capture test uses stand-in sessions that can block or fail during close.
It requires bounded admission and successful reuse after retirement. Validate
Windows Graphics Capture separately on a Windows desktop.

### Replaying the player graph

An `--player` sequence applies the same hardware tier and sizing parameters
as a still render for `anime4k-denoise` and `cunny`. Use a directory with
lexically ordered, equally sized source PNG files. Keep inputs at their
original resolution. Include a changed frame and restore a previous one
to cover stale history in addition to identical frames.

```powershell
& $lab --adapter nvidia --player . anime4k-denoise $frames .\full 2880 1620 0 native --sequence-full
& $lab --adapter nvidia --player . anime4k-denoise $frames .\regional 2880 1620 0 native --sequence-regions-bgra-rotate-fused
```

Compare the decoded RGBA pixels of each output pair. A zero repeat count
exports every frame, including duplicates. The rotating path also exercises
idle redraw, discarded input and an unused full plan. For timing, use the
same source and a positive repeat count. The timing run omits these faults
and reads no PNGs while measuring. This exercises the GPU and capture
protocol without launching a game or creating live capture sessions.

## Sparse changes and dispatch bounds

Run the transfer test above with `--plans` to exercise the two production
planning shaders on 512 patterns per graph. Use `--all-plans` to cover all
65,536 occupancy masks on the 4 by 4 grid. Add `--warp` for software rendering.
The test sends one changing tile per occupied cell, including clipped edges.
It checks every pass against the union of single-tile dispatches, validates
packed row counts and ensures rectangles fit the complete draw. This isolates
partitioning errors. Use the image test below for pixel and filter correctness.


Use the same model, device and precision for both sides of the comparison.
Point `$effects` at the shader source directory and choose a new output path.

~~~powershell
python tools/shader_tests/check_artwork_regions.py --lab $lab --effects $effects --output $out --adapter nvidia --case fractional --case hd --bgra --rotate --fused --grid
~~~

The first 51 frames stay unchanged. The 29 additional frames vary individual
cells, sparse cross-cell patterns, alpha and a corner texel on the last tile.
The test checks the final RGBA bytes, the initial and repeated dispatch counts
and the localized work for a one-bit change. It can catch a lost update even
when the final scene contains very little motion. Run with `--adapter intel`
or `--adapter warp` to cover other devices. The timing workload, if requested
with `--laps`, remains the original resident subset for comparability.
