# 编码后的小字号中日文

六个原创程序化场景包含 9–13 像素中文和日文、小号平滑字、整数点阵、明暗两种对比、橙青色字以及半透明对话框。Windows 字体由素材脚本在本地栅格化。点阵参考先在 1× 栅格化再复制到目标网格；平滑参考先在 4× 栅格化，再分别制作 2× 参考和 1× 源图。每个场景另存无字背景和原始字形覆盖率。所有编码样本均为静态画面；本实验没有测输入延迟、运动画质或阅读速度。

输入对照包含清洁图、只做 BT.709 限幅 4:2:0 来回转换、libx264 CRF23 4:2:0，以及 CRF34 的 4:2:0 和 4:4:4。视频全部 30 Hz、每幅重复四帧，读取中间帧并检查实际解码像素格式和色彩元数据。CRF 相等的两种码流可能有不同码率。H.264 规范的 YCbCr 和去块处理与单独的超分效果须分别评价。[ITU-T H.264 规范](https://www.itu.int/rec/T-REC-H.264)

只做 4:2:0 转换时，源图的平均字缘亮度梯度相对参考为 0.995–1.005，CRF34 4:2:0 时降到 0.839–0.922。橙青色平滑字与点阵字分别仅靠 4:2:0 转换便产生约 29.3、32.5 个码值的核心色度 MAE。4:2:0 压缩和码流量化可同时弱化字芯、增加色边。后级增强和编码损失可能同时出现。

## 2× 字形与预滤波

使用 Intel Arc 140T 的实际 D3D11 MagpieFX，CuNNy 4x16 NVL 以原样执行。对照组有 Pillow 最近邻、双线性、双三次，原版 Anime4K Bilateral Mean/Median，以及仅在手工文字矩形内应用的亮度门控双边预滤波。局部方案使用 5×5 邻域和 4 个源像素的内侧渐变，亮度及色度变化分别限制在 4、8 个码值；两个强度默认均为零。24 个局部分支结果的 CPU/GPU 差异均在 1 个码值内；预滤波矩形外以及通过 CuNNy 后矩形与 6 源像素依赖边界外的 RGB 均完全一致。

下表是各组场景等权平均的 2× 字芯亮度 MAE，越低越接近参考。

| 算法 | 清洁平滑字 | CRF34 平滑字 | 清洁点阵字 | CRF34 点阵字 |
| --- | ---: | ---: | ---: | ---: |
| 最近邻 | 54.62 | 62.31 | 0.00 | 14.11 |
| 双线性 | 72.49 | 78.15 | 44.88 | 49.82 |
| Pillow 双三次 | 61.05 | 68.08 | 26.24 | 32.40 |
| CuNNy | 40.02 | 51.60 | 14.78 | 23.70 |
| Anime4K Mean + CuNNy | 41.12 | 52.35 | 14.78 | 23.37 |
| Anime4K Median + CuNNy | 40.37 | 51.69 | 14.80 | 23.99 |
| 门控亮度与色度 + CuNNy | 40.08 | 51.56 | 14.78 | 23.63 |

CRF34 平滑字的 CuNNy 强边缘沿参考方向的平均梯度比例为 0.535，Pillow 双三次为 0.356。CuNNy 恢复了部分源图弱化的笔画；CRF34 点阵字中，强边缘梯度超过参考的 110% 的比例是 13.4%，最近邻是 6.7%。灰度字缘局部过强与整段笔画平均偏软可以并存。通用平滑降低部分点阵振铃，同时增加小号平滑字的字芯误差。门控方案的 CRF34 平滑字平均字芯变化约 −0.05，暗、亮晕合计约 −0.16 码值。证据支持保留清洁小号平滑字与明确原生点阵字体两种独立选项，预滤波仍只用于研究。

笔画核心采用覆盖率 ≥192/255；细边采用 24–191/255。亮晕和暗晕分别统计字外 4 个目标像素带内的正负亮度误差；色度误差定义为减去 BT.709 亮度后的 RGB 分量误差。字形梯度在参考强边缘上投影。点阵字没有部分覆盖细边；报告对这一项填写空值。

Anime4K 对照使用随项目提供的 Magpie HLSL 移植，Mean 源 SHA-256 为 9daba5291bd8c3662bab9e84674e60f761673f91fbd2693cda53ad4a2966351c，Median 为 a39302c0cad4b0346707d2eeae12555297922526b502a38a4c3fd178438fa365。上游 Anime4K v4.0.1 的 MIT 原始实现置于提交 4029bf701ecaa15f163cdc49cffe5501c1acf410；本次实测直接运行项目随附移植字节。新的局部实验和测试代码采用项目 GPL-3.0-only 条款。[Anime4K v4.0.1](https://github.com/bloc97/Anime4K/releases/tag/v4.0.1) · [上游 MIT 许可](https://github.com/bloc97/Anime4K/blob/4029bf701ecaa15f163cdc49cffe5501c1acf410/LICENSE)

## 手工配置墨色

CPU 实验从每行上下各三行背景估计纸色，以观测亮度估计当前像素的覆盖率，再沿用户提供的前景色和背景色重建预期色度。色度变化在输入 RGB 的色域内保持亮度，并限制为每个通道 20 个码值。门控版本同时检查邻近背景一致性、颜色方向和最小差值。校准使用真实栅格图和手工行框，不需要真值字形掩码；掩码仅用于打分。

CRF34 的 1× 结果在六组中有五组改善字芯色度 3.99–10.85 个码值，一组因观测色彩不足拒绝修改；所有行框外 RGB 准确不变，舍入后的亮度变化最多 0.493。将修正图再交给原版 CuNNy，五组的 2× 字芯色度改善 2.08–9.10，代价是对应色晕增加 0.08–0.54。新增的 12 个实际离屏渲染与既有对照跨 36 例打分，所改颜色只传播到每个行框的 CuNNy 依赖范围内。这个实验作用于已有 RGB，可以单独检验已经解码的画面；本机 WGC 仍以原有 RGB 流程运行。

方向门控挡住多数错颜色，色相相近的错误配置仍可让一个清洁点阵样例的 2× 核心色度 MAE 上升 5.25。因此只有使用可信干净参考验证过的正确配置才值得继续比较。独立检查器要求每行有至少 12 个稳定的高覆盖率候选，兼查其覆盖率和拟合色差。清洁原生 1× 上正确配置通过 2/6（均为点阵）；使用相同颜色真实高分辨率栅格参考，正确配置通过 6/6，交换墨色或偏移 RGB 的错误配置为 0/12。拿到较大字号参考时，应使用该参考自身的像素坐标。已压缩截图和软件放大的图片不适合作校准备案。当前没有产品默认或自动启用路径。

## 复跑

从仓库目录运行，使用本地 Windows 字体、NumPy、Pillow、带 libx264 的 PyAV 和现有 EffectLab。将新运行放进新目录。

~~~powershell
$study = 'work/codec-text/replay'
$lab = 'work/upscale-candidates-v1/EffectLab.exe'
python -B tools/upscale_research/codec_text_study.py --prepare --dataset "$study/dataset" --work "$study/codec" --pyav work/codec-tools/pyav
python -B tools/upscale_research/codec_text_study.py --dataset "$study/dataset" --encoded "$study/codec/encoded" --work "$study/gpu" --runner $lab
python -B tools/upscale_research/codec_text_controls.py --dataset "$study/dataset" --codec "$study/codec/encoded" --gpu "$study/gpu" --work "$study/controls"
python -B tools/upscale_research/codec_text_palette.py --dataset "$study/dataset" --codec "$study/codec/encoded" --work "$study/palette"
python -B tools/upscale_research/codec_text_palette_native.py --dataset "$study/dataset" --palette "$study/palette" --control "$study/gpu" --runner $lab --work "$study/native-palette"
python -B tools/upscale_research/codec_text_palette_check.py --dataset "$study/dataset" --work "$study/palette-check"
python -B tools/upscale_research/codec_text_palette_check.py --clean-reference "$study/dataset/reference/signal_color_aa.png" --profile "$study/palette-check/signal_color_aa-native-reference-2x.json"
~~~

检查器接受 UTF-8 JSON，其中每行包含源分辨率半开像素框 rect 和 RGB8 的 ink。退出码 0 代表所有行通过，2 代表存在未通过的行。原始实测产物位于 work/codec-text/fresh-v1 下，其中 codec 保存编码控制，gpu-v2 保存原生滤波图，controls-v1 保存插值对照，palette-v2 和 native-palette-v1 保存已知墨色修正，palette-check-v2 保存正负校准。
