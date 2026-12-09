# 原创 CG 及中日文字矩阵

两张原画来自本项目生成的雨夜站台和港湾阅览室。测试读取现有 PNG，并仅裁去为 2× 和 YUV420 对齐所需的 1–2 个边缘像素。雨夜源图为 724×542，参考为 1448×1084。港湾源图为 836×470，参考为 1672×940。背景纹理保留在参考图中，源图通过 2× BOX 降采样生成。每张画面叠加一对原创日文和中文句子。画面使用本机宋体和 MS Gothic 生成字形掩码。抗锯齿版在参考尺寸直接光栅化，点阵版在源像素尺寸生成 1 位掩码，再整倍复制至参考尺寸。原画路径、哈希、裁剪框、字体哈希和每行字形包围框均进入清单。原画提示词见 `work/vn-cg-assets/PROMPTS.md`。

新版矩阵直接调用同一 EffectLab 可执行文件，使用各自隔离的效果和缓存，跑 CuNNy 4x16、ArtCNN C4F16、RAVU Lite-AR R3 和 Anime4K Small。输入为清洁源图与本地 libx264 的 CRF34 解码图。编码统一为 8-bit BT.709 限幅 YUV420，30 fps，每幅保持 4 帧并取中间一帧。报告记录每个解码输入和候选输出的哈希、GPU 和精度。比对项为原生 2× 的离屏纹理。

## 局部指标

- **画面方向边缘。** 对参考画面计算中心差分，从高于 84 百分位且至少为 4 个亮度码值的边缘取样。按照参考梯度方向归入 0°、45°、90°、135°。每桶记录样本数和实际投影到参考法线的梯度误差。0° 法线对应近竖直边缘。轮廓亮度超出参考 3×3 局部范围 0.75 码值的部分单列。
- **高频纹理。** 5×5 均值从原像素减去后得到高频残差。在参考中局部高频能量较高、并避开强轮廓的区域，记录残差误差及候选和参考的 RMS 能量比。能量接近 1 只说明强度接近，残差误差仍反映画纹差异。
- **字形与字边。** 字形区域由已知的参考文字透明度决定，另取所有字形外扩 4 个参考像素形成字边。字形记录亮度 MAE，字边记录高于和低于参考亮度的偏差。半透明背景和压缩误差也会影响字边分数，所以它衡量的是实际偏差强度。

两张联络表使用 1:1 像素裁图。每张原画展示一个参考选定的纹理局部，以及相同对白的平滑字和点阵字局部。清洁图和 CRF34 分开出表。

## 结果

程序式干跑和原创 CG 各完成 32 个实际 GPU 渲染。两组使用 Intel `8086:7D51` 和 EffectLab 的原生精度设置。下列值为两个 CG 场景的平均 8 位亮度误差，方向边缘一项按各方向的参考像素数加权。数值越低越接近参考。

| 方法 | 清洁画面 MAE | 清洁梯度误差 | 清洁纹理残差 MAE | 清洁平滑字 MAE | CRF34 平滑字 MAE |
| --- | ---: | ---: | ---: | ---: | ---: |
| CuNNy 4x16 | 4.05 | 9.25 | 7.81 | 24.82 | 35.92 |
| ArtCNN C4F16 | 4.07 | 9.29 | 8.18 | 27.17 | 37.70 |
| RAVU Lite-AR R3 | 4.58 | 11.13 | 9.26 | 32.20 | 40.87 |
| Anime4K Small | 4.51 | 10.79 | 9.02 | 32.83 | 40.70 |

CuNNy 和 ArtCNN 的原画误差接近，CuNNy 对平滑中文字和日文保真更好。点阵字的排序不同。RAVU 的笔画核心 MAE 在清洁图和 CRF34 下分别为 10.40 和 16.62，CuNNy 为 14.78 和 21.41。RAVU 同时在字边产生更大的亮度正偏差，分别为 9.80 和 11.22，CuNNy 为 3.80 和 6.76。较低的笔画核心误差并不能代表更干净的字边。两种字形应按实际字体配置来评价。

原创矩阵数据、逐帧渲染和 1:1 裁图位于 `work/artwork-suite/originals-v1/`。原始 PNG 位于 `work/vn-cg-assets/`。独立生成的源图、参考图和字形掩码再次核对后逐字节相同。程序式干跑位于 `work/artwork-suite/dry-v1/`。两个场景只提供所测构图、字形和编码条件下的对照。

## 复现

```powershell
python -B tools/upscale_research/artwork_suite.py --dry-run --runner work/upscale-candidates-v1/EffectLab.exe --codec-python work/codec-tools/pyav --crf 34 --work work/artwork-suite/recheck-dry
python -B tools/upscale_research/artwork_suite.py --asset work/vn-cg-assets/rain-platform-4x3.png work/vn-cg-assets/harbor-reading-room-16x9.png --runner work/upscale-candidates-v1/EffectLab.exe --codec-python work/codec-tools/pyav --crf 34 --work work/artwork-suite/recheck-originals
```

程序接受两个背景文件。工作目录需为新目录。`--prepare-only` 可只生成前后对照和字形掩码。`--artcnn` 可指定同版独立 HLSL，默认从当前项目效果目录加载。程序式干跑、CG 矩阵和既有素材矩阵各有独立工作目录。
