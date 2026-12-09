# VN Moonlight receiver for Windows x64

Run `Start-VN-Moonlight.cmd` to put the portable Moonlight profile beside the executable. Under **Advanced Settings**, **SDR video upscaling (experimental)** offers **Standard**, **Lanczos** and **ArtCNN**. Standard is the initial setting. The ordinary Moonlight discovery, update and compatibility behavior is retained.

ArtCNN C4F16 doubles decoded SDR YUV luma in the Vulkan renderer when both scale ratios exceed 1.3, the decoded texture is at most 921,600 pixels, and the GPU can allocate the doubled image. The receiver uses Lanczos when ArtCNN is unavailable or ineligible and uses its standard scaler if Lanczos cannot run. HDR and other renderers use their usual paths. The adjustment operates within the stream viewport. The mouse still uses the fitted video rectangle, with black bars and the first trailing pixel excluded from clicks.

The Windows loopback variant verified encrypted pairing and an actual Sunshine H.264 stream. A disposable Qt INI selected ArtCNN without scaler environment overrides. The test observed four decoded fixture states, detected the Vulkan ArtCNN marker and retained the foreground window and physical pointer location. The portable executable has a separate build and runtime import check. Multi-device physical mouse and LAN behavior remain unverified for this bundle.

## Build and source

Moonlight Qt is pinned to `990229fbb8bd31348adb773c1a3f0a624145cb1d`. The packaged archives and receipts are under `provenance` and dependency notices are under `licenses`. Reconstruct the pinned source using `source-archives.json` and apply these patches in order.

1. `moonlight-990229f-vn-lanczos.patch`
2. `moonlight-990229f-vn-settings.patch`
3. `moonlight-990229f-viewport-boundary.patch`
4. `moonlight-990229f-vn-windows-decode-order.patch`
5. `moonlight-990229f-live-mouse-aspect.patch`
6. `moonlight-990229f-vn-artcnn.patch`
7. `moonlight-990229f-vn-artcnn-settings.patch`

Copy `provenance/ArtCNN/ArtCNN_C4F16.glsl` to `app/res/ArtCNN_C4F16.glsl` and `provenance/ArtCNN/VnArtCnnHook.h` to `app/streaming/video/ffmpeg-renderers/vnartcnn.h`. Use `lrelease` on `app/languages/qml_zh_CN.ts` to update the adjoining QM, then build Release with Qt 6.11.1 Windows x64, MSVC x64 and Moonlight's pinned v22 runtime libraries. Run `provenance/verify_portable.py <directory> --check-manifest` on Windows to recheck the staged runtime and hashes.

[Moonlight Qt upstream](https://github.com/moonlight-stream/moonlight-qt/tree/990229fbb8bd31348adb773c1a3f0a624145cb1d) · [Official v22 dependencies](https://github.com/moonlight-stream/moonlight-qt-deps/releases/tag/v22) · [ArtCNN upstream](https://github.com/Artoriuz/ArtCNN/tree/0837e53)
