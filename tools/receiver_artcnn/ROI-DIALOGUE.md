# 串流编码中的对白保真

视觉小说的低码率画面经常把背景与对白一视同仁编码。可控制编码器时，可以指定对话框区域优先保留细节，再把画质变化与普通分配做对照。这里用 FFmpeg `addroi` 给每帧附加同一个矩形，并用 libx264 编码。矩形覆盖该段两种字体的原作者对白，按 H.264 16×16 宏块向外扩张。真实使用时，矩形适合由玩家的作品配置提供。编码试验中同时对话框上方放置一个等面积的错误区域，检查位置本身是否影响收益。FFmpeg 的区域标签不修改像素，实测每帧进入编码器前的图像保持一致。 [FFmpeg addroi](https://ffmpeg.org/ffmpeg-filters.html#addroi) · [FFmpeg libx264 对 ROI 的实现](https://github.com/FFmpeg/FFmpeg/blob/n8.0/libavcodec/libx264.c)

## 相同视频包体积

640×480、15 FPS、48 帧。原作者画面包含逐字显示、停留、背景平移及转场。使用相同的低延迟 libx264 参数编码和 Windows Vulkan ArtCNN 接收处理。按整段实际包体积匹配，每组偏差小于 1.3%。适度优先的区域量化系数 `qoffset=-1/10`，较强优先用 `-1/5`。

| 字体与基准请求码率 | 普通分配 | 对白优先 -1/10 | 对白优先 -1/5 | 错误区 -1/5 |
| --- | ---: | ---: | ---: | ---: |
| 抗锯齿，180 kbps | 49.56 | 35.24 | 30.27 | 52.55 |
| 抗锯齿，360 kbps | 35.21 | 29.09 | 26.33 | 36.67 |
| 点阵，180 kbps | 34.82 | 23.13 | 17.42 | 37.19 |
| 点阵，360 kbps | 21.98 | 16.46 | 14.89 | 22.56 |

表中记录相同接收处理后的字形亮度平均绝对误差。180 kbps 点阵样本的较强对白优先使新出现字形误差从 23.02 降至 14.47，同时背景亮度误差从 8.84 升至 9.16。同段的峰值一秒视频有效负载从 231.9 降到 229.5 kbps。效果高度依赖对话框的位置。错误区域浪费可用码率，移动布局应跟随明确的坐标变化，匹配不到时采用普通分配。对支持独立区域编码的硬件需分别复测。NVIDIA H.264 的强调图有独立能力标志，且官方说明它可能影响 VBV 和瞬时码率，并要求关闭自适应量化。 [NVIDIA NVENC SDK](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.0/nvenc-video-encoder-api-prog-guide/index.html)

## 接到可控串流的条件

作品配置的对白矩形以裁剪后画面为基准。宿主应先确认命名纹理世代，再把矩形投到实际编码的有效游戏区，并按编码器块大小调整。外加黑边不能用于计算对白比例，用户改变裁剪时需要等待新世代。应保持明确的每作设置和普通分配路径。实验未接入便携版或 UU 的专有编码器。 [共享纹理坐标协议](../../docs/SHARED-VIEWPORT.md)

复核中将同一份 640×480 原画放在 848×480 编码画布中央。游戏区域从编码画布第 104 列开始。这个偏移需要在宏块对齐前计入。以 180 kbps 点阵的接收画面为例，普通编码的字芯误差为 35.80。优先区域忘记叠加黑边时为 25.32，按实际坐标时为 17.29。四个字体和码率组合都能复现同样的排序。

Windows 原生 Sunshine 实验将同一个有效视口函数留给输入和编码区域换算。输入继续在内容边界内反推源位置。编码区域则把两端坐标向外对齐到块边缘，其中越出编码画布的末块裁到画布范围。独立的 12 项 C++ 编译断言覆盖了 848×480、1280×720、非对称边界、空区域、部分末块与非法尺寸。区域映射目前作为开发辅助函数。

## 只处理送入编码器的画面

闭源桌面串流通常只能选择画质档位。另一组同口径实验只在对白栏之外做轻度平滑，全部二维 RGB 和解码前 Y 数据都通过保护区相等检查。它让编码器自行重新分配预算，无需编码器 ROI 支持。三种实验强度采用 12 像素的边缘渐变。其中 `0.55 px` 是轻度高斯，`0.90 px` 比较普通高斯与保留高对比边缘的版本。

| 字体与基准请求码率 | 普通 | 轻度 | 边缘保护 | 较强 |
| --- | ---: | ---: | ---: | ---: |
| 抗锯齿，180 kbps | 49.56 | 47.28 | 47.54 | 43.77 |
| 抗锯齿，360 kbps | 35.21 | 32.97 | 35.63 | 31.61 |
| 点阵，180 kbps | 34.82 | 32.16 | 36.99 | 31.88 |
| 点阵，360 kbps | 21.98 | 20.06 | 21.46 | 18.15 |

同一接收端的字芯误差只得到相对小的改善，而且背景误差始终增加。360 kbps 点阵样本的强处理，把字芯误差从 21.98 降至 18.15，背景误差从 6.89 升至 8.08，一秒峰值视频有效负载上升约 2.6%。边缘保护的 180 kbps 点阵甚至使字芯变差。当前便携版没有为第三方串流自动模糊背景。UU 的取帧、编码与网络自适应需要真实双端试验。

## 复跑入口

原始结果在 `work/roi-dialogue/budget-v2/roi-dialogue.json`、`work/roi-dialogue/background-v1/background-prepass.json` 与 `work/roi-dialogue/padded-v1/padded-canvas.json`。使用带 libx264 与 `addroi` 的 PyAV 及 [固定 Vulkan/ArtCNN 工具](README.md)。

```powershell
python -B tools/receiver_artcnn/roi_dialogue.py --work E:/VN-Upscaler/work/roi-dialogue/replay --runner E:/VN-Upscaler/work/receiver-artcnn/tool-chroma-v1/ArtCnnCheck.exe --pyav E:/VN-Upscaler/work/codec-tools/pyav
python -B tools/receiver_artcnn/roi_dialogue.py --work E:/VN-Upscaler/work/roi-dialogue/replay-prepass --runner E:/VN-Upscaler/work/receiver-artcnn/tool-chroma-v1/ArtCnnCheck.exe --pyav E:/VN-Upscaler/work/codec-tools/pyav --background-prepass
python -B tools/receiver_artcnn/roi_dialogue.py --work E:/VN-Upscaler/work/roi-dialogue/replay-padded --runner E:/VN-Upscaler/work/receiver-artcnn/tool-chroma-v1/ArtCnnCheck.exe --pyav E:/VN-Upscaler/work/codec-tools/pyav --padded-canvas
```
