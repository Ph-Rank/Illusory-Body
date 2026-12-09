# 接入现有点阵对白阶段

早期候选在 work/effective-bitmap/native-stage-proposal 下。baseline 保存接入前的三份 VnBitmapStage 文件，candidate 增加 InitializeEffective2x 和相同的离屏校验、写入着色器。现有 Initialize 接口与原着色器原样保留。现有 2×/3× 测试和新归组测试分别链接此候选，在 WARP、Intel、NVIDIA 三台设备上通过。结果位于 native-stage-proposal/results。

## 调用边界

1. 命令行用 --bitmap-grid 2 选择点阵对白和新网格，继续使用同一手工对白区域的半开归一化坐标。--bitmap-grid-phase 接受 0,0、1,0、0,1 或 1,1，默认 0,0。这些相位位相对当时的未裁剪 WGC 窗口素材。设置只应用于当次进程。普通实务仍可使用 --bitmap-dialogue 和原 Initialize。
2. 这个选择须保留普通 Fit。跳过 Renderer::_VnIntegerFit 的切换输出尺寸逻辑，该逻辑在符合既有全屏条件时会以捕获纹理宽高乘以 2 或 3。以实际 post-crop 输入和拟合纹理的宽高验证 3:2 比例。最终显示前须保持当前拟合纹理的一对一物理像素映射。
3. 复用 Renderer::_ConfigureVnBitmapStage 中现有的两段图与已验证 Bicubic 源检查。只有新选择使用 InitializeEffective2x。S_FALSE 或初始化失败沿现有普通 Fit 回退。每次源、裁剪、尺寸、区域或设备变动时重新构造阶段。过程继续在原 DrawAfterFullFit 接口消费当前捕获纹理。先完成 Art 和普通 Fit，再执行两次计算，随后交给现有发布同步。位图模式原有对局部重算和比较窗口的选择规则一并保留。

## 相位、裁剪和旋转

GPU 每帧重新检验每个 2×2 单元，两色条件和任一失配都在同帧返回普通 Fit。对 WGC 窗口，GraphicsCaptureFrameSource 用 _frameBox 向 _output 发出 CopySubresourceRegion，并提供该素材坐标中的 left/top。按 phase XOR offset 的最低位得出当前裁剪后的本地相位，只有偶数本地边界能映射到完整目标像素。裁剪变化后要使用当次重新配置的阶段。局部相位或当前帧颜色比对不通过时保持整个正常 Fit。

第一版只需要验证坐标契约的直立窗口素材。桌面复制在旋转的显示器上可交付未旋转表面、内部内容被转动，未经验证的纹理坐标无法直接复用持久相位。后续如果支持旋转，应先将来源旋转、轴翻转和裁剪原点换算到实际参与采样的坐标系，再验证本地相位。右角旋转保持方格形状，坐标正反向仍影响边界相位。独立显示映射同样需要保持物理格。 [Microsoft 桌面复制旋转说明](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/desktop-dup-api#rotating-the-desktop-image)

点阵块输出 alpha 与现有阶段一样固定为 255，区域外保持正常拟合。本路径可以先限在已知不透明的 SDR 窗口，显式 scRGB 和未知透明度场景沿正常 Fit。该资格由现有捕获和显示状态给出。

## 状态与性能

初始化成功仅表示尺寸、格式、相位和资源已就绪。帧的实际匹配状态是后端 GPU 中的四个整数。阶段不添加 CPU Map、GPU 结果轮询或对游戏的逐像素查询。预览文案可以说“已就绪。符合点阵网格的帧将保留整数像素”，实际效果通过同区域 A/B 查看。若未来需要显示帧级状态，可单独考虑低频异步计数，勿把读回放进渲染和鼠标路径。

## 原生验证

构建 artifacts/native-effective-bitmap-x64/VnUpscaler.exe，SHA-256 B663028CFF83F24C72369562F57A19DA30DEDF13A690DA32A2BE451EA6D9CC32。测试窗口用不激活的原生 Win32 显示原创点阵，WGC 捕获真实 320×240 客户区，无界面宿主拟合到 480×360 并发布 D3D11 共享纹理。前景和指针前后相同，全部测试进程退出，清理了共享清单。

- 网格模式的 ROI RGB 哈希 ac6f48d3fe3514e6 与独立作者像素 3× 一致，外部哈希与普通 Fit 一致。
- 在同一发布代、同一套 GPU 资源内交替送入清洁、单点失配、恢复画面。失配帧的全画面与相同源内容的普通 Fit 一致。恢复完整像素哈希。
- 错相位返回相同的普通 Fit，偶数裁剪得到 474×348 有效画面时保住原像素。奇数裁剪得到的 477×357，以及未裁剪的非整数 479×359 Fit，均逐像素保留正常路径。
- 六种非法或冲突的命令行形式在打开界面前以参数错误结束。

原始收据、候选日志和夹具身份位于 work/effective-bitmap/native-live-v1。真实链路覆盖后台 WGC 捕获和共享发布，离屏独立测试覆盖完整 RGBA。应用最后一步的物理屏幕呈现、主观阅读表现和耗时需单独测量。
