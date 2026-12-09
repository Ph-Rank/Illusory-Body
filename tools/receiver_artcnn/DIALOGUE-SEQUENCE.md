# 串流对白的时序与编码观察

测试序列包含两张原创背景、中日文抗锯齿和点阵字，以及 48 帧真实视频。游戏窗口有 640×480 像素，视频是 15 fps，接收侧输出 960×720。对白先停留，再逐字显示，背景在两张画之间切换。作者图像和逐帧字形掩码保持独立，在接收端检查字形亮度误差、刚出现的字形边缘误差以及静止字形的残余闪动。接收端实际运行 Windows Vulkan/libplacebo 与原版 ArtCNN，测试工具连续复用同一组显卡纹理。

## 全画面历史与变化检测

在 4 个实际 H.264 输入中对照 3 帧中位数。实验分别混合亮度帧或只混合 ArtCNN 相对 Lanczos 的增强量，候选仅修改对白区域。运动门控用解码亮度与前两帧比较，在每点的 3×3 邻域要求变化低于阈值。作者掩码只负责评分。

- 贴合对白区域却不判断画面是否变化时，旧字形会留在后续帧。点阵 CRF 30 的刚出现字形边缘误差从原版 ArtCNN 的 18.37 升到 91.57。抗锯齿组相同阶段从 25.38 升到 75.34。
- 保守的亮度运动门控基本保持新字形误差。点阵 CRF 30 第一段停留的闪动数值从 0.346 降为 0.328，抗锯齿组从 0.487 降为 0.466。低质量编码下多数差异更小。当前原型保留空间 ArtCNN 渲染。
- 把同一输入改为 720×540 输出后，放大比例低于模型门槛。48 帧 ArtCNN 请求与 Lanczos 输出的 SHA-256 完全一致，LUMA 阶段数为 0。960×720 的四组序列均为每帧 8 阶段。

可核对 `E:\VN-Upscaler\work\dialogue-sequence\run-full-history\dialogue-sequence.json` 和四份 `dialogue-preview.png`。渲染比较是离线数据，无端到端时延结论。

## 硬件编码器与相近有效负载

在同一 RTX 5070 Laptop 上用 H.264、HEVC、AV1 的原生 NVENC 入口编码，同用 8 位 BT.709 限幅、4:2:0、P4、低延迟、CBR、24 帧关键帧间隔和禁用 B 帧。基准 H.264 的请求码率为 180、360、700 kbps，其他编码器按整段实际视频包字节数匹配基准。18 个有效结果均落入各自 H.264 基准的 ±3%。代码记录每一轮请求、包大小、编解码器、渲染像素和精确 SHA-256。实际网络传输还有音频、控制、包头与重传开销。 [NVIDIA NVENC SDK](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.0/nvenc-video-encoder-api-prog-guide/index.html)

| 字体与基准码率 | H.264 | HEVC | AV1 |
| --- | ---: | ---: | ---: |
| 抗锯齿，180 kbps | 46.01 | 38.57 | 33.25 |
| 抗锯齿，360 kbps | 33.57 | 30.78 | 27.70 |
| 抗锯齿，700 kbps | 28.28 | 27.67 | 25.85 |
| 点阵，180 kbps | 30.03 | 23.38 | 16.96 |
| 点阵，360 kbps | 19.36 | 18.58 | 14.53 |
| 点阵，700 kbps | 16.10 | 16.21 | 13.96 |

表内是同一接收端 ArtCNN 后的字形亮度平均绝对误差，越低越接近作者图。AV1 在这些条件下恢复了更多字形信息，同时其静止阶段的残余亮度波动高于同条件 H.264。点阵 180 kbps 的该数值分别是 H.264 1.124、HEVC 1.925、AV1 1.966。现代编码器的低码率收益需要同时看细节、稳定度和实际终端解码，对真实局域网或 UU 的选择应继续用对应设备复测。

完整对照在 `E:\VN-Upscaler\work\nvenc-dialogue\budget-v1\codec-dialogue.json`。原生 Sunshine 到 Moonlight 的实际网络协商是另一项测试，已经单独核对了 H.264、HEVC、AV1，通过标准端点和 Windows 解码检查。 [原生串流日志](../sunshine_host_lab/README.md#hevc-and-av1-through-the-native-loopback)

## 给历史混合设亮度限幅

另一个离线脚本复用上述 18 段的实际解码和 ArtCNN 亮度纹理，核对来源 SHA-256 后重算。它把最近三帧中值造成的单像素改变量限制在 1、2 或 4 个 8 位亮度码值，再比较是否同时要求解码内容变化小。仅加限幅时，各组的停留闪动都有下降，但新字形最坏的单帧平均误差上升恰好可达到对应限幅。再加解码亮度运动门控时，18 组样本仍有所下降，未观察到新字形单帧平均误差上升。点阵 HEVC 180 kbps 的停留误差在该脚本自身口径为 1.949，门控和 2 码值限幅后为 1.753。点阵 AV1 同条件为 2.002 → 1.857。相关指标使用明确未变化的字形像素，以免把正常背景运动当成滤波收益。

本次回放覆盖两套字体和两张作者背景。限幅约束可减少样本外干预，但运动门控使用已经编码过的亮度作为代理，对低对比字或纹理背景还需要专门验证。便携版保留空间处理。可核对 `E:\VN-Upscaler\work\bounded-history\run-v1\bounded-history.json`。彩色对白的对照另见 [色度与真彩](CHROMA.md)。

## 复跑入口

依照 [Windows Vulkan 工具构建](README.md) 编译 ArtCnnCheck，将其与固定的 `libplacebo-387.dll` 放在同目录。H.264 测试需要带 libx264 的 PyAV。硬件编码器测试额外要求能实际打开相应 NVENC 编码器的显卡与驱动。

```powershell
python -B tools/receiver_artcnn/dialogue_sequence.py --work E:/VN-Upscaler/work/dialogue-sequence/replay --runner E:/VN-Upscaler/work/receiver-artcnn/tool-sequence-v2/ArtCnnCheck.exe --pyav E:/VN-Upscaler/work/codec-tools/pyav --test-gate
python -B tools/receiver_artcnn/nvenc_dialogue.py --work E:/VN-Upscaler/work/nvenc-dialogue/replay --runner E:/VN-Upscaler/work/receiver-artcnn/tool-sequence-v2/ArtCnnCheck.exe --pyav E:/VN-Upscaler/work/codec-tools/pyav
python -B tools/receiver_artcnn/bounded_history.py --input E:/VN-Upscaler/work/nvenc-dialogue/replay/codec-dialogue.json --output E:/VN-Upscaler/work/bounded-history/replay
```
