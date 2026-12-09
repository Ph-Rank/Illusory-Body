# 视觉小说超分候选

## 可复现的 ArtCNN 端口

当前实验固定 Artoriuz 的 `0837e5326e710f49e2ab0a8d995da0708047442e`。`convert_artcnn.py` 读取逐文件 SHA-256 已校验的 GLSL 权重，并在生成代码中保留原文件的 MIT 许可声明。此处的中性 `C4F16` 使用 Artoriuz 的原始权重。Magpie 已内置的 Sirosky 训练版 Ani4K-v2 源文件标明其权重适用 CC BY-NC 4.0。 [固定上游 ArtCNN](https://github.com/Artoriuz/ArtCNN/tree/0837e5326e710f49e2ab0a8d995da0708047442e) · [固定 C4F16 GLSL](https://github.com/Artoriuz/ArtCNN/blob/0837e5326e710f49e2ab0a8d995da0708047442e/GLSL/ArtCNN_C4F16.glsl) · [Magpie 内置 Sirosky 版本](https://github.com/Blinue/Magpie/blob/1a6f6c60cbd448b0e303e704f1225f0a4f3254ce/src/Effects/Ani4Kv2_ArtCNN_C4F32_i2.hlsl)

端口保留七个卷积、四个 ReLU、一条首层至末层的跳接，以及 2× 像素重排。GLSL 以输入列为顺序排列矩阵，HLSL 将同一序列作为左乘向量的行，逐组等价地计算输出通道。输入使用捕获后的 BT.709 编码 RGB 亮度。输出由模型的亮度与原始 RGB 的双线性色度重建，并限制在 SDR 范围。边界采用 D3D11 零填充。实际卷积中间数据通过三个 RGBA16F 纹理保存，前层跳接独立保留，其余两组交替复用。 [上游模型说明](https://github.com/Artoriuz/ArtCNN/blob/0837e5326e710f49e2ab0a8d995da0708047442e/README.md)

`C4F16` 有 12,340 个系数，1280×720 的这三个特征纹理合计约 84.4 MiB。`C4F32` 有 47,716 个系数，同尺寸约 168.8 MiB。计算组使用 8×8 个源像素，同时缓存 1 像素卷积边界。`C4F16_DS` 与中性版结构相同，使用另一组用于去噪及锐化的权重。三个模型均通过独立 NumPy 平面卷积与实际 D3D11 端口的比较。测试含奇数尺寸灰阶、彩色和边缘脉冲，强制 FP32 算术，保留 RGBA16F 特征存储，各版本最大差值为一个 8 位码值。原始结果在 `work/upscale-candidates-v1/port-proof-*/port-parity.json`。

中性 `C4F16` 的 HLSL 位于 `src/Effects/VisualNovel`，可在 MagpieFX 或独立 EffectLab 中使用。转换器还可以在工作目录重建宽版和 DS 版。现有 EffectLab 的 `bilinear` 子命令会独立执行一个效果。实验为每个候选创建专用工作目录，用私有的同名文件和单独的编译缓存执行。

## 参考实现

RAVU Lite-AR R3 使用亮度梯度分桶和权重查找表完成 2× 重建，色度用低成本线性路径。上游将带抗振铃的版本推荐给锐边和细节较多的内容。实验直接运行已有的 Magpie HLSL 和 DDS。原始 bjin shader 适用 LGPLv3 或更新版本。Magpie 的生成版声明 GPLv3 或更新版本。 [固定 bjin 源码](https://github.com/bjin/mpv-prescalers/blob/b3f0a59d68f33b7162051ea5970a5169558f0ea2/gather/ravu-lite-ar-r3.hook) · [固定 Magpie 端口](https://github.com/Blinue/Magpie/blob/1a6f6c60cbd448b0e303e704f1225f0a4f3254ce/src/Effects/RAVU/RAVU_Lite_AR_R3.hlsl)

Shiandow / igv 的 SSimSuperRes 通过两个下采样通道、局部方差通道和最终修正，从缩放前后两张图中估计应补偿的对比度。固定 2× 端口使用配对的前置插值，在独立矩阵中测试原始和色度保真修正。上游文件适用 LGPLv3 或更新版本。 [固定 SSimSuperRes 源码](https://gist.github.com/igv/2364ffa6e81540f29cb7ab4c9bc05b6b/15d93440d0a24fc4b8770070be6a9fa2af6f200b) · [固定 2× 端口与实测](SSIM-SUPER-RES.md)

## 实测结果

7 种方法各处理 6 张清洁图和 5 张 CRF 34 解码图，共 77 帧。目标为合成素材的原始 2× 参考。表中为各区域的平均亮度 PSNR，抗锯齿文字独立统计。GPU 时间来自 Intel `8086:7D51` 的实际 D3D11 计算图，使用原生精度选择、8 次暖机和 3 个交替轮次，每轮 12 次。两种输入分别是 800×600 和 1280×720。时间戳区间覆盖一个效果的全部通道。

| 方法 | 清洁图立绘 dB | 清洁图文字 dB | CRF34 立绘 dB | CRF34 文字 dB | 800×600 GPU 中位数 | 720p GPU 中位数 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Bilinear | 36.88 | 28.34 | 34.41 | 27.72 |  |  |
| CuNNy 4x16 NVL | 44.03 | 31.31 | 35.87 | 29.45 | 14.82 ms | 24.96 ms |
| Anime4K Small | 41.03 | 30.00 | 35.68 | 28.94 | 5.86 ms | 11.11 ms |
| RAVU Lite-AR R3 | 40.84 | 30.10 | 35.56 | 29.02 | 0.26 ms | 0.53 ms |
| ArtCNN C4F16 | 44.15 | 30.94 | 35.78 | 29.17 | 8.35 ms | 17.73 ms |
| ArtCNN C4F16 DS | 42.16 | 30.58 | 36.39 | 29.35 | 8.72 ms | 17.49 ms |
| ArtCNN C4F32 | 45.04 | 31.58 | 35.83 | 29.37 | 72.06 ms | 137.98 ms |

`C4F16` 的清洁图立绘得分接近 CuNNy，在本机的两个尺寸上计算耗时分别低约 44% 和 29%。它适合进一步验证为手动选择的折中方案。`C4F16 DS` 在受控压缩素材上的立绘得分高约 0.52 dB，文字稍低。`C4F32` 的清洁立绘高约 1.01 dB，720p 的 138 ms 中位耗时限制了它在这台集显上的用途。RAVU 的 720p GPU 中位数约 0.53 ms，p95 为 1.23 ms，适合另作快速方案验证。它的清洁立绘与文字均低于 CuNNy。点阵文字单列的 2× 文本结果中，CuNNy 为 34.11 dB，ArtCNN C4F16 为 33.05 dB。

当前证据来自单个集显和合成素材，应用发布与实际串流需要独立测量。CuNNy 的已验证局部调度依赖其原版六通道计算图。ArtCNN 端口需要自己的依赖验证才能使用同类优化。原始数据、独立输入和输出哈希、对照图位于 `work/upscale-candidates-v1/matrix-native/`。GPU 时间戳位于 `work/upscale-candidates-v1/timing-native/upscale-time.json`。

## 对照 FSR EASU、NIS、CAS

取同一组视觉小说输入，直接运行 Magpie 中现成的 FSR 1 原版 EASU、NIS 带原版查找表以及 CAS 缩放模式。下表使用同一 clean 和 CRF34 组的全图画面与文字掩码 PSNR，取值越高越接近参考。时间一栏是单独批次的完整效果中位数，包含效果各 GPU 阶段。每个尺寸进行两组各 16 次，设备为同一 Intel `8086:7D51` 集显。原生时间戳从已上传的输入开始，WGC、编码和显示在范围之外。 [FSR 1 源码](https://github.com/GPUOpen-Effects/FidelityFX-FSR/blob/a21ffb8f6c13233ba336352bdff293894c706575/ffx-fsr/ffx_fsr1.h) [NVIDIA Image Scaling SDK](https://github.com/NVIDIAGameWorks/NVIDIAImageScaling) [AMD CAS 源码](https://github.com/GPUOpen-Effects/FidelityFX-CAS/blob/9fabcc9a2c45f958aff55ddfda337e74ef894b7f/ffx-cas/ffx_cas.h)

| 效果 | 清洁画面 / 文字 | CRF34 画面 / 文字 | 1600×1200 / 2560×1440 |
| --- | ---: | ---: | ---: |
| CuNNy 4x16 NVL | 44.03 / 31.31 dB | 35.87 / 29.45 dB | 13.67 / 25.23 ms |
| ArtCNN C4F16 | 44.15 / 30.94 dB | 35.78 / 29.17 dB | 见前一批次 |
| RAVU Lite-AR R3 | 40.84 / 30.10 dB | 35.56 / 29.02 dB | 0.42 / 0.47 ms |
| CAS 缩放 | 39.51 / 29.25 dB | 35.33 / 28.34 dB | 0.37 / 0.41 ms |
| FSR 1 EASU | 39.29 / 29.23 dB | 35.44 / 28.41 dB | 1.37 / 2.41 ms |
| NIS 缩放 | 37.42 / 29.23 dB | 34.72 / 28.58 dB | 1.17 / 1.54 ms |
| 双线性 | 36.88 / 28.33 dB | 见原始矩阵 | 未运行 |

RAVU 用接近 CAS 的时间，在两种输入条件下获得更高的文字和全画面分数。此轮结果支持继续把 RAVU 作为选用的低开销方案，CuNNy 仍是默认。 [逐图矩阵](../../work/spatial-upscalers-clean-codec-v1/upscale-candidates.json) [GPU 时间戳](../../work/spatial-upscalers-timed-v1/upscale-time.json)

## 较大模型的离线对照

`still_upscalers.py` 从固定发布压缩包读取 Real-ESRGAN AnimeVideoV3 x2 与 Real-CUGAN SE x2 conservative。压缩包大小和资产 ID 与 GitHub 官方发布 API 一致，两份旧版发布均未提供 SHA-256 或 Windows 签名，工具固定首次获取的压缩包 SHA-256 并记录实际执行文件与权重哈希。只解出指定的 x64 程序、`vcomp140.dll` 和两份模型文件。原始发布包和结果留在 E 盘工作目录，便携应用包仍只带已经集成的实时着色器。 [Real-ESRGAN 发布](https://github.com/xinntao/Real-ESRGAN/releases/tag/v0.2.5.0) · [Real-CUGAN 发布](https://github.com/nihui/realcugan-ncnn-vulkan/releases/tag/20220728)

| 方法 | 13 张图的立绘亮度 PSNR | 文字亮度 PSNR | 批处理墙钟 |
| --- | ---: | ---: | ---: |
| Bicubic | 37.52 dB | 30.98 dB |  |
| AnimeVideoV3 x2 | 38.67 dB | 31.68 dB | 7.36 s |
| Real-CUGAN SE x2 conservative | 33.51 dB | 28.43 dB | 5.72 s |

计时含启动、模型载入和 PNG 输入输出。工具自动选卡时只记录了可用设备，当前批处理未证明实际选用哪张显卡。该组数据衡量原始合成场景的像素保真度。两份模型均可复核，但这组 2× 结果未提供实时接入的性能依据。每个输出文件、选项和原始分数在 `work/offline-upscale-v1`。

## 复现

从仓库根目录运行。Python 需要 NumPy 和 Pillow。先下载固定上游的 `GLSL/ArtCNN_C4F16.glsl` 到 E 盘工作目录。也可下载同目录的 `ArtCNN_C4F32.glsl` 和 `ArtCNN_C4F16_DS.glsl`。转换器会在读取时检查文件身份。已有原始视觉小说素材可复用。可选的压缩测试验证已解码输入的 SHA，并核对两组测试的原始和高分辨率参考文件相同。

```powershell
python -B tools/upscale_research/convert_artcnn.py --model ArtCNN_C4F16 --glsl work/upscale-candidates-v1/artcnn/GLSL/ArtCNN_C4F16.glsl --out src/Effects/VisualNovel/ArtCNN_C4F16.hlsl --check
python -B tools/upscale_research/verify_artcnn.py --model ArtCNN_C4F16 --glsl work/upscale-candidates-v1/artcnn/GLSL/ArtCNN_C4F16.glsl --shader src/Effects/VisualNovel/ArtCNN_C4F16.hlsl --runner work/native-build-x64/EffectLab.exe --work work/upscale-candidates-v1/recheck-c4f16
```

`compare_upscalers.py` 的 `--generated` 指向宽版和 DS 版 HLSL。可用 `--candidates` 只运行本地已有的候选。`time_upscalers.py` 在对应的新工作目录记录 GPU 时间戳。合成素材及本地编解码结果不能代表所有游戏，也没有包含捕获、输入、窗口呈现或实时串流的耗时。
