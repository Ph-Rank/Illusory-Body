# Moonlight receiver Lanczos experiment

This patch adds an opt-in separable Lanczos upscale to the Vulkan/libplacebo renderer in Moonlight Qt commit `990229fbb8bd31348adb773c1a3f0a624145cb1d`. It keeps Moonlight's own video rectangle, input mode, cursor, swapchain and local overlays. The filter runs when the actual video rectangle is larger than the decoded SDR image, neither axis is reduced, and the texture size is within the GPU limit. It keeps direct bilinear chroma reconstruction and uses the Lanczos filter supplied by libplacebo with anti-ringing strength 0.5. [Pinned Moonlight Qt source](https://github.com/moonlight-stream/moonlight-qt/tree/990229fbb8bd31348adb773c1a3f0a624145cb1d)

Set `MOONLIGHT_VN_LANCZOS=1` in the process environment to enable the experiment. The new filter only runs inside the Vulkan renderer. Its log reports when the filter has first rendered a frame and when renderer errors disable it. HDR, downscaling, 1:1, and non-Vulkan runtimes keep the default filtering. The experiment changes no global setting.

## Build from the pinned checkout

Use a separate Moonlight checkout beneath the workspace, include the pinned submodules, and apply the patch from that checkout. Git may require an exact, per-command `-c safe.directory=<path>` argument for an exFAT drive.

```powershell
git apply --check 'E:\VN-Upscaler\tools\receiver_moonlight\moonlight-990229f-vn-lanczos.patch'
git apply 'E:\VN-Upscaler\tools\receiver_moonlight\moonlight-990229f-vn-lanczos.patch'
```

The Windows x64 build here used Visual Studio 2026, the Qt 6.11.1 MSVC SDK and the upstream Moonlight v22 Windows-x64 dependency archive. Extract the upstream dependency archive under the clone's `libs/windows`. In a VS x64 developer shell, put the E-drive Qt `bin` on the process PATH and run `qmake <checkout>\moonlight-qt.pro` followed by `nmake release` from a separate E-drive build directory. Qt Jom is also supported. The isolated source and build are under `E:\VN-Upscaler\work\moonlight-pinned` and `E:\VN-Upscaler\work\moonlight-receiver-build`. The generated executable is a raw build requiring the matching runtime DLLs. [Moonlight Qt build requirements](https://github.com/moonlight-stream/moonlight-qt/blob/990229fbb8bd31348adb773c1a3f0a624145cb1d/README.md#building) · [Moonlight v22 dependencies](https://github.com/moonlight-stream/moonlight-qt-deps/releases/tag/v22) · [Qt 6.11.1 Windows MSVC SDK](https://download.qt.io/online/qtsdkrepository/windows_x86/desktop/qt6_6111/qt6_6111_msvc2022_64/)

## Verified locally

- Forward application to a clean snapshot, reverse check, and a full Windows x64 Release compile and link. The patch, executable checksums and link evidence are in `E:\VN-Upscaler\work\moonlight-receiver-build\build-evidence.json` and `build.log`. The patched Moonlight executable has not been launched.
- The standalone GPU program uses the patch's actual parameter-selection header and libplacebo API 387 from the same archive. It rendered a synthetic 640×480 limited-range 4:2:0 BT.709 frame inside the 960×720 video rectangle on a 1200×720 offscreen target. Compared with stock filtering, 690,244 video pixels changed while 1,280 local overlay pixels and 172,160 pillarbox pixels stayed byte-identical. It also asserted opt-out, HDR source and target, unchanged dimensions, mixed down/up scaling and the maximum GPU texture-size checks. [libplacebo renderer](https://libplacebo.org/renderer/)

```powershell
MSBuild .\tools\receiver_moonlight\PlaceboCheck.vcxproj /t:Build /p:Configuration=Release /p:Platform=x64
$env:PATH = 'E:\VN-Upscaler\work\moonlight-pinned\libs\windows\lib\x64;' + $env:PATH
& 'E:\VN-Upscaler\artifacts\moonlight-receiver-check\PlaceboCheck.exe'
```

Run the last block in a temporary developer shell. For a different checkout, pass `/p:MoonlightDir=<path>` to the build and use that checkout's dependency path. The GPU program opens an offscreen Vulkan device and uses no display window or network connection. Actual Moonlight hardware decode selection, frame pacing, remote input and picture quality with compressed game assets remain to be measured in an isolated client/host session.

## Optional settings patch

Apply `moonlight-990229f-vn-settings.patch` after the renderer patch. In **Advanced Settings**, **Upscale SDR video with Lanczos (Experimental)** enables it for the next stream. The option starts off, persists through `receiverlanczos` in Moonlight's normal settings backing store, and is visible in builds that include the Vulkan renderer. The renderer's runtime format and device gates still apply. The environment opt-in can enable the filter independently for controlled runs.

The stacked sources at `E:\VN-Upscaler\work\moonlight-settings-source` build and link as Windows x64 Release. The environment-only build and the settings build have separate directories and checksums. The settings evidence is at `E:\VN-Upscaler\work\moonlight-settings-build\build-evidence.json`.

The settings check loads the actual `SettingsView.qml` and uses the actual `StreamingPreferences` implementation. It runs offscreen with inert display, discovery and controller service stubs. It verifies Tab reachability, accessible checkbox role, name and description, Space toggles, and a fresh E-drive INI profile's default and round trip. It leaves the normal Moonlight executable unlaunched. [Moonlight portable settings location](https://github.com/moonlight-stream/moonlight-qt/blob/990229fbb8bd31348adb773c1a3f0a624145cb1d/app/main.cpp#L446-L465)

From a separate E-drive build directory in a VS x64 Qt 6.11.1 developer shell:

```powershell
qmake 'E:\VN-Upscaler\tools\receiver_moonlight\SettingsCheck.pro' 'MOONLIGHT_SOURCE=E:/VN-Upscaler/work/moonlight-settings-source'
nmake release
& .\release\SettingsCheck.exe E:/VN-Upscaler/work/moonlight-settings-source E:/VN-Upscaler/work/moonlight-settings-check
```

The real app's update and compatibility requests run separately from local preferences. [Loopback transport and capture research](LOOPBACK.md)

## Absolute mouse viewport boundary

The original Moonlight Qt mouse handler accepts the first pixel of a right or bottom bar because its hit test includes both endpoints. Its absolute motion sends the viewport width or height for that pixel. The existing wire serializer uses the reference dimensions minus one. The separate `moonlight-990229f-viewport-boundary.patch` uses the same visible video rectangle with an exclusive right and bottom and clamps motion to the last visible pixel. The patch does not change mouse mode, render selection, the Lanczos setting, release outside the viewport or the protocol. It can be applied directly to the pinned upstream or after the two receiver patches. [Original mouse hit test](https://github.com/moonlight-stream/moonlight-qt/blob/990229fbb8bd31348adb773c1a3f0a624145cb1d/app/streaming/input/mouse.cpp#L262-L282) · [Absolute mouse packet reference](https://github.com/moonlight-stream/moonlight-common-c/blob/ff760406382ab819c1d371e954ac6a3de4f9984a/src/InputStream.c#L863-L875)

Run `InputGeometryCheck.pro` with the unmodified and patched source. The test compiles the exact mouse and viewport helpers, uses official SDL in dummy video mode, and inspects the arguments that would be sent to the network library. It models same-aspect logical and drawable coordinates at 100%, 150%, and 200%. Use a separate build directory for each source and mode. In the optional `simulated_mouse_buttons` config only the SDL button-state query is replaced to exercise held-button drag, release and hover transitions.

```powershell
qmake 'E:\VN-Upscaler\tools\receiver_moonlight\InputGeometryCheck.pro' 'MOONLIGHT_SOURCE=E:/VN-Upscaler/work/moonlight-pinned'
nmake release
$env:PATH = 'E:\VN-Upscaler\work\moonlight-pinned\libs\windows\lib\x64;' + $env:PATH
& .\release\InputGeometryCheck.exe E:/VN-Upscaler/work/moonlight-input-check
```

For the patched build, use `MOONLIGHT_SOURCE=E:/VN-Upscaler/work/moonlight-boundary-source MOONLIGHT_DEPS=E:/VN-Upscaler/work/moonlight-pinned` as separate qmake arguments and pass `--half-open` to the executable. Add `CONFIG+=simulated_mouse_buttons` in both source builds to include the held-button checks.

Across five aspect and DPI cases, both sources correctly delivered 45 interior positions and presses and rejected 10 presses farther into the bars. The new patch reduced first-trailing-pixel presses and out-of-range motion arguments from five each to zero. Both sources passed five hover leave sequences and five held-button drag and release sequences. The largest simulated drawable under/over-projection was 1.751 pixels with either source. Both sources retain a separate possible mismatch when the decoded frame changes aspect without renegotiation, because the receiver input handler caches the negotiated dimensions while the Vulkan renderer fits the current decoded frame. Actual OS high-DPI events and remote transport were outside this probe.

## Windows hardware decode selection

Apply `moonlight-990229f-vn-windows-decode-order.patch` after the Lanczos and settings patches. It ensures that default SDR hardware negotiation tries Vulkan Video when the opt-in is active. The initial renderer patch reached a helper used for custom and otherwise nonstandard decoders. The additional patch covers regular H.264, HEVC and AV1 hardware negotiation, with failed Vulkan attempts unable to exclude a decoder from the original D3D11VA and other fallback tiers. HDR and software-only choices keep the original discovery order.

The four-patch Windows x64 Release build linked in `E:\VN-Upscaler\work\moonlight-selection-build`. Its separate decode probe uses Windows Media Foundation to extract the compressed H.264 samples in the test recording and Moonlight's pinned FFmpeg libraries to decode them. Eight 1280×800 frames decoded in each of software, Vulkan Video and D3D11VA. Both hardware outputs had the expected hardware pixel format and a frame context. The probe opened a local file and did not exercise Moonlight's normal session selection or transport. [Windows MPEG-4 source](https://learn.microsoft.com/en-us/windows/win32/medfound/mpeg-4-file-source)

```powershell
MSBuild .\tools\receiver_moonlight\HardwareDecodeCheck.vcxproj /t:Build /p:Configuration=Release /p:Platform=x64
$env:PATH = 'E:\VN-Upscaler\work\moonlight-pinned\libs\windows\lib\x64;' + $env:PATH
& 'E:\VN-Upscaler\artifacts\moonlight-receiver-check\HardwareDecodeCheck.exe' 'E:\VN-Upscaler\work\stream-check-20261201-105516-59432\fixture-obs.mp4'
```

## Decoded aspect handoff

Apply `moonlight-990229f-live-mouse-aspect.patch` last. The complete tested order is Lanczos renderer, optional settings, viewport boundary, Windows decode order, and decoded aspect handoff. Each preceding checkpoint remains available.

Pacer may call the Vulkan renderer from its render worker. After successfully submitting a video frame, the renderer publishes the decoded crop dimensions as one atomic pair owned by the session. The SDL event thread consumes that pair and computes the viewport with Moonlight's existing logical-window helper. The renderer wakes the SDL thread when the dimensions change. Input also reads the current pair before processing events. The session clears the pair after shutting down the old decoder during replacement. The client uses its configured size until the replacement renderer publishes a successful frame. Other renderers, touch and relative mouse paths keep the existing behavior. [Pacer render thread](https://github.com/moonlight-stream/moonlight-qt/blob/990229fbb8bd31348adb773c1a3f0a624145cb1d/app/streaming/video/ffmpeg-renderers/pacer/pacer.cpp#L358-L388)

A forwarded absolute mouse press holds the previous geometry until all forwarded buttons release. Releases outside the viewport continue through the original path. After the final release, the latest crop is used immediately and existing pointer clipping is refreshed if enabled. Focus or capture loss clears the local latch without sending additional input. The logical aspect still comes from the shared upstream helper, so differences in logical and drawable rounding remain.

The A/B used the actual pinned input implementations and submitted the new dimensions from a test worker. Before the change, the configured 16:9 viewport accepted a point in the new 4:3 pillarbox. After the handoff, that point and the new right bar were rejected. The test also covered a later square crop, decoder-reset fallback, two simultaneous held buttons, and overlays sized at simulated 100%, 150%, and 200%. The exact-source and controlled button-state modes both passed. The five-patch Windows x64 Release executable linked in `E:\VN-Upscaler\work\moonlight-aspect-build`, with provenance and A/B results in `build-evidence.json`. Live streamed format changes and OS event delivery across monitors remain unverified.

Run the existing `InputGeometryCheck.pro` instructions with `MOONLIGHT_SOURCE=E:/VN-Upscaler/work/moonlight-aspect-source`, `MOONLIGHT_DEPS=E:/VN-Upscaler/work/moonlight-pinned` and `CONFIG+=dynamic_mouse_viewport` in a new build directory. Use `--half-open` when executing the probe, and add `CONFIG+=simulated_mouse_buttons` to cover the held-button state automatically. A baseline can be built from `moonlight-selection-source` without the dynamic config.

## Portable candidate

The five-patch build was staged with app-local Qt, SDL, FFmpeg, libplacebo and Visual C++ runtime files under `E:\VN-Upscaler\artifacts\moonlight-qt-vn-portable-x64`. The matching `Moonlight-Qt-VN-Receiver-6.2.0-lab-x64.zip` includes a SHA-256 manifest, the upstream source archives and patches, vendor notices and dependency receipts. The static validator reads executable import tables without starting the candidate. [Portable package notes](PORTABLE.md)

```powershell
python -B .\tools\receiver_moonlight\verify_portable.py 'E:\VN-Upscaler\artifacts\moonlight-qt-vn-portable-x64' --check-manifest
```
