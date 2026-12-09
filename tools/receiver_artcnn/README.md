# 接收端原版 ArtCNN C4F16

离屏工具使用 Moonlight 随附的 API-387 版 libplacebo DLL 和 Vulkan 执行原样 GLSL。C++ 用 pl_mpv_user_shader_parse 解析并检查 LUMA 单阶段，渲染回调检查每个真实调度的名称、渲染错误及禁用 hook。DLL 必须由可执行文件旁边加载，Python 矩阵另检查 DLL 与 GLSL 的 SHA-256。原样 GLSL 为 Artoriuz 固定提交 0837e5326e710f49e2ab0a8d995da0708047442e 的 MIT 文件，保留其版权许可。工具采用 GPL-3.0-only。[固定 ArtCNN GLSL](https://github.com/Artoriuz/ArtCNN/blob/0837e5326e710f49e2ab0a8d995da0708047442e/GLSL/ArtCNN_C4F16.glsl) · [libplacebo 自定义 GLSL 阶段](https://libplacebo.org/custom-shaders/)

SHA-256 数据来自工作区实测。

| 文件 | SHA-256 |
| --- | --- |
| ArtCNN_C4F16.glsl | 03d0b3d31cb82c898a94a46663021a3e8f02c5a21d69c5cfdf0208de4bfd453e |
| libplacebo-387.dll | f9f2aac44e8a3bb93a5affd93753ec85ac3b262f140aab736d1d3c08f592c954 |

## 调度与边界

NVIDIA RTX 5070 Laptop（10DE:2D18，Vulkan 1.4.357）和 Intel Arc 140T（8086:7D51，Vulkan 1.4.344）均执行所有 8 个具名卷积与重排阶段。320×240 至 640×480 的彩色高频 NV12 对照中，ArtCNN 与传统 Lanczos 的有效视频像素发生明显变化。两台设备的对应 RGB 输出差异最多 1 个码值，实际特征和底图保持各自逐帧确定性。每个已测路径均确认黑边的 RGB 和叠加层的 RGBA 精确一致。边界上的 384 个叠加像素使用原目的坐标；320×240 至 640×480 对照还验证了叠加层之外的 64,176 个黑边像素。

原样 GLSL 要求两个轴都严格超过 1.3×；1×、1.25×、严格 1.3× 和仅一个轴增长都取得零次 ArtCNN 调度，与同参数 Lanczos 的 RGBA 逐字节一致。419×315 目标在两轴刚超过阈值的奇数尺寸上取到全部 8 次调度。A→B→A 用不同 luma 内容复用同一渲染器，A 的两次完整读回完全相同，B 确实改变结果。

相同 2× 几何下，真正的 RGB 单平面负对照也无 LUMA 调度，与 Lanczos RGBA 逐字节一致。这个条件对应无法在送入 libplacebo 前保留 YUV 平面的管线。

原图形需要 12×16 本地工作组和最多 16,128 B 的 FP32 共享数组，2× 中间尺寸需要落在设备限制内。两台设备支持 1,024 线程和 49,152 B 共享，2D 纹理上限分别为 32,768 与 16,384。物理上限不代表可持续帧率或内存预算。仅六张 2× RGBA16F 级别的图若同时驻留，720p 约 169 MiB，1080p 约 380 MiB；这是按 GLSL 尺寸算出的量级，尚未测出实际驻留与格式。以设备、尺寸、色彩格式和失败码控制可选路线。

## 原画与文字

两幅项目原画各有平滑与点阵中日文版本，分别使用未经过有损编码的 YUV420 转换及已实际解码的 H.264 CRF34 帧。运行时输入为 r8 亮度和 rg8 CbCr，标记 BT.709 限幅、左侧采样。CPU 从解码帧逐平面取值，传入真实 Vulkan 处理；本实验不含 Moonlight 硬件解码互操作、网络接收或窗口呈现。三组共 24 个实测输出均为原生 2×，外层叠加像素从对照质量指标中排除。Lanczos 与现有接收端试验保持相同的普通色度插值和 0.5 防振铃设置。ArtCNN 保持其余相同参数。

下表为两个原画等权平均的文字亮度 MAE，数值越小越贴近原始 2× 参考。

| 算法 | 清洁平滑 | CRF34 平滑 | 清洁点阵 | CRF34 点阵 |
| --- | ---: | ---: | ---: | ---: |
| 原接收端 libplacebo fast | 54.40 | 59.56 | 53.22 | 57.14 |
| Lanczos | 39.28 | 46.23 | 26.75 | 31.64 |
| ArtCNN C4F16 | 27.09 | 36.89 | 17.47 | 22.99 |

原画亮度 MAE 在清洁输入为 ArtCNN 4.13、Lanczos 5.03、fast 5.47；CRF34 平滑字场景的原画分别为 6.98、7.16、7.34。质量优势主要集中于笔画及方向性边缘。CRF34 的 ArtCNN 字外亮晕降低，暗晕有一定上升。比较的是这三条接收端路线；点阵可另与精确最近邻比较。

实测结果位于 work/receiver-artcnn/matrix-nvidia-v1，含实际 NV12、RGBA、输出 PNG、artwork.png、dialogue.png 与 receiver-artcnn.json。其中每组关联模型、DLL、位图、输入码流与取帧位置。初次 Intel 高频验证位于 work/receiver-artcnn/synthetic-v1/intel2。

## 离屏完成耗时

四组依次测量，每条路线丢弃八次预热，再测 24 帧。输入纹理已驻留，输出纹理固定，测本机主线程提交至 pl_gpu_finish 返回。实验期间项目没有 MSBuild、cl、link 或 Jom 进程。表格每项为中位 / p95 毫秒。它们只用于渲染开销，串流还会经过解码、纹理导入、排队和显示。

| 适配器 | 有效视频范围 | stock | Lanczos | ArtCNN |
| --- | --- | ---: | ---: | ---: |
| NVIDIA | 724×542 → 1448×1084 | 0.13 / 0.25 | 0.25 / 0.31 | 0.97 / 1.07 |
| Intel | 724×542 → 1448×1084 | 0.32 / 0.42 | 0.73 / 0.87 | 4.13 / 4.71 |
| NVIDIA | 1280×720 → 1920×1080 | 0.11 / 0.11 | 0.25 / 0.27 | 1.96 / 2.06 |
| Intel | 1280×720 → 1920×1080 | 0.38 / 0.40 | 0.91 / 1.24 | 9.02 / 9.74 |

两个尺寸的 ArtCNN 每帧回调都返回八个 GPU 调度时间。八阶段耗时之和的中位数，NVIDIA 分别为 0.62、1.55 ms，Intel 为 3.02、7.56 ms。工作区的 work/receiver-artcnn/timing-quiet-v1 保存每帧时间、确认未见编译进程的环境快照和 summary.json。720p 对照由同一原创原画重采样生成，说明见 work/receiver-artcnn/timing-input-v1/manifest.json。720p 的结果不外推至 1080p 源。

## 复跑

在 VS 开发终端从仓库运行。Python 质量矩阵另外需要 NumPy 与 Pillow，以及本地带 libx264 的 PyAV 来读取已有编码对照。矩阵输入可用本仓库原画矩阵生成器重建。普通验证不请求性能计时。

~~~powershell
$repo = (Get-Location).Path
$tool = Join-Path $repo 'work/receiver-artcnn/rebuild'
$bundle = Join-Path $repo 'work/moonlight-pinned/libs/windows'
New-Item -ItemType Directory $tool | Out-Null
Push-Location $tool
cl.exe /nologo /std:c++20 /EHsc /O2 /W4 /WX /external:W0 "/external:I$bundle/include/x64" "/external:I$bundle/include" /DWIN32_LEAN_AND_MEAN /DNOMINMAX "$repo/tools/receiver_artcnn/ArtCnnCheck.cpp" /Fe:ArtCnnCheck.exe /link "/LIBPATH:$bundle/lib/x64" libplacebo.lib
Copy-Item -LiteralPath "$bundle/lib/x64/libplacebo-387.dll" -Destination $tool
Pop-Location
$shader = 'work/upscale-candidates-v1/artcnn/GLSL/ArtCNN_C4F16.glsl'
python -B tools/receiver_artcnn/run_matrix.py --shader $shader --runner "$tool/ArtCnnCheck.exe" --work work/receiver-artcnn/replay --dataset work/artwork-suite/originals-v1/dataset --encoded work/artwork-suite/originals-v1/crf-34 --pyav work/codec-tools/pyav --gates
~~~

传入 --adapter 可要求 Vulkan 按确切设备名选择 GPU。由矩阵生成的 NV12 文件前 8 字节为小端宽高，其余是紧排的 Y 和交错 CbCr。命令行的 --rgb-control 验证相同尺寸的 RGB 纹理没有 LUMA 调度，--samples 测已预热的提交至 GPU 完成时间，不包含解码、文件写入、读回、首帧编译或屏幕呈现。回调的 GPU 计时是在此前相同调度里已可读的最新采样，单独记录完整计时的 ArtCNN 阶段数。
