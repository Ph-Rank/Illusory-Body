# 固定 2× 的 SSimSuperRes 后处理

实验使用 Shiandow 的 SSimSuperRes 经 igv 发布的固定 GLSL 版本 `15d93440d0a24fc4b8770070be6a9fa2af6f200b`，源文件 SHA-256 为 `a8b27115840c60045250411b375e0188000217258ad776eeb51724c97815460f`，许可为 LGPLv3 或更新版本。`effects/SSimSuperRes_2x.hlsl` 为独立 MagpieFX 效果。 [上游 GLSL](https://gist.github.com/igv/2364ffa6e81540f29cb7ab4c9bc05b6b/15d93440d0a24fc4b8770070be6a9fa2af6f200b) · [GNU LGPLv3](https://www.gnu.org/licenses/lgpl-3.0.html)

2× Mitchell 插值先得到内部基线。之后把基线沿两轴降回源尺寸并估计亮度平方的子像素方差。计算源图及降采样图的局部方差后，最后一个通道从一个 3×3 源像素邻域计算 RGB 修正，保持原 GLSL 的锐化常数 0.5。原始算法保留自己的亮度方差函数与窗口公式。固定 2× 允许预计算两个 Mitchell 插值相位、两轴降采样权重和最后窗口的相位常数。本端口使用裁剪后的 RGB 输入和钳制边界，便于直接验证同一窗口纹理。临时纹理约占每源像素 60 字节，1280×720 时约 52.7 MiB。

可选的色度保真模式将 RGB 修正投影到编码 BT.709 亮度方向，再根据三个基线通道的共同可用范围选择相同增量，因此不会因分别截断 RGB 而改变基线色度。像素饱和时，保真模式会放弃一部分亮度修正。独立基线使用同一 Mitchell 通道和 RGBA16F 存储，最后仅量化到 RGBA8，使差值只反映后续修正。

## 数值验证

四组奇数网格、灰阶、纯色及饱和色边界共 16 次实际 D3D11 渲染，GPU 与独立 NumPy 参考最多相差一个 8 位码值。修正强度 0 与配对基线逐字节一致。色度保真模式下，输出相对基线的三个通道增量最多相差一个量化码值。CPU 检查以高精度计算，并对中间纹理施加与 D3D11 路径相同的半精度存储。记录在 `work/ssim-super-res/parity-v1/ssim-verify.json`。

## 画质和成本

测试复用了雨夜站台与港湾阅览室的原始参考，核对了 CRF34 解码图的哈希。每种方法处理两幅背景的平滑字、点阵字、清洁和压缩版本，共 24 个渲染。以平滑字版本的画面指标比较插值和修正，误差单位为 8 位亮度码值。

| 方法 | 清洁画面 MAE | 清洁纹理残差 MAE | 清洁平滑字 MAE | CRF34 平滑字 MAE | 清洁点阵字 MAE | CRF34 点阵字 MAE |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Mitchell 基线 | 5.30 | 11.19 | 50.70 | 57.32 | 47.11 | 52.39 |
| SSimSuperRes RGB | 4.73 | 9.36 | 32.78 | 37.92 | 24.34 | 22.87 |
| SSimSuperRes 色度保真 | 4.72 | 9.33 | 32.41 | 37.42 | 19.84 | 19.11 |

与基线相比，两种修正都改善了文字和高频结构。色度保真模式的 CRF34 平滑字误差低于同一素材矩阵中的 RAVU 和 Anime4K，也接近 ArtCNN C4F16 的 37.70。CuNNy 的平滑字误差为 35.92，清洁画面纹理残差为 7.81，综合保真仍更好。色度保真修正保留为低开销实验选项。字形清晰度结果来自实际测试掩码，应用和串流延时仍需独立测量。

Intel `8086:7D51` 上每个场景为三个交替轮次，每轮各 12 个 GPU 时间戳，含从超分基线到量化输出的完整计算图。两张清洁图的原始尺寸分别为 724×542 和 836×470。Mitchell 中位耗时 0.437 和 0.413 毫秒。RGB 修正为 0.951 和 0.975 毫秒。色度保真修正为 0.994 和 1.031 毫秒，p95 为 1.684 和 1.214 毫秒。合成器在计时期间保持运行。逐像素对照、彩色裁图和计时数据位于 `work/ssim-super-res/originals-v1/` 与 `work/ssim-super-res/timing-v1/`。

## 复现

```powershell
python -B tools/upscale_research/ssim_study.py --mode verify --runner work/upscale-candidates-v1/EffectLab.exe --work work/ssim-super-res/recheck
python -B tools/upscale_research/ssim_study.py --mode matrix --runner work/upscale-candidates-v1/EffectLab.exe --dataset work/artwork-suite/originals-v1/dataset --encoded work/artwork-suite/originals-v1/crf-34/decoded --work work/ssim-super-res/recheck-cg
```

`--mode timing` 接受同一个 `--dataset` 并要求记录 `--conditions`。运行环节与画质矩阵相同，测试使用 GPU 时间戳，不经过 WGC、串流或窗口呈现。
