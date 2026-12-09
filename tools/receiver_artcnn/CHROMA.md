# 彩色对白与真彩串流

我们用两种字体制作逐字显示、对白停留和背景转场。字形分别带有洋红和青绿色，背景沿用本项目原画。每段 48 帧、640×480、15 FPS，解码后在 Windows Vulkan 中用 Lanczos 或原版 ArtCNN 放大到 960×720。参考是原作者画面按 Lanczos 缩放后的 RGB。记录包含每一轮实际视频包的有效负载、原始视频与解码数据摘要，以及每一种字形和附近背景的取样数。 [对白时序与复跑依赖](DIALOGUE-SEQUENCE.md)

## 真 4:4:4 与相同负载的 4:2:0

RTX 5070 Laptop 分别运行 H.264 和 HEVC 的 NVENC 编码。每组 4:4:4 与同一编码器的 4:2:0 基准分开编码。按实际视频包字节数匹配，全部八组落在 ±3%。解码器逐帧核对了真实 `yuv420p` 或 `yuv444p`、8 位 BT.709 限幅，4:4:4 模式的三个全尺寸平面都送到 GPU。下表列出接收端 ArtCNN 输出。误差越低越接近原作者画面，单位为 8 位 RGB 推导的亮度或色度码值。 [NVIDIA NVENC SDK](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.0/nvenc-video-encoder-api-prog-guide/index.html)

| 编码与字形 | 色边误差，4:2:0 → 4:4:4 | 字芯亮度误差，4:2:0 → 4:4:4 |
| --- | ---: | ---: |
| H.264，点阵，180 kbps | 15.77 → 14.04 | 27.53 → 48.93 |
| H.264，抗锯齿，180 kbps | 13.14 → 12.53 | 41.75 → 66.88 |
| HEVC，抗锯齿，180 kbps | 12.94 → 13.15 | 36.27 → 35.55 |
| H.264，点阵，700 kbps | 15.38 → 11.88 | 15.58 → 16.60 |
| HEVC，点阵，700 kbps | 15.18 → 11.81 | 14.53 → 14.58 |

点阵字在 700 kbps 样本里受益较明显。180 kbps 的 H.264 样本虽然减少部分色边误差，字芯亮度误差明显升高，并有更多色度溢出到背景。真实游戏若对白主要是白色，可优先观察字号、字芯和编码稳定性。彩色小字和高对比描边再与接收端真彩开关做同场对照。UU 官方提供真彩说明，以上数据来自独立的 NVENC 链路，UU 实际码率、取帧及终端解码质量仍需在连接后比较。 [UU 真彩说明](https://uuyc.163.com/features/color/)

## 在接收端恢复已有 4:2:0 色度

取四组现成的实际 4:2:0 解码帧，验证源数据摘要后复用同一实测视频负载。先用按左定位的双线性插值控制相位，再按当前亮度和邻近色度采样点亮度的距离重加权。两种阈值都逐字节保留解码亮度，只改写本地中间色度，再送到同一个 Vulkan/ArtCNN 路径。每组保持四种输入共享同一参考字形和原始游戏画面。这个实验没有重新编码或增加网络包。 [Joint Bilateral Upsampling 原论文](https://www.johanneskopf.de/publications/jbu/index.html) · [libplacebo 的色度定位](https://libplacebo.org/json/)

| 4:2:0 输入 | 原处理色边误差 | 本地双线性 | 亮度引导 8 | 真 4:4:4 |
| --- | ---: | ---: | ---: | ---: |
| H.264 点阵，180 kbps | 15.77 | 15.78 | 15.68 | 14.04 |
| HEVC 抗锯齿，180 kbps | 12.94 | 12.93 | 12.85 | 13.15 |
| HEVC 点阵，700 kbps | 15.18 | 15.21 | 14.71 | 11.81 |
| H.264 抗锯齿，700 kbps | 12.55 | 12.54 | 12.36 | 11.76 |

四组色边误差改善 0.08–0.47，字芯亮度误差基本相同。HEVC 700 kbps 点阵的背景色度误差从 11.35 降到 10.31。相同条件下，真实 4:4:4 降到 8.69。离线 NumPy 原型含磁盘写入约为 40–43 ms/帧。现有默认保持原样，真实收益有限且 CPU 原型会侵占实时预算。亮度相同的颜色边缘、非左定位的视频、其他分辨率和移动 GPU 仍待复测。

## 复跑入口

使用 [ArtCnnCheck 构建说明](README.md) 中固定版本的 ArtCNN 和 libplacebo，并准备带 H.264/HEVC NVENC 的 PyAV 环境。全尺寸色度可用的编解码器和驱动会因机器而异。原始结果分别位于项目 `work/chroma-dialogue/budget-v2` 和 `work/guided-chroma/budget-v1`，每一组有全套摘要和比较图。

```powershell
python -B tools/receiver_artcnn/chroma_sampling.py --work E:/VN-Upscaler/work/chroma-dialogue/replay --runner E:/VN-Upscaler/work/receiver-artcnn/tool-chroma-v1/ArtCnnCheck.exe --pyav E:/VN-Upscaler/work/codec-tools/pyav
python -B tools/receiver_artcnn/guided_chroma.py --work E:/VN-Upscaler/work/guided-chroma/replay --donor E:/VN-Upscaler/work/chroma-dialogue/replay/chroma-dialogue.json --runner E:/VN-Upscaler/work/receiver-artcnn/tool-chroma-v1/ArtCnnCheck.exe
```
