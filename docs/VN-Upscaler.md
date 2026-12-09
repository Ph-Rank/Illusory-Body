# VN Upscaler

VN Upscaler 是面向视觉小说的 Windows 放大原型。它沿用 Magpie v0.13.0 的 Windows 捕获、D3D11 效果链和呈现，在其上增加作品配置、源画面裁剪、自动对白保护和本机、串流共用的输入处理。源码保留 Magpie 的 GPLv3 许可和各上游着色器的署名。基线源码固定在 `1a6f6c60cbd448b0e303e704f1225f0a4f3254ce`。[Magpie v0.13.0](https://github.com/Blinue/Magpie/tree/v0.13.0)

[实现路线、开源选择和验证范围](ARCHITECTURE.md)

## 隔离版的日常使用

打开游戏，从开始菜单或 E 盘快捷方式启动 VN Upscaler。点「开始放大」，主页会收起，露出背后的游戏。三秒内也可以切到另一款游戏。倒计时结束时，程序放大当时的前台窗口。Windows 首次询问时允许捕获画面。

默认画质是 Anime4K。对白或菜单里的小字看不清时，可以试 CuNNy。放大后感觉卡顿，可以试 RAVU Lite。在「设置」中选择，程序会自动保存，并在下次开始放大时应用到所有游戏。

直接在放大画面中点选地图、选项或滚动回看。指针移到画面上沿中央会显示工具栏，可切换全屏、截图、固定工具栏或停止放大。[窗口与工具栏设计](WINDOWED-PLAYER.md)

像素地图、点阵角色和旧式战斗菜单可以使用「设置 → 画质 → Pixel Coverage」。桌面容得下两倍画面时，放大窗自动采用整数倍率，保留原来的方块和配色。拖动窗口边缘仍能自由调整，接近整数倍时会轻轻吸附。小屏幕上按可用空间放大，每个原像素按实际覆盖面积混色。

录制或直播时，在 OBS 的「来源」添加「显示器采集」，选择游戏所在的屏幕。回到游戏开始放大。只想保留游戏区域时，可用全屏放大，或在 OBS 预览中选中采集源，按住 Alt 拖动边缘裁到放大窗口的位置。采集区域内实际显示的内容都会录进去。在 OBS「设置 → 快捷键」设好开始和停止的按键后，就能回到游戏操作。 [OBS 显示器采集](https://obsproject.com/kb/display-capture-sources) · [OBS 裁剪说明](https://obsproject.com/kb/aspect-ratio-guide)

当前开发候选使用 Windows Graphics Capture，要求 Windows 11 24H2 或更新版本、x64 和 NTFS。E 盘保留源码、候选包和验证记录。安装时核对 Windows、可写卷和包文件，然后将运行文件放到当前用户的 NTFS 应用目录。Windows 注册的应用是日常启动入口。 [安装说明](PORTABLE-START.md) · [文件隔离](ARCHITECTURE.md) · [UU 远程](UU-REMOTE.md)

## R4 及以前的开发记录

以下命令、捕获后端和原窗口缩放记录早期实验，当前隔离版的日常操作见上节。

### 早期快速开始

在便携包解压目录运行 `VnUpscaler.exe`，从「主页」选择游戏，再点「开始放大」。默认画质「清晰（推荐）」使用 CuNNy 4×16 NVL。语言和主题可在「设置」即时切换。自动读取先尝试 Windows 图形捕获，若初始化失败或 8 秒内没有首帧，会尝试一次 GDI。游戏提供的黑屏和淡出会继续显示。其他读取方式在「主页 → 游戏设置 → 画面来源」。 [主界面和配置](WINUI.md)

| 快捷键 | 操作 |
| --- | --- |
| Alt+Shift+F8 | 在当前尺寸和位置切换所选预设与普通双线性插值 |
| Alt+Shift+F9 | 适应游戏所在屏幕，或停止放大 |
| Alt+Shift+F10 | 按游戏当前窗口大小增强，或停止放大 |

- 从「主页 → 游戏设置」点击「保存设置」可按游戏程序的完整路径保存。配置文件是程序目录中的 `config\vn-profiles.json`。
- 多部作品共用一个 `nw.exe` 等运行环境时，勾选「仅对当前窗口标题生效」。配置会同时匹配可执行文件、标题与窗口类。切换到其他标题会读取该标题自己的设置，或使用同一程序的默认配置。取消勾选并保存，可将当前设置改为程序默认并移除本标题的专用条目。
- 「框选画面」可排除工具栏和黑边。裁剪预览中按 B 可框出成对黑边。继续拖动调整，回车确认，重新开始放大后应用。若要扩展选区，先点「恢复完整画面」，再重新放大并框选。
- 在「窗口范围」中可选择窗口内独立的绘制子区域。保存时按子窗口类名和控件 ID 识别，重启后重新定位。渲染区短暂隐藏时会保留取景。持续找不到该区域时会停止放大，区域恢复后可重新开始放大。
- 程序可在整数倍放大时自动保留点阵字的方形笔画。普通抗锯齿字和非整数倍放大沿用所选算法。按原尺寸增强时，只在同一行反复出现相近墨色的笔画上优先保留原像素。[对白处理的画质对照](DIALOGUE-BENEFIT.md)
- 除默认模型，还提供 CuNNy Fast、FSRCNNX LineArt、Anime4K CNN Small 与 Lanczos。在同一目标尺寸下用 F8 对比。《兼容记录》和合成场景的对照数据分别记录。[CuNNy](https://github.com/funnyplanter/CuNNy) · [FSRCNNX](https://github.com/igv/FSRCNN-TensorFlow) · [Anime4K](https://github.com/bloc97/Anime4K)
- ArtCNN C4F16 是偏向立绘的折中预设，RAVU Lite-AR R3 可用于减少 GPU 开销。集显上的离屏对照显示 ArtCNN 的立绘得分接近 CuNNy，文字略低，RAVU 更快但损失更多细节。默认仍采用 CuNNy。[画质和耗时对照](../tools/upscale_research/README.md)
- 在「设置 → 性能」中可按名称选择放大用的显卡，也可以使用「自动」。下次开始放大时应用所选显卡。效果刷新上限控制图像处理节奏。录制和串流软件各自设置编码帧率。
- 默认按比例调大游戏窗口，观察实际画布有没有跟着变大。如果游戏只放大外窗，原尺寸画布留在左上角或中央，程序连续两次确认边界后会恢复原窗，继续增强。固定大小的窗口也采用原位增强。停止或关闭时会还原程序调整过的窗口，玩家手动移动过的位置会保留。

## 用于串流

在主机打开游戏，点击主页的「开始放大」，让游戏处在前台。本机鼠标和桌面串流共用游戏原来的点击位置。在 Windows 接收端使用时，将串流接收窗口置于前台即可。 [UU 使用与复测](UU-REMOTE.md)

增强层跟随原窗口的物理客户区，Windows 直接把点击投递给游戏。游戏弹出系统对话框时会暂时让出画面。桌面串流端看到的画面取决于它采集的显示屏和图层。 [引擎和串流兼容记录](COMPATIBILITY.md)

在 200% 系统缩放下，注册版已放大通过本机回环连接 Sunshine 的 Windows Moonlight 接收器。1280×720 接收画面放大到 2160×1215，十次画面状态的有效视频均从 x=270 延伸至 x=1889，左右黑边保留。进入鼠标操作后，测试程序向 Windows 发送绝对指针输入，九点选择、边缘拖动和滚轮均在主机的输入设备上得到确认。跨设备 UU 连接仍待实测。 [实验环境和复测流程](../tools/receiver_moonlight/LOOPBACK.md)

在「设置 → OBS 录制与直播」可以向 OBS 单独发送画面。本机 OBS 也可直接读取 GPU 纹理。使用 `--render-only 1920x1080` 与 `--share-texture` 时，游戏仍可正常在桌面打开，放大画面只交给共享纹理接收端。给出的宽高是容器尺寸，输出按照源的长宽比适配。例如 4:3 图像在 1920×1080 容器里发布 1440×1080 有效画面，OBS 再决定其摆放和背景。配合 `--window <窗口句柄>` 可以直接选择未最小化的后台窗口。Windows 图形捕获的系统提示由 Windows 控制。

用窗口句柄启动时，后台供图固定在该窗口，源关闭时自动退出。此模式关闭缩放热键，避免把当前前台窗口切进导出的画面。同一作品进程需要重建窗口时，使用 `--attach` 可以跟随替代窗口。

后台供图可以在支持该功能的 Windows 11 24H2 或更新版本上加 `--capture-popups`，把 Windows 视为同一应用的浮层纳入 WGC 画面。输出仍裁在所选源的边界内。这个开关只控制画面，视觉小说的弹窗交互由源窗口处理。已在自制样本验证同进程提示窗可见，一扇独立进程的提示窗保持排除。某些浮层会令 WGC 报告较大的变化区域，因此默认关闭。 [Microsoft GraphicsCaptureSession 文档](https://learn.microsoft.com/en-us/uwp/api/windows.graphics.capture.graphicscapturesession.includesecondarywindows?view=winrt-26100)

后台模式使用 Windows 图形捕获时，共享纹理未被读取期间会合并待处理画面。兼容的接收端读取后会通知缩放器及时发布最新画面。当前 OBS 实验模块和命令行检查工具都支持这条通知。

共享纹理还提供可选的到帧事件，读帧线程可以等到新画面再尝试读取。旧版接收端继续用原有轮询。单机测试从自制场景收到的窗口消息量到共享帧的单像素读回，默认 CuNNy 两次轮询中位约 51–52 ms，到帧唤醒约 46–47 ms。该时间包含测试场景更新、系统合成、放大和纹理读回。 [本机时序和脚本](../tools/StreamProbe/SHARED-LATENCY.md)

## 从启动器调用

用 `--attach` 指定游戏的完整可执行文件路径。助手在后台等待该作品的主窗口进入前台，加载作品配置，然后开始放大。如果同一游戏进程销毁旧主窗口，助手会等待它的新前台窗口，并保留作品配置。手动停止后可以用热键重新开始。助手随对应的游戏进程退出，显式命令行选项只覆盖本次运行的相应设置。

加上 `--render-only` 或显式选用 `--uu-remote` 时，助手会优先选中该作品的前台窗口，也可连接它唯一符合条件的后台窗口。遇到多个候选时会继续等待。旧窗口被销毁后，只跟随原进程的替代窗口。

多个作品共用一个 EXE 时，可用 `--attach-title '作品的完整标题'` 或 `--attach-class '窗口类名'` 进一步选择。可同时填写，两者均按实际值匹配，首尾空白忽略。首次选择和主窗口销毁后的替代选择都应用筛选。已经选定的同一 HWND 会继续供图。多扇窗口仍然同样符合时，后台继续等待唯一候选。

```powershell
& .\VnUpscaler.exe --attach 'E:\Games\ExampleNovel\Game.exe' --wait-seconds 30 --stream
```

首次等待和等待替代窗口的默认时限都是 25 秒，可指定 1 到 300 秒。退出码 5 表示在期限内未找到符合当前模式的窗口，退出码 6 表示找到窗口后启动或监控失败。记录在程序目录的 `logs\vn-upscaler.log`。

## 开发选项

开发时可传入前台窗口的 HWND。传入 `--hidden` 可隐藏控制面板。

```powershell
.\artifacts\native-x64\VnUpscaler.exe --window 123456 --stream --windowed --dialogue --crop '0.03,0.08,0.97,0.96'
```

- 输入模式接受 `--stream`、`--aligned` 或 `--native-mouse`。`--uu-remote` 是同坐标模式的别名。捕获选项有 `--wgc`、`--gdi`、`--dwm` 和 `--capture-auto`。显示模式接受 `--windowed` 和 `--fullscreen`，全屏可通过 `--display` 指定 Windows 显示器设备名。
- `--dialogue`、`--dialogue-bilinear`、`--bitmap-dialogue`、`--fast`、`--fsrcnnx-lineart`、`--anime4k-small`、`--artcnn`、`--ravu-lite` 和 `--lanczos` 选择效果。
- 当已知旧引擎先以最近邻放大了两倍，且目标尺寸刚好是捕获画面的 1.5 倍时，可以显式用 `--bitmap-grid 2 --dialogue-rect 0.1,0.68,0.9,0.93` 保留对白原始点阵的三倍像素。选框应只围住同一前景色和背景色的区域。相位默认 `0,0`，必要时用 `--bitmap-grid-phase 1,0` 等设置已知的源像素起点。`--bitmap-grid` 采用普通输出适配，每帧在 GPU 检查选框。尺寸、捕获类型或像素条件不满足时沿用完整普通 Fit。 [原始点阵验证](../tools/effective_bitmap/INTEGRATION.md)
- `--crop` 和 `--dialogue-rect` 的四个数依次是左、上、右、下，取值 0 到 1。对白框坐标以裁剪后的画面为基准。
- `--gpu min-power` 或 `--gpu high-performance` 选择优先显卡。给 OBS 等接收端供图时可以先运行 `--list-gpus 'E:\现有目录\adapters.tsv'`，在报告中找到目标显卡的 `LUID`，再用 `--gpu-luid '低位,高位'` 精确匹配。报告路径必须是新文件。精确匹配仅用于本次运行，显卡不可用时本次启动失败。显卡标识随系统运行环境变化。 [DXGI 显卡标识](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_4/nf-dxgi1_4-idxgifactory4-enumadapterbyluid)
- `--max-fps 0` 跟随屏幕刷新率，也可用整数指定效果刷新上限。
- 当前隔离版使用默认 CuNNy 画质时，显卡自动局部更新原画、文字笔画及合成结果，首次显示会绘制完整画面。其余画质正常进行整帧渲染。命令行实验另提供 `--partial-gpu` 和 `--partial`。前者支持指定的 CuNNy 或混合预设，后者使用 CPU 协调局部更新。混合预设仍逐帧更新 RAVU 背景和羽化合成。使用 `--measure` 可记录渲染阶段累计值。
- WGC 的 `--measure` 日志还会记录每帧从取出到渲染围栏完成的耗时分布。单列合成器提供的时间戳及其缺失、逆序和提前样本。从 OBS 编码到串流客户端显示的时间需由另一条链路测量。
- 实验参数 `--ravu-cunny-dialogue` 使用 RAVU 放大全画面，给 `--dialogue-rect` 指定的区域单独运行 CuNNy，再在边缘融合。若区域或着色器无法使用，继续发布普通 RAVU 画面。
- `--share-texture <新文件路径>` 为同一 Windows 用户、同一显卡的单个接收端发布有效画面。程序运行时持有描述文件，退出时系统自动删除。该接口可供 [本机 OBS 实验源](../tools/obs_shared_source/README.md) 使用。
- 选好游戏后，在「设置 → OBS 录制与直播」选择「画面大小」，点击「发送画面到 OBS…」并选择新的 `.vns` 文件。装有本项目来源插件的 OBS 可以读取该文件。缩放保持原画比例。勾选「同时发送窗口坐标」会在同目录尝试提供配套几何。点击「停止向 OBS 发送」或关闭游戏后会回收发布文件。
- 定向后台 WGC 可额外使用 `--share-viewport <新文件路径>`。该文件记录当前纹理、原游戏窗口身份、物理客户区以及裁剪在客户区中的位置，方便串流端把坐标送回原画面。读取方应先打开同一代纹理，再读取对应坐标。该参数只提供几何数据。独立子区、非 WGC 捕获和包含浮层的画面缺少当前版本认可的映射。 [坐标文件格式](SHARED-VIEWPORT.md)
- 已知源窗口使用不透明 scRGB 时，可以用 `--scrgb-white 80` 指定相对 SDR 参考白。默认曲线会为更亮的部位保留亮度层级，也可用 `--scrgb-curve clip` 直接裁切。该模式使用 WGC 的 FP16 帧池并向后续超分及串流输出 SDR，可选的整数白位范围为 40–1000 nits。带透明层的窗口可继续使用普通 WGC。 [色彩验证和适用范围](../tools/hdr_probe/README.md)

## 构建

使用 Visual Studio Build Tools 18、MSVC v145、Windows SDK 26100 和 Python 3.14。在项目根目录执行这些命令。

```powershell
python -m venv .\work\build-venv
$env:PIP_CACHE_DIR = (Join-Path $PWD 'work\pip-cache')
.\work\build-venv\Scripts\python.exe -m pip install conan==2.29.1
.\tools\build\Build-Dev.ps1
```

脚本将宿主程序和所需效果放到 `artifacts\native-x64`。依赖已恢复后可用 `-SkipDependencyRestore` 迭代。加 `-BuildEffectLab` 可同时构建合成场景中调用应用同一着色器管线的对照工具。详情见 [构建说明](../tools/build/README.md) 和 [开发记录](DEVELOPMENT-LOG.md)。
