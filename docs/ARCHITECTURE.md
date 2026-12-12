# 视觉小说超分的实现路线

## 隔离版的捕获与权限

Windows 在 AppContainer 内启动 WinUI 和 D3D11 渲染进程。播放器通过选定的窗口句柄创建 Windows Graphics Capture 对象，读取游戏客户区，将放大结果绘入自己的窗口。放大过程不改写游戏目录或存档。

游戏原窗口通常留在原位置。拖动放大窗口可能露出原窗口时，桌面组件先记录原窗口身份与分层属性，等待独立恢复进程就绪，再临时调节窗口透明度。放大结束或进程异常退出时，恢复前会核对进程、窗口和本次更改的标记，避免覆盖游戏随后设置的属性。无法安全隐藏时，播放器尝试用放大窗口覆盖原窗口。 [窗口管理](../src/Magpie.Core/ScalingWindow.cpp)

开始菜单通过普通用户权限的启动进程打开界面。放大期间，桌面输入组件和隔离播放器共同完成本地鼠标映射。播放器根据视口与前台窗口计算游戏像素，桌面组件复核窗口身份、物理位置和按键归属。组件只负责释放自己持有的按键。输入顺序和会话切换由[内核](KERNEL.md)维护，游戏无需安装插件。 [桌面输入组件](../src/Magpie.Core/VnPointerRelay.cpp)

窗口和全屏模式共用呈现进程。触屏、串流和本地鼠标走各自的输入路径。需要模拟输入的路径会使用清单中的 `inputInjectionBrokered` 等能力。切换期间，播放器按当前视口显示光标。系统隐藏指针时，游戏新设置的自定义光标有可能暂时读不到。设置、着色器缓存和日志写入包的 `LocalState`。 [应用清单](../src/VnUpscaler.Player/AppxManifest.xml) · [输入映射](../src/Magpie.Core/VnProjectedInput.cpp)

隔离界面和渲染进程的文件权限取决于 Windows 运行身份和文件系统。一次性 Windows 的 `26100.9974`、`26300.9457` 和 `26300.10075` 上，签名 AppSilo 在 NTFS 模拟存档上的覆写、追加、改时间、改名、删除和创建全部被拒绝，在 exFAT 上全部生效。本机同版本的早期 exFAT 测试得到了不同结果，交付以两台环境一致通过的 NTFS 为范围。 [本机令牌测试](../tools/StreamProbe/player_permissions.py) · [微软 Win32 应用隔离](https://learn.microsoft.com/en-us/windows/win32/secauthz/app-isolation-overview)

安装器以 Windows 11 24H2 为最低版本，允许其后续累积更新。它检查文件系统和访问控制能力，并在应用目录记录已验证的卷标识和盘符。播放器在启动时要求 Windows 提供 AppSilo 运行身份，在开始放大和运行期间复核卷记录，并确认 Windows 拒绝隔离进程请求卷根目录的写入权限。Windows 识别为光驱的只读设备可以挂载或弹出，无需重新安装。播放器也会重新检查隐藏 FAT32 启动卷是否出现用户挂载路径。 [卷检查实现](../src/VnUpscaler/PlayerVolumes.h) · [Windows 卷能力](https://learn.microsoft.com/en-us/windows/win32/fileio/obtaining-volume-information)

硬件渲染默认使用 Anime4K 去噪。窗口和全屏会在接通电源、显卡支持 FP16 且显存余量充足时，按捕获尺寸选择 Anime4K Denoise UL 或 VL。省电模式和较高输入尺寸使用常规模型。高画质链在需要重新采样时会按实际输出尺寸过滤像素，并限制边缘的过冲。Direct3D 回退到 WARP 软件渲染时，程序自动改用轻量的 Anime4K Small，再用 Bicubic 适配窗口。高画质链会抽取少量扫描线，寻找游戏画面里已有的双线性放大规律。匹配充分时，GPU 先恢复原采样的轮廓，再运行 Anime4K。与原采样对不上的区域保留当前画面，游戏原尺寸绘制的小字优先保留原有笔画。安装包提供对应的预编译着色器。播放时按效果源码、精度和参数核对缓存键，缓存不可用时现场编译。安装器会校验并复制这些缓存，播放器在自己的安装目录中只读加载。

## 应用架构与上游渲染代码

Illusory Body（早期名为 VN Upscaler）拥有自己的 WinUI 3 界面、原生播放器和输入映射。早期开发从 Magpie v0.13.0 的源码树起步。当前的原生播放器静态链接由本项目维护和扩展的 `Magpie.Core`。 [Magpie 源码基线](https://github.com/Blinue/Magpie/tree/1a6f6c60cbd448b0e303e704f1225f0a4f3254ce)

IB 针对两类问题优化。第一类是中日文对白、点阵字和立绘在放大后能否保真。第二类是放大画面到达接收端后，指针是否仍会落到相同的游戏位置。评估依据包含可运行的引擎样本、原生窗口命中、真实硬件渲染和编码，以及接收端解码。

## Magpie 的画面和鼠标路径

Magpie 从一个 Windows 窗口取得已合成的帧。捕获方式可用 Windows Graphics Capture、桌面复制、DWM 共享表面或 GDI，具体覆盖范围由窗口类型和 Windows 图形栈决定。效果由 MagpieFX 着色器定义，图像留在 D3D11 管线中按通道和分辨率逐级处理。独立呈现窗口显示结果，并在源画面变化时触发相应处理。游戏内部画面、对白和按钮到这一步通常已经合成在一张纹理里。 [Magpie 捕获方式](https://github.com/Blinue/Magpie/blob/v0.13.0/docs/Comparison%20of%20capture%20methods.md) · [D3D11 渲染实现](https://github.com/Blinue/Magpie/blob/v0.13.0/src/Magpie.Core/Renderer.cpp) · [MagpieFX 规范](https://github.com/Blinue/Magpie/blob/v0.13.0/docs/MagpieFX%20(EN).md)

原版的本机鼠标逻辑维护缩放窗口与源窗口的对应关系。桌面串流还经过接收画布、视频黑边、缩放窗口和真实游戏客户区。远程软件可能使用自己的指针模式，游戏也可能轮询 Windows/SDL 的当前光标位置。仅把 `WM_LBUTTONUP` 送到窗口，对依赖光标状态的引擎可能不足。我们的 Ren’Py 样本出现过消息到达且选项没有触发。同坐标模式保留 Windows 的输入投递，源窗口和增强画面使用同一物理客户区。 [Magpie 光标管理器](https://github.com/Blinue/Magpie/blob/v0.13.0/src/Magpie.Core/CursorManager.cpp) · [本项目的引擎输入证据](INPUT-COMPATIBILITY.md)

## 早期开发版的同坐标增强实验

自动适应屏幕时，程序记录原客户区的物理尺寸。首帧以后，只在这次由程序放大的完整窗口内异步抽查实际画面。它会检查原尺寸画布的右界、下界和新出现的空白区，覆盖左上对齐与居中两种布局。连续两次确认后，Windows 还原窗口，同坐标增强层跟随游戏继续显示。通常取一帧即可确认画布已扩大，淡入或疑似固定画布最多取三帧。常规游玩期间不会持续读回画面。

```mermaid
flowchart LR
    Game[游戏窗口] --> Capture[WGC 或兼容捕获]
    Capture --> Effects[D3D11 效果链]
    Capture --> Dialogue[逐帧笔画检测与合成]
    Effects --> Dialogue
    Dialogue --> Aligned[同坐标增强层]
    Aligned --> Desktop[Windows 桌面视频]
    Desktop --> Remote[UU 等桌面串流]
    Remote --> Mouse[Windows 原生输入]
    Mouse --> Game
    Dialogue --> Shared[后台 D3D11 共享纹理]
    Shared --> Consumer[OBS 或原生 Sunshine 实验]
```

| 目标 | 暂定实现 | 验证边界 |
| --- | --- | --- |
| 多引擎显示 | 从窗口或可配置子窗捕获，按完整路径、标题或窗口类保存配置 | 已运行 Ren’Py、KirikiriZ、Godot、TyranoScript、ONScripter、Suika3、Axmol、EasyRPG、RPG Maker MV 九类原创样本，附普通 Win32、DirectDraw 和透明窗口对照。 [覆盖记录](COMPATIBILITY.md) |
| UU 远程桌面 | 同坐标增强层，保留原生事件投递。可调整大小的游戏支持按原比例请求放大原窗 | 实际 Windows Desktop Duplication 读到了增强层。200% DPI 下可验证负坐标、裁剪、最小化恢复和模态窗口。UU 双端、移动设备和真实虚拟屏的行为继续以现场复测为准。 [UU 指南](UU-REMOTE.md) |
| 可控制的录制源和编码器 | 没有可见缩放窗口的共享纹理，发图和后台位置可通过独立接口读取 | OBS 使用真实纹理。实验 Sunshine 的 H.264、HEVC 和 AV1 在本机解码，配套坐标只在经过验证的源和纹理世代有效。 [共享坐标](SHARED-VIEWPORT.md) · [原生串流](../tools/sunshine_host_lab/README.md) |
| 低性能设备和不同字体 | GPU 按当前帧的连续笔画区分亮字和暗字，同尺寸优先保留原笔画，整数倍放大时可保留符合双色特征的点阵字。由程序调大的原窗可按调整前的尺寸运行放大模型 | 相同图像下，左右半场对照或区域参考误差能帮助选预设。具体效果随字形、游戏源尺寸、接收画布和编码变化。 [空间画质对照](../tools/upscale_research/README.md) · [移动画布对照](../tools/receiver_artcnn/MOBILE-ROUTES.md) |

## 对更现代方案的判断

**值得优先做的是端到端坐标和画质处理。** 宿主的原始图像、视频有效区域和接收画布应有可核对的位置关系。接收端有放大余量并且模型保持字形时，在解码后增强有实际价值。Windows Moonlight 的 ArtCNN 亮度计算只在两轴都超过 1.3 倍、输入分辨率与设备能力满足条件时启用。客户端叠加层随后绘制。对于已经编码进视频的黑边，接收端通常只能看到完整编码分辨率，因此可能没有 ArtCNN 的缩放余量。 [ArtCNN 上游](https://github.com/Artoriuz/ArtCNN) · [Windows 接收端实验](../tools/receiver_artcnn/README.md)

**对白处理的收益取决于字形和放大倍数。** 在两幅原创背景的对照里，保留两倍点阵字的笔画同时降低了本机和编码后的字形误差。两倍抗锯齿字沿用普通 CuNNy，输出逐像素一致。非整数倍时跳过点阵识别。按原尺寸增强时要求相邻区域有重复墨色，降低把视频噪声保留下来的机会。短字、低对比文字和近似文字的装饰都可能影响判断。[对白对照与适用范围](DIALOGUE-BENEFIT.md) · [等负载移动画布对照](../tools/receiver_artcnn/MOBILE-ROUTES.md)

**时序处理需要保住新出现的文字。** 在真实编码的逐字显示样本上，只根据对白区混合历史会让旧字形留在后续帧。再加解码亮度的运动判断，可以避免多数此类变化，静止文字收益仍小。当前默认保持空间处理。相同视频包体积下，AV1 在测试中能保留更多字形细节，与 H.264 相比，停留阶段的残余波动也更大。 [对白时序与硬件编码对照](../tools/receiver_artcnn/DIALOGUE-SEQUENCE.md)

**彩色对白需要同时看字芯和色边。** 真 4:4:4 能改善部分点阵字色边，低码率 H.264 样本的字芯亮度误差却上升。对同一 4:2:0 视频，在接收时用亮度引导恢复色边有小幅收益，可以维持原始码流，但尚不足以替代现有默认色度插值。 [色度与真彩](../tools/receiver_artcnn/CHROMA.md)

**固定尺寸游戏的字形先看原尺寸。** 两张原画和两种字体的 48 条 D3D11 对照中，原样 Lanczos 在八组输入中逐像素一致。放大后再缩回可以略微改善一部分压缩后的抗锯齿字，小号点阵则更容易损失笔画。 [原尺寸同坐标对照](../tools/upscale_research/EQUAL-SIZE.md)

**可控制编码器时，可先给对白分配码率。** 在相同 H.264 实际视频负载、小号点阵和 180 kbps 基准下，指定正确对白区域后，实验字形误差从 34.82 降到 17.42。错误区域比普通分配更差。接入时需要按源裁剪、编码黑边和实时纹理世代严格定位。 [对白编码实验](../tools/receiver_artcnn/ROI-DIALOGUE.md)

**引擎内集成适合能改渲染管线的单款游戏。** 引擎有条件在原分辨率独立绘制文字和 UI，还能给现代时域超分提供运动矢量、深度或曝光等数据。通用窗口捕获得到的是最终合成帧，因此本项目以空间算法、低开销帧更新和可撤销的文字保护为基础。对可改源码的单款作品，可以先保留原生高分辨率字形，再独立放大立绘和背景。 [AMD FSR 集成手册](https://gpuopen.com/manuals/fidelityfx_sdk/techniques/super-resolution-interpolation/) · [AMD 空间式 FSR 说明](https://gpuopen.com/fidelityfx-superresolution/)

初次复测可以用原作当前画面和 F8 选择的双线性作为对照。串流测试先确认实际游戏选择或翻页事件，再检查接收画质。阅读场景采用用户真实字体与低带宽录像复测，比在单张大图上看锐度更容易发现字形断笔、光晕、拖影和错误点击。
