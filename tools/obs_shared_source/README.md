# OBS shared texture source lab

This Windows x64 module registers **VN Upscaler Shared Texture (Lab)** with OBS Studio 33.0.3. Its only source setting is the local manifest path emitted by a project scaler started with `--share-texture`. The module uses the project's common manifest reader and VnSharedTextureConsumer. On the OBS graphics thread it copies from the named same-adapter D3D11 resource into an OBS-owned texture without waiting for the keyed mutex. It draws that texture with the documented opaque libobs effect. This preserves the final RGB presentation even if a legacy source writes zero alpha. [OBS public effect API](https://github.com/obsproject/obs-studio/blob/f2aa9ce69caa7239ef26660b5889de4f53d9880e/libobs/obs.h#L819-L827) · [OBS opaque pixel shader](https://github.com/obsproject/obs-studio/blob/f2aa9ce69caa7239ef26660b5889de4f53d9880e/libobs/data/opaque.effect#L26-L29)

The common reader expects a five-line ASCII file ending each line with LF. The scaler owns the source path for its session. Manifest reads share delete access. The source tolerates up to 350 ms of an incomplete or absent manifest while the producer is still alive. A signaled producer process invalidates the old frame independently of the grace interval. The OBS log records `producer exited; cleared last frame` or `manifest no longer available; cleared last frame` after a displayed source goes blank. Manifest v1 also works with older producers. When a producer supports the consumed event, the reader signals it after copying a frame so the producer can retry a newer picture after backpressure.

The transport has one reader per producer. Choose **Add Existing** to reuse one OBS source in more scenes. Two source instances or a second DXGI reader using the same manifest would compete for frames. The producer and OBS must use the same GPU adapter in the same Windows user session. An unmatched adapter yields a blank source and a diagnostic in the OBS log. The producer exports the content image, so add an OBS cursor or overlay separately if wanted.

## Load in a fresh portable OBS instance

1. Extract the official Windows x64 **OBS Studio 33.0.3** ZIP to a fresh directory on `E:`. The verified archive SHA-256 is `18A68C325ADBDA6F6082D5281021A8D1E35A6432842800618E8690B71925C107`. [Official OBS Studio 33.0.3 release](https://github.com/obsproject/obs-studio/releases/tag/33.0.3)
2. Extract the module overlay ZIP directly into that same directory. The portable directory now contains `portable_mode.txt` and `plugins\vn-shared-texture-lab\vn-shared-texture-lab.dll` alongside the official `bin` and `data` directories. The module uses the modern relative Windows plugin layout. [OBS Windows plugin loader](https://github.com/obsproject/obs-studio/blob/f2aa9ce69caa7239ef26660b5889de4f53d9880e/frontend/plugin-manager/PluginModuleLoader_Windows.cpp)
3. Launch the project's scaler on the desired window with `--share-texture <new absolute E:\…\capture.vns path>`. The path must be unused and the parent directory must already exist. The scaler creates the manifest only during an active capture session and deletes it on shutdown.
4. Start the portable OBS instance from its own `bin\64bit` directory with `obs64.exe --portable --disable-updater --disable-missing-files-check`. Use a fresh portable scene collection/profile with **Direct3D 11** as its video renderer. In **Sources**, add **VN Upscaler Shared Texture (Lab)** and set the manifest property to that full local path. For pixel-for-pixel ingest, match the base canvas dimensions to the source texture. OBS can resize for other recording resolutions. The pinned libobs discovery and data paths were exercised through a headless test.

The scaler's `--render-only 1600x1080 --share-texture <manifest>` option keeps the source window and publishes the processed frame without opening a preview. The output canvas determines the available area. An 800×600 source publishes its 1440×1080 aspect-fit image. OBS owns any extra canvas borders and cursor overlays.

`PrepareGui.ps1` stages a fresh local OBS preview lab under `E:\VN-Upscaler\work`. It uses the verified r2 plugin and only the core encoder, FFmpeg and output modules from the pinned archive. The launcher uses the portable profile, bypasses the first-run wizard and updater and clears inherited OBS and Qt plugin paths. The test opens the staged plugin through libobs; the launcher is for a deliberate local GUI check.

## Build and run without installing a plugin

Use the pinned OBS source at `E:\VN-Upscaler\work\obs-33.0.3-source` and the official portable runtime at `E:\VN-Upscaler\work\obs-portable-33.0.3\runtime`. The build verifies the tag commit and exact x64 libobs DLL, generates an import library from the exported SDK calls, and links against the pinned public headers. It stages the module at `E:\VN-Upscaler\artifacts\obs-shared-probe\vn-shared-texture-lab.dll`. [Official OBS Studio 33.0.3 release](https://github.com/obsproject/obs-studio/releases/tag/33.0.3)

```powershell
& .\tools\obs_shared_source\Build.ps1 -BuildName obs-shared-portable-a
& .\tools\obs_shared_source\Build.ps1 -BuildName obs-shared-portable-b
Get-FileHash .\artifacts\obs-shared-portable-a\vn-shared-texture-lab.dll, .\artifacts\obs-shared-portable-b\vn-shared-texture-lab.dll
& .\tools\obs_shared_source\StagePortable.ps1 -BuildName obs-shared-portable-a
```

Each build records the exact inputs and DLL checksums in `build.json`. The overlay includes the build source inputs, provenance, GPLv3 license, and its own file checksum manifest. The official OBS runtime remains a separate download.

```powershell
& .\tools\obs_shared_source\Build.ps1
python -B .\tools\obs_shared_source\verify_shared_source.py --obs-runtime 'E:\VN-Upscaler\work\obs-portable-33.0.3\runtime' --module 'E:\VN-Upscaler\artifacts\obs-shared-probe\vn-shared-texture-lab.dll' --producer 'E:\VN-Upscaler\artifacts\stream-probe\SharedTextureCheck.exe' --work 'E:\VN-Upscaler\work\obs-shared-fixture-retest'
```

Choose a fresh work directory. For the zero-alpha test, use the fixture binary with `--fixture-export-zero-alpha` support and pass `--zero-alpha` to the runner. `--exercise-expiry` truncates a test-owned copy of the manifest while its producer lives, waits for the output to blank, then verifies it can reopen the restored manifest. `--record` writes a local H.264 MP4. On the tested two-adapter machine, `--adapter 1 --expect-no-share` verifies that the wrong GPU leaves output blank. The default loader opens the lab module directly through the verified libobs DLL. With `--portable-layout`, point `--obs-runtime` at the fresh overlaid directory and `--module` at the modern plugin path to check the same libobs loader and relative paths used by the frontend. The probe is headless.

The separate `verify_native_scaler.py` runner starts the exact Windows lab build SHA256 `0681BAF2F5F974F3B802F4394E2CAF6C7C517709E0374B3F4D976F4081CCAC69` and the project's own GDI visual novel fixture, captures the native shared output through headless OBS and closes only those processes. It needs an available local desktop. It only sends the fixture's scoped F2 animation message and does not move the cursor.

```powershell
python -B .\tools\obs_shared_source\verify_native_scaler.py --obs-runtime 'E:\VN-Upscaler\work\obs-portable-33.0.3\runtime' --module 'E:\VN-Upscaler\artifacts\obs-shared-probe\vn-shared-texture-lab.dll' --scaler 'E:\VN-Upscaler\artifacts\native-shared-output-x64\VnUpscaler.exe' --fixture 'E:\VN-Upscaler\work\fixtures\bin\VnEngineFixture.exe' --work 'E:\VN-Upscaler\work\obs-native-scaler-retest'
```

The same runner accepts `--detached` with the exact render-only candidate. It checks the HWNDs of the owned scaler process and keeps the OBS capture active while closing the owned fixture. This verifies that the source window alone can drive the output and that OBS clears it after the source closes.

```powershell
python -B .\tools\obs_shared_source\verify_native_scaler.py --detached --obs-runtime 'E:\VN-Upscaler\work\obs-portable-33.0.3\runtime' --module 'E:\VN-Upscaler\artifacts\OBS-VN-Shared-Source-33.0.3-x64-r2\plugins\vn-shared-texture-lab\vn-shared-texture-lab.dll' --scaler 'E:\VN-Upscaler\artifacts\native-render-only-x64\VnUpscaler.exe' --fixture 'E:\VN-Upscaler\work\fixtures\bin\VnEngineFixture.exe' --work 'E:\VN-Upscaler\work\obs-native-detached-retest'
```

## Evidence

| Case | Result | Evidence directory under `E:\VN-Upscaler\work` |
|---|---|---|
| Zero-alpha fixture | 800×600, five distinct RGB patterns at 12 sampled pixels, output alpha 255, no invalid nonblack frames. Output cleared after producer exit. | `obs-shared-zero-alpha-20261201-121220-7425` |
| Same adapter local recording | 51 H.264 frames at 800×600. Independent software, D3D11VA and Vulkan Video decoding each read eight frames. | `obs-shared-mp4-20261201-121140-2937` |
| Different adapter | OBS on NVIDIA, fixture on Intel. D3D11 sharing rejected and all 11 raw frames were blank. | `obs-shared-wrong-adapter-20261201-121521-0304` |

## Detached output and encoder routes

The native scaler exported 1440×1080 on the same NVIDIA DXGI adapter that OBS used for compositing. Portable OBS wrote 1280×960 at 15 fps. Each decoded frame in these clips contained independently verified, changing original fixture pixels. The experiment kept all output local. [Detached recording harness](verify_detached_encode.py)

| Encoder route | Decoded clip | Raw record directory |
| --- | ---: | --- |
| OBS x264 CPU, H.264 | 71 frames in the first exploratory clip, followed by a passing independently run exact-adapter clip | `detached-encode-x264-o4_dxs9w`, `detached-encode-x264-jsvv9nqh` |
| NVENC CUDA, H.264 | 49 frames | `detached-encode-nvenc-h264-ko2gsp3d` |
| NVENC CUDA, H.265 | 49 frames | `detached-encode-nvenc-h265-z00qg9ic` |
| NVENC CUDA, AV1 | 49 frames using `libdav1d` | `detached-encode-nvenc-av1-ybt9edm5` |
| D3D11 NVENC requested, H.264 | Direct session was refused. The OBS module rerouted to NVENC CUDA and the resulting clip decoded. | `detached-encode-nvenc-h264-texture-lsonfnq2` |

OBS 33.0.3's D3D11 NVENC implementation independently requests DXGI adapter index 0. This hybrid machine's index 0 is Intel while OBS and the scaler share the NVIDIA adapter at index 1. This explains the observed refusal and fallback. The public OBS encoder ID still reports the originally registered ID after rerouting. The local CUDA recordings therefore establish working hardware encoding with the scoped shared input. End-to-end zero-copy encoding would require a successful D3D11 encoder handshake. [Pinned D3D11 encoder](https://github.com/obsproject/obs-studio/blob/f2aa9ce69caa7239ef26660b5889de4f53d9880e/plugins/obs-nvenc/nvenc-d3d11.c) [Fallback implementation](https://github.com/obsproject/obs-studio/blob/f2aa9ce69caa7239ef26660b5889de4f53d9880e/plugins/obs-nvenc/nvenc.c) [Encoder ID implementation](https://github.com/obsproject/obs-studio/blob/f2aa9ce69caa7239ef26660b5889de4f53d9880e/libobs/obs-encoder.c)

The isolated same-adapter patch subsequently verified actual D3D11 texture input for H.264, H.265 and AV1. It uses GPU texture copies throughout the input path. [Adapter patch and independent results](../obs_nvenc_adapter/README.md)

The encoder also accepts a manually specified dialogue region in a controlled low-bitrate study. [Dialogue ROI comparison](DIALOGUE-ROI.md)

OBS resolves `obs-nvenc-test.exe` alongside the current process executable. The usual portable OBS front end already has the helper in that location. For Python-only libobs validation, `StageNvencHost.ps1` copies and verifies the helper beside a separate E-drive Python executable. Start that staged copy with `PYTHONHOME` pointing to the original Python libraries and with independently installed PyAV and NumPy on `PYTHONPATH`. [Pinned NVENC helper discovery](https://github.com/obsproject/obs-studio/blob/f2aa9ce69caa7239ef26660b5889de4f53d9880e/plugins/obs-nvenc/nvenc-helpers.c)
| Exact scaler output | OBS sampled three distinct 2400×1800 pictures from the animated original fixture. At least 195 of 196 content samples were colored per frame, sampled output was opaque and the manifest disappeared on shutdown. | `obs-real-scaler-20261201-121429-4807` |
| Render-only scaler output | Four distinct 1440×1080 OBS pictures had 196 of 196 colored samples and were opaque. Both HWND checks found zero preview windows. Closing the fixture emptied the reserved manifest. OBS then rendered nine consecutive black pictures, and scaler exit removed the file. | `obs-native-detached-20261201-b` |
| Background render-only scaler output | The SHA-256 `833a7cdad2fc5429744ace43091693a6e51cc96ce099d4d456ba4baccfc23504` build started WGC on a non-activating 800×600 GDI fixture while another window retained foreground. OBS found the r2 module through the portable plugin layout and received four distinct opaque 1440×1080 pictures at 196 checked pixels. Zero scaler preview windows appeared. OBS cleared after the source closed and scaler exit removed the reserved manifest. | `obs-native-detached-background-20261201-a` |
| GUI lab staging | The fresh runtime and case-specific module list were staged. Headless libobs discovered the plugin through the relative Windows portable path and rendered opaque output from the zero-alpha fixture. | `obs-vn-portable-gui-stage-headless-20261201-a` |

The evidence covers lab ingest and local output. Remote streaming transport and mouse input are separate paths.
