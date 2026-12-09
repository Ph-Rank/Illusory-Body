# OBS D3D11 NVENC on the render adapter

This is a separate Windows x64 experiment for portable OBS 33.0.3. OBS creates a D3D11 device for compositing on the selected render adapter. The upstream D3D11 NVENC module creates its separate device on DXGI index 0. On the test laptop this is an Intel GPU. Even when the compositor is on NVIDIA, the direct encoder session on Intel fails and OBS reroutes to NVENC CUDA. [Pinned encoder-device selection](https://github.com/obsproject/obs-studio/blob/f2aa9ce69caa7239ef26660b5889de4f53d9880e/plugins/obs-nvenc/nvenc-d3d11.c)

The patch asks libobs for its current D3D11 interface under the graphics context, uses `IDXGIDevice::GetAdapter` to obtain an owned adapter reference and creates the encoder's device on that adapter. The normal CUDA fallback remains available through OBS. GPU input still includes D3D11 texture copies. The lab instrumentation records the matching adapter and number of actual textures that reached the D3D11 input path. [OBS graphics interface](https://github.com/obsproject/obs-studio/blob/f2aa9ce69caa7239ef26660b5889de4f53d9880e/libobs/graphics/graphics.h) [Microsoft adapter ownership](https://learn.microsoft.com/en-us/windows/win32/api/dxgi/nf-dxgi-idxgidevice-getadapter)

The original scaler captured an owned background GDI fixture using Windows Graphics Capture. It shared 1440×1080 with the local OBS process, which composited and encoded at 1280×960 and 15 fps. The three files used exactly the same patched module, with SHA-256 `f62c849a4809bd270ed8bab74d99982cd018ab3ac2366b4e4ced697dfab7d539`.

| Codec | D3D11 textures | Independently decoded frames | Local recording report |
| --- | ---: | ---: | --- |
| H.264 | 53 | 50 | [Result](../../work/detached-encode-nvenc-h264-texture-klwn4ctj/result.json) |
| H.265 | 53 | 50 | [Result](../../work/detached-encode-nvenc-h265-texture-vb14hdx5/result.json) |
| AV1 | 52 | 49 | [Result](../../work/detached-encode-nvenc-av1-texture-4oea_ewl/result.json) |

Validated hardware was an RTX 5070 Laptop GPU paired with an Intel integrated adapter. The independently decoded frames contained changing original pixels and presentation timestamps were strictly increasing. This established local GPU-path compatibility. Stream latency, sustained encoder load and other hardware still need dedicated runs.

## Reproduce

Use the pinned OBS commit `f2aa9ce69caa7239ef26660b5889de4f53d9880e`, the exact OBS 33.0.3 portable runtime and the `nv-codec-headers` `n13.0.19.0` commit `e844e5b26f46bb77479f063029595293aa8f812d`. `Build.ps1` copies only tracked files from the exact checkouts. It builds against import libraries generated from the official OBS runtime and records the source and output hashes. [OBS 33.0.3](https://github.com/obsproject/obs-studio/releases/tag/33.0.3) [Pinned NVENC headers](https://github.com/FFmpeg/nv-codec-headers/tree/e844e5b26f46bb77479f063029595293aa8f812d)

```powershell
& .\tools\obs_nvenc_adapter\Build.ps1 -BuildName 'obs-nvenc-match-adapter-repeat'
```

Run the [local recording probe](../obs_shared_source/verify_detached_encode.py) with its usual arguments and `--encoder nvenc-h264-texture --encoder-module E:\VN-Upscaler\artifacts\obs-nvenc-match-adapter-repeat\obs-nvenc.dll`. The setup for the Python-hosted helper is in the [OBS shared-source guide](../obs_shared_source/README.md). Direct Python subprocess output to a file under E and run `Audit.py --module <that DLL> --log <that file> --result <the run’s result.json>` to verify actual device identity, confirmed GPU-route frames and final video SHA.
