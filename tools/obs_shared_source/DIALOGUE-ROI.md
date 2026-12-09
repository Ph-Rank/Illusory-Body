# 低码率下的对白编码优先级

这项对照用 OBS 33.0.3 的 `obs_encoder_add_roi` 给对白区域分配更多编码信息。NVENC 据优先级建立量化偏移图，x264 通过宏块量化偏移使用该区域。测试保留全部原始画面，在 1280×960、15 fps、BT.709 限幅 YUV420 下录制本地 MP4。四种编码都使用名义 550 kbit/s，表中另列去除音频与容器开销后的实际视频码率。 [OBS ROI 数据结构](https://github.com/obsproject/obs-studio/blob/f2aa9ce69caa7239ef26660b5889de4f53d9880e/libobs/obs-encoder.h) [NVENC ROI 实现](https://github.com/obsproject/obs-studio/blob/f2aa9ce69caa7239ef26660b5889de4f53d9880e/plugins/obs-nvenc/nvenc.c) [x264 ROI 实现](https://github.com/obsproject/obs-studio/blob/f2aa9ce69caa7239ef26660b5889de4f53d9880e/plugins/obs-x264/obs-x264.c)

六个原创场景包含细线 CJK、浅色与彩色对白和变化的背景。对白矩形占全画面的约四分之一。每段输出由独立 PyAV 解码，依据原画中的场景标记定位，逐场对照原图亮度。每种组合至少匹配 52 帧。不同场景等权。数值越低表示与原图越接近。

| 编码 | 正常 → 提高对白优先级 0.24，字心误差 | 字缘误差 | 对白外误差 | 实际 kbit/s |
| --- | ---: | ---: | ---: | ---: |
| NVENC H.264 | 26.01 → 12.67 | 20.69 → 11.69 | 8.88 → 10.09 | 553 → 567 |
| NVENC H.265 | 23.34 → 11.05 | 18.44 → 10.05 | 8.68 → 9.78 | 551 → 554 |
| NVENC AV1 | 20.87 → 14.00 | 19.22 → 13.90 | 8.52 → 8.72 | 628 → 640 |
| x264 H.264 | 21.34 → 10.36 | 19.41 → 10.73 | 8.22 → 9.15 | 581 → 569 |

H.264 的两次无优先级结果分别为 26.03 和 25.99。它在优先级 0.12 时字心误差为 16.64，对白外为 9.32。负优先级 −0.18 的字心误差升到 46.23，即便该短片的实际视频码率增加。此对照展示了编码预算分配对阅读的影响。结果针对固定矩形、低码率和这六个场景，尚无自动优先级或字幕识别的产品入口。 [11 段原始证据与汇总](../../work/encoder-roi-matrix-550-summary.json)

`dialogue_encoder_roi.py prepare` 生成经过散列校验的原始场景与字形掩码。`record` 使用 `SharedTextureCheck --fixture-sequence` 在受控本机 D3D11 设备提供这些帧，调用同一个 OBS 共享输入插件，完全无网络。可用 `summarize` 核验同一输入并复算表中数值。 [实验入口](dialogue_encoder_roi.py)
