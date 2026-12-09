# HDR 桌面上的视觉小说 SDR 输入

Magpie v0.13.0 固定在 `1a6f6c60cbd448b0e303e704f1225f0a4f3254ce`。其 WGC 路径以 `CreateForWindow` 捕获窗口，帧池和裁剪后的输入纹理都使用 BGRA8 UNORM，并在取到最新帧后执行同格式复制。VN-Upscaler 默认为这条 BGRA8 路径。显式传入 `--scrgb-white` 时，应用改用 FP16 帧池，将裁剪后的 scRGB 输入映射到 8 位 SDR 后再执行超分。微软建议在 HDR 捕获时使用 FP16 帧池和中间纹理，以保留 8 位输出无法表示的颜色与高光。 [固定 Magpie 源码](https://github.com/Blinue/Magpie/blob/1a6f6c60cbd448b0e303e704f1225f0a4f3254ce/src/Magpie.Core/GraphicsCaptureFrameSource.cpp) · [Microsoft WGC 文档](https://learn.microsoft.com/en-us/windows/apps/develop/media-authoring-processing/screen-capture)

## 转换策略

`src/Magpie.Core/shaders/VnScRgbToSdrCS.hlsl` 接收已知为线性 scRGB 的 `R16G16B16A16_FLOAT` 纹理。scRGB 与 sRGB 共享 D65 白点和 BT.709 原色，HDR 合成时中性 scRGB 1.0 对应 80 nits。着色器用显式提供的参考白 `80 / sourceWhiteNits` 归一化，遇到负通道时朝等相对亮度的中性色压缩到正范围，然后按标准 sRGB 传递曲线编码到 `R8G8B8A8_UNORM`。RGB 字节已编码为 sRGB。离屏 Alpha 数值直通，预览 PNG 带 sRGB ICC 配置。显式运行路径服务于不透明源，带 `WS_EX_LAYERED` 的窗口会拒绝该模式。 [Windows Advanced Color](https://learn.microsoft.com/en-us/windows/win32/direct3darticles/high-dynamic-range) · [DXGI 色彩空间定义](https://learn.microsoft.com/en-us/windows/win32/api/dxgicommon/ne-dxgicommon-dxgi_color_space_type) · [sRGB 传递曲线](https://www.w3.org/TR/css-color-4/#color-conversion-code)

- `clip` 保留 SDR 码值，包括黑色 0 和参考白 255。高于参考白的中性样本都落在 255。参考白若已映射到 255，单调转换的 8 位输出也就没有额外高光空间。
- `shoulder` 将归一化线性峰值超出 0.75 的颜色按共同倍率平滑卷降。曲线在拐点连续且斜率为 1，黑色和 0.75 以下颜色维持原值，参考白映射到 240，给更亮的高光保留码值。该策略需要显式选择，适合包容有真实高光的来源。

原型的亮度锚定和高光曲线是固定的，因此同一像素输入及设置始终产生相同结果。接入现有局部调度时，参考白、曲线、设备或采集格式变更都应重置缓存并重绘整帧。上采样模型继续读取已编码的 SDR 纹理，避免 SRGB 视图额外做一次逆传递函数。当前流和截图接口仍使用正常 SDR 含义，HDR 输出需要另外验证编码、元数据和接收端。 [Microsoft 白色映射说明](https://learn.microsoft.com/en-us/windows/win32/direct2d/white-level-adjustment-effect)

## 显示器状态和源内容

`HdrD3D11 --displays` 只读 `QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS)`。它通过源 GDI 设备名关联活动显示路径，读取目标 `GET_ADVANCED_COLOR_INFO_2` 的 SDR、WCG 或 HDR 活动模式，并读取 `GET_SDR_WHITE_LEVEL`。后者单位是 80 nits 的千分比。较早或受限的系统可以回退到 `IDXGIOutput6::GetDesc1` 判断当前是否报告 PQ/BT.2020。DXGI 的 P709 状态可能是常规 SDR 或 WCG。镜像输出、远程会话、显示模式切换和拔插应允许显示状态未知。显示查询需在拓扑或设置变化后刷新。 [QueryDisplayConfig](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-querydisplayconfig) · [SDR 白位](https://learn.microsoft.com/en-us/windows/win32/api/wingdi/ns-wingdi-displayconfig_sdr_white_level) · [GetDesc1](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_6/nf-dxgi1_6-idxgioutput6-getdesc1)

对于窗口，`MonitorFromWindow` 只返回最大交集的显示器。已知某个显示器处于 HDR 模式可作为选择 FP16 帧池的依据。它无法决定窗口画面的亮度意图。WGC 帧和捕获项的公开属性没有源传递函数、源参考白或内容类型。FP16 也是由捕获端选择的容器。即使读取完整像素，HDR 内容在 203 nits 的灰色和放大到 203 nits 的 SDR 白也可产生完全相同的 scRGB 样本。基于像素峰值或显示器模式的 HDR/SDR 内容自动判定因此只会是启发式。OBS 用显示器模式选择收帧格式，随后按配置的 OBS 场景白位缩放和色调映射，正好体现了捕获格式与输出策略的区别。 [窗口与显示器的交集规则](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-monitorfromwindow) · [WGC 帧属性](https://learn.microsoft.com/en-us/uwp/api/windows.graphics.capture.direct3d11captureframe) · [WGC 捕获项属性](https://learn.microsoft.com/en-us/uwp/api/windows.graphics.capture.graphicscaptureitem) · [OBS WGC 源码](https://github.com/obsproject/obs-studio/blob/master/libobs-winrt/winrt-capture.cpp)

当前设备的只读结果显示活动模式为 SDR，配置白位 80 nits，DXGI 报告每色 10 位和 1107.18 nits 的显示器峰值。峰值与位深是显示能力信息。实际启用 HDR 的桌面仍需验证已知 SDR 窗口、原生 scRGB 窗口、混合内容、不同白位以及跨屏。窗口捕获是否保留 DWM 对 SDR 白位的加亮需要实测。

在这台 SDR 桌面上，另用一个原创的 D3D11 FP16 flip-model 窗口提交 18 组已知 scRGB 色块。WGC 的 FP16 路径保留了 2.5375 和 5.0 对应的高光，也保留负通道。普通 BGRA8 把 1.0、2.5375 和 5.0 三档灰全部记录成 255。实际后台应用以 80 nits 为白位启用高光压缩后，三档读数依次为 240、252、253。改用 203 nits 后依次为 168、240、250。普通路径及三种映射共 288 个 RGBA 通道与各自的参考完全一致。程序拒绝了与 GDI 混用的参数，透明窗口挂接以退出码 6 结束。数据分别在 `work/hdr-window-probe/capture-a/result.json` 和 `work/live-scrgb-malgi15i/result.json`。

`tools/StreamProbe/wgc_color_probe.py` 在活动 SDR 桌面上，用两次 BGRA8 捕获夹住一帧 FP16 捕获。两次 BGRA8 的 256 个采样均一致。按 80 nits 重新编码时，普通不透明窗口的 768 个 RGB 通道有 765 个精确一致，余下 3 个通道的最大差异为 15。改用 203 nits 后最大差异为 85。逐像素透明窗口的 172 个不透明采样全部精确一致，其余 76 个采样的 RGB 最大差异为 44。在线性空间去预乘、重新编码后按 Alpha 复乘，可将这部分最大差异降至 29，仍只有 3 个通道误差在 1 码值内。透明内容的 BGRA8 与 FP16 捕获结果需要进一步核对。聚合数据分别位于 `work/wgc-colors-bzn31tt8` 和 `work/wgc-colors-hifkht0g`。

## 离屏结果

| 适配器 | 检查项 | GPU 与浮点参考不同的码值 |
| --- | ---: | ---: |
| Microsoft WARP `1414:008C` | 10 | 0 |
| Intel `8086:7D51` | 10 | 0 |
| NVIDIA `10DE:2D18` | 10 | 0 |

已知的 80、203 和 400 nits SDR 渐变、RGB 色块和透明度码值均逐字节往返。原始 800×600 视觉小说素材也逐字节恢复。把 203 nits 参考白误按 80 nits 解读，会把测试灰阶码值 118 提高到 181。高光曲线把参考白映射到 240，接着输出 243、245、248、250、253、254、255 等亮度层级。初版由 typed UAV 自行量化时，NVIDIA 将 0.5 Alpha 存成 127，Intel 和 WARP 得到 128。最终着色器在写入前按最近偶数显式量化到码值中心，三个适配器的原始 RGBA 文件哈希一致。 [HLSL `round` 语义](https://learn.microsoft.com/en-us/windows/win32/direct3dhlsl/dx-graphics-hlsl-round)

最终数据与带 sRGB ICC 配置的四列预览保存在 `work/hdr_probe/rounded-v2/`。显示查询独立保存在 `work/hdr_probe/display-readonly.txt`。

## 复现

从 Windows SDK 10.0.26100 的 x64 Developer PowerShell 运行以下命令。Python 依赖 NumPy 和支持 ImageCms 的 Pillow。所有中间数据和预览写入工作目录。

```powershell
New-Item -ItemType Directory -Path work/hdr_probe -Force
Push-Location work/hdr_probe
cl.exe /nologo /std:c++20 /utf-8 /EHsc /O2 /W4 /WX /DWIN32_LEAN_AND_MEAN /DNOMINMAX ../../tools/hdr_probe/HdrD3D11.cpp /Fe:HdrD3D11.exe /link d3d11.lib d3dcompiler.lib dxgi.lib user32.lib
Pop-Location
python -B tools/hdr_probe/verify_scrgb.py --runner work/hdr_probe/HdrD3D11.exe --adapter warp --work work/hdr_probe/warp --fixture work/visual_bench/dataset-v3/source/adv43_complete.png
work/hdr_probe/HdrD3D11.exe --displays
```

可将 `--adapter` 设为 `0x8086`、`0x10de` 或 `default`。结果 `summary.json` 记录实际 DXGI 设备、每项误差及原始 RGBA SHA-256。`--fixture` 可选，用来生成带原始素材、错误参考白和合成高光的对照 PNG。
