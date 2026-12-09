# Moonlight 接收端的 ArtCNN 实验

新增补丁复用 Moonlight Qt 的 Vulkan 和 libplacebo 视频绘制路径。在解码亮度平面运行 Artoriuz 原版 ArtCNN C4F16，再经过原来的目标矩形、色度处理及客户端叠加层。默认仍使用 Moonlight 原路径。实验版在启动进程前设置 `MOONLIGHT_VN_ARTCNN=1`。实际亮度平面完成两倍重建后，日志才会出现 `VN ArtCNN C4F16 doubled decoded luma in Vulkan`。 [Moonlight Qt 固定源码](https://github.com/moonlight-stream/moonlight-qt/tree/990229fbb8bd31348adb773c1a3f0a624145cb1d) [原版权重与 MIT 许可](https://github.com/Artoriuz/ArtCNN/blob/0837e5326e710f49e2ab0a8d995da0708047442e/GLSL/ArtCNN_C4F16.glsl) [libplacebo 自定义着色器](https://libplacebo.org/custom-shaders/)

实验限制于支持该计算调度的 Windows Vulkan 设备、SDR YUV 输入、原亮度平面至多 921,600 像素且两轴都放大超过 1.3 倍。超分中间纹理也须符合设备限制。从固定 Qt 资源读取未经修改的原版 GLSL 并核对 SHA-256。发生模块载入失败、渲染错误或未得到双倍亮度平面时尝试 Lanczos，之后仍可沿用标准缩放。此实验沿用接收端已经修正的半开矩形鼠标边界以及真实解码尺寸通知。

用实际 libplacebo 387 Vulkan 的独立试验运行八个着色阶段。NVIDIA 与 Intel 都完成图像 A→B→A，黑边及本地叠加字节保持一致。在四个原创场景的 H.264 CRF34 样本中，抗锯齿字形的平均误差为 ArtCNN 36.89、Lanczos 46.23 和标准缩放 59.56，数值越低越接近参照图。不同色彩和编解码设置需要自己的取样。 [离屏原始矩阵和运行条件](../receiver_artcnn/README.md)

已上传的 720p 离屏帧放大到 1080p 时，从主机发起渲染到 GPU 完成，ArtCNN 中位／p95 为 NVIDIA 1.96／2.06 ms、Intel 9.02／9.74 ms。Lanczos 同口径为 0.25／0.27 ms 和 0.91／1.24 ms。每组 24 次，解码、上传、网络和呈现在范围之外。 [原始安静时段计时](../../work/receiver-artcnn/timing-quiet-v1/summary.json)

实机端到端试验使用独立构建的 Windows Sunshine 与 Windows Moonlight，在 127.0.0.1 使用真正的配对、协议及 H.264 视频。接收端运行于 Windows 200% DPI，并使用上述精确的 2× 亮度阶段。四种测试画面维持可识别，两个程序正常退出，所采样的前台与物理鼠标未变动。这一轮关闭输入，输入修复由独立的窗口和远端反馈试验覆盖。 [本机原生链路](../../work/sunshine-windows-host-artcnn-20261201-a/result.json) [鼠标实验](LOOPBACK.md)

```powershell
& .\tools\receiver_moonlight\BuildWindowsLoopback.ps1 -RunName 'artcnn-retest' -MouseReplay -ArtCnnShader 'E:\VN-Upscaler\work\upscale-candidates-v1\artcnn\GLSL\ArtCNN_C4F16.glsl'
```

经本机验证的实验接收端在 `E:\VN-Upscaler\work\moonlight-win-loopback-profile-artcnn-20261201-b`，可执行文件 SHA-256 `3ab8c7d554ac3a4353dc66f62618e7a03c21323f7dc3cace0538254fd9c798ca`。此构建接受实验指定的本机端点。正常局域网或远程设备使用需采用相应的普通便携构建并另作验证。

后续构建增加 **高级设置 → SDR 视频超分（实验）**。可选标准、Lanczos、ArtCNN。原来保存的 Lanczos 设置仍可读取。简体中文已编译进资源，离屏设置检查覆盖键盘选择、可访问名称和重新读取便携 INI。隔离 Windows 串流从 Qt INI 单独启用 ArtCNN，四幅颜色标记的最大 RGB 误差为 2，客户端和主机均主动退出。 [实际偏好串流证据](../../work/sunshine-windows-host-artcnn-ini-20261201-a/result.json)

普通便携 [构建说明](PORTABLE-ARTCNN.md) 同样包含该设置及鼠标几何修正。普通版可执行文件 SHA-256 为 `c5d0ed90b69d693efdd387d1ca92d502b21d771d77f2e4b6801ef47ff84d53a8`。便携 ZIP 位于 `E:\VN-Upscaler\artifacts\moonlight-artcnn-r1\VN-Moonlight-ArtCNN-6.2.0-x64.zip`，SHA-256 为 `62ee2c1786ffb43f1a10b4d440682a124c7d1416155a7022008c8d12a4e000f0`。1484 个归档项逐个核对，已扫描 x64 DLL 和正常及延迟导入。真实协议验证使用同一补丁的隔离客户端，普通便携程序本身保留 Moonlight 的网络行为与发现功能。
