# 手工文字裁片检查

给检查器一张清洁的 1× 原始截图和一个手工选定的文字框。框内应有一行或两种呈现方式待比较的文字，字上、字下各留至少两个背景像素。它在对齐的同一倍率下导出原图像素格、最近邻 2×、Pillow 双三次 2×，以及可选的实际神经放大裁片。可选图必须是同一帧、同一内容区域、边界对齐的原生 2× 输出。先完成 Fit 的带黑边或非整数输出不适用。

JSON 记录有效前景像素比例、多个独立笔画段的中间覆盖率、颜色一致性和 2×/3× 精确重复网格的相位。binary-like 表示当前采样接近背景色和墨色两级，适合将同倍率最近邻结果作为对照。smoothed-like 表示多个笔画段有稳定的中间覆盖率。abstain 表示当前裁片无法给出一致的采样证据。报告还给出放大输出相对原始像素精确复制的亮度码值差与变动像素比例。它们量化像素变化，不能代替阅读速度或主观可读性评估。

~~~powershell
$run = 'work/glyph-patch/mixed-v2'
python -B tools/upscale_research/glyph_patch_report.py --image "$run/clean-page.png" --rect 44 59 224 82 --neural "$run/clean-page-cunny-2x.png" --work work/glyph-patch/new-inspection
~~~

## 适用范围

同屏验证使用原创程序化小人立绘、点阵饰纹、不同墨色和本地 Windows 栅格化的中日文字。17 个固定裁片或对照中，16 个符合预期。亮色与暗色的普通平滑字、点阵字都被区分。同一框内两种呈现混合、边框字、多色小人、纹理干扰、弱对比、空面板、非整数平滑 Fit 和有损 JPEG 对照都会停止判型。2× 与 3× 精确复制的点阵和 2× 精确复制的平滑字取得预期的展示采样与重复相位。彩色小人也具有精确 3× 网格，颜色与结构门控对文本样式保持 abstain。

一组成分彼此有足够差异的单色非文字饰纹得到了 binary-like。像素证据无法确认画的是字，也无法区分原本就是二值字、游戏把平滑字阈值化，或截图前曾经经历其他处理。在另一批六个场景的 12 行清洁样本中，8 行匹配预期，四行半透明或纹理背景上的平滑字全部选择 abstain。这里只在用户指定为文字的区域显示采样证据，由人工看同倍率裁片决定是否使用最近邻。运行工具不会改产品模式。

工具的公开输入只校验图像尺寸和几何，不能仅凭 PNG 判断是否从无损原图导出。优先使用无压缩截图，并仔细框出单个文字区域。遇到复杂背景或混排可缩小区域分别作图。

## 实测位置

work/glyph-patch/mixed-v2 内的 glyph-validation-native.json 包含 17 个固定裁片、12 行独立对照与分类证据。clean-page-cunny-2x.png 由实机 Intel Arc 140T 上的原版 CuNNy 4x16 NVL 生成，输入、模型、可执行文件与输出的 SHA-256 记录在 native-render.json。实际预览包括 bitmap-light-native-comparison.png、smooth-light-native-comparison.png 和 mixed-same-panel-native-comparison.png。Pillow 两种缩放的局部取样在包含画面四边的六个位置与整帧缩放裁切完全一致。

核心相同的像素判读和图表生成可直接复跑。需要实际神经候选时，提供已经生成的同源严格 2× 输出。

~~~powershell
python -B tools/upscale_research/glyph_patch_fixtures.py --work work/glyph-patch/replay --holdout work/codec-text/fresh-v1/dataset
~~~
