# Streaming input probes

The probes exercise the Windows input and capture paths with the original fixture in this project. Each pass records the selected scaler and fixture binaries, the output and source rectangles, and the observed events. The pointer replay targets only the verified scaler HWND and never moves the system pointer.

## Build

Run the following in a Visual Studio 2026 developer shell from `E:\VN-Upscaler`.

```powershell
MSBuild .\tools\InputTests\InputTests.vcxproj /t:Build /p:Configuration=Release /p:Platform=x64
MSBuild .\tools\StreamProbe\OutputCapture.vcxproj /t:Build /p:Configuration=Release /p:Platform=x64
& 'E:\VN-Upscaler\artifacts\input-tests\InputTests.exe'
```

The standalone input test checks geometry, child windows, button state, wheel payload, and receiver DPI virtualization. It also exercises a receiver-like window with 16:9 video inside its 4:3 client area, independent of the scaler's output bars.

## Original fixture replay

Once the scaler and fixture projects are built, run one replay at a time in the interactive test desktop.

```powershell
python -B .\tools\StreamProbe\run_fixture.py --scaler 'E:\VN-Upscaler\artifacts\native-x64\VnUpscaler.exe' --capture gdi --require-bars
```

The runner starts the project fixture and scaler, waits for the first frame, and then sends mouse messages to the verified preview. Source clicks, release events, and vertical wheel events are validated against the fixture log, as are nine physical hit-test positions, non-delivery from letterbox bars, and the observed physical cursor. A separate WGC session samples the scaled output and reports color counts without saving a screenshot. Run output is written to a fresh directory under `E:\VN-Upscaler\work`.

Use `--capture wgc` to cover Windows Graphics Capture of the source, `--legacy-dpi` for a DPI-unaware fixture, and `--renderer d3d9` or `--renderer d3d11` for additional source surfaces. `--fixture` permits the project's Win32 or x64 fixture build. Use `--windowed --fixture-position 1040 580` on the development monitor to keep the original and enlarged windows centered. The coordinates are the fixture's own desktop units. Omit `--require-bars` if the renderer has no outer letterbox bars.

For a targeted retest of an already-visible fixture, `stream_probe.py` accepts the exact executable paths and fixture JSONL file. Omit `--replay` for discovery and read-only hit testing. Only use `--route-only` to measure synthetic message routing in a case where the physical hit points are covered. The result then records incomplete hit testing separately.

The recorded checks cover ordinary window messages, a capture-only WGC receiver, and an emulated receiver viewport. Runtime SDL or proprietary streamer behavior requires separate controlled tests. The source-level research and isolated-network constraints are in [the development research note](../../work/streaming-research.md).

## Scoped wheel and dialogue-region picker probes

`--os-wheel` runs one extra OS wheel event at the verified preview while the fixture holds foreground. It verifies delivery and duplicate count, and restores the cursor only if it still occupies the test position. Run it in an available test desktop. The ordinary replay sends only directed window messages.

`--poll-cursor` uses the synthetic fixture variant that chooses its control using the system pointer. It expects correct message coordinates and a different action when the system pointer and mapped coordinates diverge. `--picker` opens the project's dialogue snapshot, delivers a selection and Enter only to the verified picker, and checks the session coordinates.

## Local OBS recording and offline receiver compositing

The recorder loads the Windows x64 OBS Studio 33.0.3 portable libraries from an extracted E-drive directory. It uses WGC window capture, H.264/AAC encoders and local file output. The recorder selects the verified fullscreen scaler and writes the clip beside the fixture, capture and pointer logs. [Official OBS Studio 33.0.3 release](https://github.com/obsproject/obs-studio/releases/tag/33.0.3)

```powershell
python -B .\tools\StreamProbe\run_fixture.py --scaler 'E:\VN-Upscaler\artifacts\native-preview-x64\VnUpscaler.exe' --capture wgc --require-bars --obs-runtime 'E:\VN-Upscaler\work\obs-portable-33.0.3\runtime'
MSBuild .\tools\StreamProbe\MediaCheck.vcxproj /t:Build /p:Configuration=Release /p:Platform=x64
$movie = 'E:\VN-Upscaler\work\stream-check-20261201-105516-59432\fixture-obs.mp4'
& 'E:\VN-Upscaler\artifacts\stream-probe\MediaCheck.exe' $movie
& 'E:\VN-Upscaler\artifacts\stream-probe\MediaCheck.exe' $movie --receiver 'E:\VN-Upscaler\src\Effects\Lanczos.hlsl'
```

Use the clip path reported by the recording run. The first mode checks decoded frames for colored fixture content and the original 4:3 sidebars. The second mode decodes a frame and runs the existing Magpie Lanczos HLSL on a D3D11 output offscreen. It compares with bilinear filtering and checks that a mock receiver overlay and the new receiver letterbox remain bit-identical. The harness uploads an RGB32 frame after CPU decode. A Moonlight integration would consume its native decoder textures and player UI. Both modes use a local file.

## Windows 图形捕获变化矩形

`WgcDirtyProbe.vcxproj` 可独立生成 `WgcDirtyProbe.exe`。该工具创建自己的 384×256 GDI 窗口，关闭捕获光标，使用 Windows 11 的 `ReportOnly` 模式。它将实际采集的每个 RGB 像素与前一帧比较，然后核对 Windows 报告的变化矩形。 [Windows 捕获示例](https://github.com/robmikh/Win32CaptureSample/blob/v1.5.0/Win32CaptureSample/SimpleCapture.cpp)

当前主机的四次逐个修改中，Windows 报告的矩形涵盖了所有实际变化。首次矩形覆盖全画面，后三次覆盖 1,755、2,337 和 3,127 像素。在一次读取四个排队帧的场景，最新画面相对前一个处理帧有 7,716 个变化像素。只看最新帧的报告会漏掉 4,809 个，合并当次取到的四个报告才完整。数据在 `work/wgc-dirty-probe/baseline-1/result.json`。

实时版本在队列中取最新的完整帧。CuNNy 的精确局部刷新继续以像素比较确定哪些区域要更新，因为先前中间帧可能已经丢失。此项试验保留为捕获诊断。

## 持续取帧和 GPU 完成时间

`isolated_motion_probe.py --size 1920x1080` 使用已注册的 WinUI 播放器放大原创游戏，分别观测翻页与 60 Hz 动画。两个 WGC 会话同时读取游戏和放大窗口中同一块颜色标记，按标记编号匹配系统合成时间。结果给出游戏实际绘制、原窗口可见、放大窗口可见的帧数和延迟分布。每帧只回读一个像素。测量终点是窗口合成，显示器扫描与串流传输时间另计。

用 `capture_latency_probe.py` 启动独立原创窗口和后台渲染器。`SharedTextureCheck.exe --drain-manifest` 在同一显卡上持续读取共享纹理。渲染器从源帧离开 WGC 队列计到 D3D11 围栏完成，记录同一台机器的 QPC。直方图的前八个桶上界分别为 2,500、5,000、8,333、16,667、25,000、33,333、50,000 和 100,000 微秒，末桶记录更长的样本。统计只纳入到达围栏的常规帧。 [Windows 捕获时间戳](https://learn.microsoft.com/en-us/uwp/api/windows.graphics.capture.direct3d11captureframe.systemrelativetime?view=winrt-26100) · [QPC](https://learn.microsoft.com/en-us/windows/win32/sysinfo/acquiring-high-resolution-time-stamps)

在 Windows 26300 的一次 Lanczos 试验中，87 个 WGC 合成时间戳晚于本机 GPU 完成读数，最大差 10.94 ms。同轮用实际取帧时间记录了 88 个有效样本，首次 269.03 ms，剩余 87 个都在 16.67 ms 内。读端实际收到 87 个共享帧。实验保留两个时间口径的原始分布。读数位于 `work/capture-latency-icr05k0i/result.json`。

同一 800×600 原创动画、1440×1080 共享输出和 30 Hz 效果上限下，执行 CuNNy、混合、混合、CuNNy 四轮。接收端分别取得 147、147、140 和 144 帧。从带首帧的均值扣除首次结果后，CuNNy 两轮的取帧到围栏均值约为 12.0 和 10.5 ms，混合为 6.0 和 5.9 ms。每轮首次耗时 146–241 ms，主要面向启动与驱动预热分析。该试验的目标是后台实时处理，后续编码和播放没有计入。原始数据位于 `work/capture-latency-h7sivxwj/result.json`。
