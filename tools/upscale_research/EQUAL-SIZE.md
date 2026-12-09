# 原尺寸同坐标增强对照

同坐标模式把输出约束在游戏当前物理客户区。若游戏是固定尺寸且没有原生高分辨率选项，模型仍可以在更大内部纹理运行，随后回到原尺寸。它能改变画面细节，显示区域大小保持原值。

用两张本项目原画分别配抗锯齿和点阵中日文对白，合计四张源。测试同时包括干净窗口输入和相应片段的真实 H.264 CRF 34 解码。原作者参考缩至源尺寸。Windows D3D11 用原版效果执行同尺寸 Lanczos，或让 CuNNy、CuNNy Fast、ArtCNN、RAVU 先运行 2 倍，再由项目同款 Bicubic 着色器回到原尺寸。复用现有字形、背景和方向梯度指标。离线两阶段之间用 8 位 PNG 传递，原生实时管线中间纹理可能有不同的精度。 [原画与字体对照工具](README.md)

| 原尺寸场景 | 原样／Lanczos | CuNNy | CuNNy Fast | ArtCNN | RAVU |
| --- | ---: | ---: | ---: | ---: | ---: |
| 干净，抗锯齿 | 8.29 | 10.48 | 9.96 | 10.20 | 10.83 |
| 干净，点阵 | 23.72 | 27.93 | 29.58 | 33.85 | 32.33 |
| H.264 解码，抗锯齿 | 17.09 | 16.39 | 16.46 | 16.64 | 17.00 |
| H.264 解码，点阵 | 17.48 | 23.36 | 25.11 | 25.97 | 26.22 |

表项是作者字形内部亮度的平均绝对误差，越低越接近参考。GPU 同尺寸 Lanczos 在八个输入上逐 RGB 像素保持一致。点阵对白继续保持原样更稳。H.264 退化后的抗锯齿字体，CuNNy 小幅改善字芯，原样的背景亮度误差仍最低。ArtCNN 的部分背景边缘梯度更接近参考。由此保留当前用户可选预设。固定尺寸的老作品可先按 Alt+Shift+F8 同尺寸比较，原样更可读时可以选 Lanczos。可调整的作品先用游戏内分辨率或「适配游戏窗口」取得更大的真实客户区，再选效果。

输出记录在项目 `work/equal-size/native-v2/equal-size.json`，并附干净和解码版的原尺寸对照图。这个实验验证的是着色器行为。UU 录屏、画布缩放和解码器使用现场设备检查。 [UU 同坐标设置](../../docs/UU-REMOTE.md)

```powershell
python -B tools/upscale_research/equal_size.py --work E:/VN-Upscaler/work/equal-size/replay --runner E:/VN-Upscaler/work/upscale-candidates-v1/EffectLab.exe --dataset E:/VN-Upscaler/work/artwork-suite/originals-v1/dataset --decoded E:/VN-Upscaler/work/artwork-suite/originals-v1/crf-34/decoded
```
