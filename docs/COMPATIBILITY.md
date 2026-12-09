# 引擎和串流兼容记录

隔离版用 Windows Graphics Capture 读取前台游戏的客户区。覆盖整页的文字、动画、地图和选单随整幅画面处理。可以从工具栏切换窗口、全屏和鼠标操作，Windows 将鼠标和键盘输入交给原游戏。 [隔离版使用说明](VN-Upscaler.md)

《兰斯 01》用零售版资源和 xsystem4 1.0.0 在独立 Windows 隔离副本中运行。鼠标直接点击 2272×1704 放大画面，进入读档菜单、选择第六页并返回标题，原游戏客户区始终为 2048×1536。原版 32 位可执行文件在这个隔离环境启动时收到 Windows 错误 623。开放运行时下，汉化版部分动态菜单文字显示乱码。移除副本后复核原安装的 202 个文件，大小、时间和 SHA-256 全部一致。[实测记录](../work/windowed-foreground-20261202/retail-rance-e82172f7bc8c/fixed-menu-observations.jsonl) · [xsystem4 上游](https://github.com/nunuhara/xsystem4)

Microsoft WebView2 的原创九宫格指令场景使用独立的浏览器绘制进程。放大器自动识别游戏画布，裁掉宿主窗口顶部 44 个物理像素的标题区。在原窗口和放大画面点击左上、中央与右下三项指令，浏览器均在对应位置收到按下、抬起和点击。[浏览器实测记录](../work/fixtures/registered-webview2-wtjph_8o/result.json)

同一场景还在浏览器画布上叠放了 Windows 原生按钮。点击放大后的按钮，在按钮内收到的坐标为 (54,19)，与点击原窗口一致。鼠标或单指按住时显示、隐藏按钮的四种情况下，松开均未触发新露出的指令。[原生按钮与网页指令实测](../work/fixtures/registered-webview2-gkz1daoc/result.json)

《Fate/stay night REMASTERED》Windows 零售版 1.1.127 已用独立的 Windows 隔离副本短测。正式注册的放大器显示了图层上部的英文正文，按回车后旧行变暗、新行出现。按 Esc 打开游戏菜单，点选左侧「返回标题」后看到了游戏的转场，随后回到序章。独立标题主菜单尚未验证。游戏原生全屏为 2880×1800，使用游戏自己的 Alt+Enter 后，原客户区为 1920×1080，放大窗口为 2560×1440。先关游戏、再关放大器，游戏单独重开时恢复了本次测试的初始全屏尺寸。临时副本与其 Windows 身份已回收，D 盘 34 个来源文件的 SHA-256、长度和修改时间均与测试前一致。

已在 xsystem4 1.0.0 的原创 AIN6 地图验证整页文字、跨格拖放、选中另一格、右键与滚轮。测试在 200% 系统缩放下核对了引擎收到的地图坐标、放大结果和游戏原窗口大小。图文和工程均由本项目制作。AliceSoft 对《兰斯10》的说明列有路线选择、队伍卡牌和战斗，这些操作是兼容性设计的参照。零售版仍需按版本验证。 [System 4 上游](https://github.com/nunuhara/xsystem4) · [《兰斯10》系统说明](https://www.alicesoft.com/rance10/system/index.html)

NScripter 3.07 使用作者发布的 Windows 引擎运行原创场景，分别在画面上部、中央和右下方处理文字与选项。安装版在 200% DPI 下完整捕获客户区，三个选择均在引擎内触发。按 F10 打开原生菜单时放大层退让，按 Esc 关闭菜单后继续使用同一放大窗口。Godot 4.7.2 的 Direct3D 12 场景也验证了三个分散的按钮。即便 Windows 的消息循环判据报告无响应，安装版仍能显示正常工作的游戏。 [NScripter 官方引擎](https://nscripter.com/nscripter/) · [Windows 对窗口响应状态的判定](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-ishungappwindow)

参考《装甲恶鬼村正》官方公布的显示尺寸，在 Ren’Py 8.6.2 中制作了 1024×768 的原创场景。中间 1024×576 显示插画，图内的左右两列竖排字和最底一行横排字叠在插画上。上下留白在指令界面出现时变成可点击控件。注册版保留了全部六处文字和界面区域，经过两轮显示与清除，三个按钮记录的游戏坐标分别为 (136, 36)、(512, 729)、(905, 729)。本项测试使用 Ren’Py 原生文字、按钮及渲染截图。 [Nitroplus 公布的显示规格](https://www.nitroplus.co.jp/game/18-muramasa/windows10.php)

作品的实际布局随版本变化。TYPE-MOON 明确列出初版《Fate/stay night》采用吉里吉里和 800×600 的 4:3 设计。《装甲恶鬼村正》Windows 10 版列出 1024×768 的显示规格和 1024×576 的宽幅游戏画面。早期《Muv-Luv》使用 rUGP 及 AGES 演出系统。兼容性记录分别列出引擎、布局和实际测试场景。 [TYPE-MOON 技术说明](https://mobile.typemoon.com/users/faq/FATE/) · [《村正》画面规格](https://www.nitroplus.co.jp/game/18-muramasa/windows10.php) · [âge 演出系统](https://muvluv.com/Muvluv/overview.htm)

## 前期引擎与输入实验


以下结果来自 E 盘开发候选。真实引擎使用独立原创场景，输入验证检查实际引擎目标激活。采样器对已确认身份的增强输出单独建立 WGC 会话，记录像素计数与采样哈希。

## 默认输入及开发对照

早期开发版比较了以下三条输入路径。隔离版统一采用 Windows 的原生鼠标投递。

| 模式 | 适用情况 | 实际输入路径 |
| --- | --- | --- |
| 原生鼠标 | 本地扩大窗口或全屏，游戏需要系统鼠标状态 | 使用 Magpie 原生映射。应用可以收到系统鼠标输入，放大时可能临时移动真实指针。 |
| 串流映射 | 需要扩大窗口或全屏，游戏接收带坐标的 Windows 鼠标消息 | 把输出内容区内的坐标换算为源窗口坐标。场景仍由前台源窗口接收键盘输入。 |
| 同坐标 | 游戏依赖系统光标位置，现有窗口大小适用 | 增强输出覆盖源区域，并由 Windows 在相同的桌面坐标向源窗口投递鼠标。 |

接收端如果对视频画面再做一次缩放，需要按视频矩形换算输入。独立测试覆盖外层黑边和内层视频矩形的组合。本页的输入结果是在宿主机用 Windows 消息或系统鼠标完成，跨设备的 Moonlight 等客户端交互需要对应链路的验证记录。

逐个作品检查右键、回看、滚轮、双击、拖动和模态窗口时，可以按同一组动作复测各模式。 [鼠标兼容性检查](INPUT-COMPATIBILITY.md)

## 真实引擎

| 引擎和渲染器 | 串流映射 | 同坐标 | 本机记录 |
| --- | --- | --- | --- |
| Ren’Py 8.6.2，SDL2/OpenGL，逻辑 800×600，物理 1600×1200 | WGC 获得 2880×1800 输出。发送移动、按下和抬起三组消息后，按钮激活 0/3。SDL 动作位置全为物理 drawable (678,606)，转换为逻辑 (339,303)，系统光标保持原位。 | Windows 命中原窗口，1、5、9 三个目标全部激活，1600×1200 输出的采样哈希随场景更新。 | [串流映射](../work/fixtures/renpy-capture-i_94ppxa/result.json) · [SDL 原始事件](../work/renpy-fixture/run-lhqiq4ea/events.jsonl) · [同坐标](../work/fixtures/renpy-capture-0k3nrp38/result.json) |
| KirikiriZ 1.4.0r2，x86 D3D9，客户区 800×600 | 三个目标全部激活。系统光标保持原位，2880×1800 输出的采样哈希变化。 | Windows 命中原窗口，三个目标全部激活，800×600 输出的采样哈希变化。 | [串流映射](../work/fixtures/kirikiri-capture-bu_i0lig/result.json) · [同坐标](../work/fixtures/kirikiri-capture-jxawhgeq/result.json) |
| Godot 4.7.2，Vulkan Forward+，客户区 800×600 | 三个目标全部激活。从 WGC 取得 2880×1800 输出，输入后采样变化。 | Windows 命中原窗口，三个目标全部激活，从 WGC 取得 800×600 输出，输入后采样变化。 | [串流映射](../work/fixtures/godot-vulkan-capture-2ukjpozv/result.json) · [同坐标](../work/fixtures/godot-vulkan-capture-lbaryslu/result.json) |
| Godot 4.7.2，OpenGL 3 Compatibility，客户区 800×600 | 三个目标全部激活。从 WGC 取得 2880×1800 输出，输入后采样变化。 | Windows 命中原窗口，三个目标全部激活，从 WGC 取得 800×600 输出，输入后采样变化。 | [串流映射](../work/fixtures/godot-opengl-capture-ky7_kqn8/result.json) · [同坐标](../work/fixtures/godot-opengl-capture-8fleti0m/result.json) |
| TyranoScript V603b，NW.js 0.121.0 / Chromium 158，WebGL 2 + ANGLE D3D11，CSS 800×600，物理客户区 1600×1200 | TyranoScript 的三个原生 `glink` 选择全部生效，2880×1800 WGC 输出变化。 | Windows 命中原 Chromium 窗口的内容子窗，三个选择全部生效，1596×1196 WGC 输出变化。 | [串流映射](../work/fixtures/tyrano-capture-h2wxjif_/result.json) · [同坐标](../work/fixtures/tyrano-capture-5_7t7rbu/result.json) |
| ONScripter 20230825 (2.96)，x86 与 x64，SDL 1.2.15 WinDIB，逻辑 800×600，物理 1600×1200 | 两种架构都得到 2880×1800 WGC 画面。三个鼠标事件的引擎坐标都正确，目标激活 0/3，宿主指针保持原位。 | 两种架构都命中原始 SDL 窗口，1、5、9 三个目标全部激活，1600×1200 输出采样随操作更新，鼠标恢复原位。 | [x86 串流映射](../work/fixtures/onscripter-capture-4taesjul/result.json) · [x86 同坐标](../work/fixtures/onscripter-capture-vmr2b2n5/result.json) · [x64 串流映射](../work/fixtures/onscripter-capture-6dx5d014/result.json) · [x64 同坐标](../work/fixtures/onscripter-capture-kovf8hqe/result.json) |
| Suika3 26.07.13 LTS，x64 StratoHAL，800×600 原生 `AppRender` 子窗 | 原场景未处于前台，交互探针在启动超分前停止。 | 等待可用的前台窗口条件。 | [后台 WGC 共享纹理通过](../work/fixtures/suika3-detached-vlk8l1rx/result.json) · [交互前置条件记录](../work/fixtures/suika3-capture-dr39kt0r/result.json) |
| Axmol 2.11.5，Cocos2d-x 后继引擎，x64 GLFW，原生 OpenGL 3.3 与 ANGLE GLES 3.0 / D3D11，客户区 800×600 | 前台串流映射待验收。 | 前台同坐标待验收。 | [原生 OpenGL](../work/fixtures/axmol-detached-3tvneln1/result.json) · [ANGLE D3D11](../work/fixtures/axmol-detached-odc7k5m0/result.json) |
| EasyRPG Player 0.8.1.1，x86 与 x64，硬件加速 SDL2，逻辑 320×240，物理客户区 640×480 | 前台串流映射待验收。 | 前台同坐标待验收。 | [x86 后台 WGC](../work/fixtures/easyrpg-x86-detached-3wtmnjq6/result.json) · [x64 后台 WGC](../work/fixtures/easyrpg-x64-detached-yfw4f52p/result.json) |
| RPG Maker MV Community CoreScript v1.3b，NW.js 0.121.0 / Chromium 158，Pixi 4.5.4 WebGL / ANGLE D3D11 与 Canvas 2D，逻辑 800×600，物理客户区 1600×1200 | 前台串流映射待验收。 | 前台同坐标待验收。 | [WebGL 后台 WGC](../work/fixtures/rpgmaker-mv-webgl-mvw3wg9x/result.json) · [Canvas 2D 后台 WGC](../work/fixtures/rpgmaker-mv-canvas-8gi4sfc7/result.json) |

Godot 日志分别确认实际驱动为 `vulkan` 和 `opengl3`。同坐标各轮记录了测试前光标位置和恢复后位置。Ren’Py 的 0/3 结果支持给该场景选择同坐标，也保留了 SDL 原始位置数据供定位。

ONScripter 两种架构均收到逻辑坐标 (160,120)、(400,300)、(640,480)。旧版 SDL 的 Win32 按钮处理从消息参数读取坐标，WinDIB 鼠标移动则独立轮询宿主指针。ONScripter 在移动事件里更新悬停目标，点击沿用该目标。这个组合解释了串流映射坐标准确仍无法选中按钮的结果。同坐标测试中，x86 与 x64 的全图 RGB 哈希都从 `5309ebfe4c5a61a5` 变为 `da3727056bff3a39`。 [SDL 按钮信息](https://github.com/ogapee/onscripter_win/blob/871735c11da8aa2a3244b74a6c1926a926d5170f/SDL-1.2.15/src/video/wincommon/SDL_sysevents.c#L435-L453) · [WinDIB 鼠标移动](https://github.com/ogapee/onscripter_win/blob/871735c11da8aa2a3244b74a6c1926a926d5170f/SDL-1.2.15/src/video/windib/SDL_dibevents.c#L326-L374) · [ONScripter 选择处理](https://github.com/ogapee/onscripter/blob/706b932a03277901fe11e10d41b2f31f2eac09b1/ONScripter_event.cpp#L464-L522)

Suika3 使用独立的 `AppMain` 和 `AppRender`，子窗控件 ID 为 0，采集从顶层窗口进入。上游 Win32 渲染器优先尝试 D3D12，实测进程加载 `d3d12.dll`、`d3d12core.dll`、`d3d11.dll` 和 `dxgi.dll`。在后台渲染测试中，探针将鼠标消息直接送入经 PID 验证的 `AppRender`，NovelML 在 (160,120)、(400,300)、(640,480) 激活 1、5、9。原始画面及三个选择在同一 1440×1080 GPU 共享纹理中各有独立的整帧 RGB 哈希，固定色块逐像素匹配原创场景。既有前台和宿主指针保持原样，关闭场景后纹理清空。 [渲染初始化](https://github.com/awemorris/suika3/blob/4d9d0f3961710734fdc59139d8f159ea6ed0918f/external/PlayfieldEngine/external/StratoHAL/src/d3drender.c#L51-L94) · [Win32 鼠标回调](https://github.com/awemorris/suika3/blob/4d9d0f3961710734fdc59139d8f159ea6ed0918f/external/PlayfieldEngine/external/StratoHAL/src/winmain.c#L969-L1036) · [复测步骤](../tools/fixtures/README.md#run-the-suika3-fixture)

Suika3 的三个后台采集对照均在超分启动前由引擎确认第 9 项已选中。WGC 的首个共享输出匹配第 9 项的已知色块和整帧 RGB 哈希，随后两次选择继续正确更新。强制 GDI 和 DwmSharedSurface 都成功创建 1440×1080 共享纹理，但各自 256 个采样中非黑像素均为 0，整帧 RGB 哈希均等于同尺寸全黑值 `d8b9f1a223dd3f25`。该窗口使用 WGC 可以采到独立渲染子窗的内容。 [WGC](../work/fixtures/suika3-detached-1nhnhybm/result.json) · [GDI](../work/fixtures/suika3-detached-xh5r9a4r/result.json) · [DWM](../work/fixtures/suika3-detached-_7i9_hkg/result.json)

Axmol 两个实际 GL 上下文分别报告 Intel Arc 的 OpenGL 3.3 和 ANGLE 的 OpenGL ES 3.0 / Direct3D 11。WGC 从 `GLFW30` 背景窗输出 1440×1080 共享纹理，初始画面和三个选择合计四个整帧 RGB 哈希在两种后端逐项一致。两次探针均保持原有前台窗口、宿主指针和共享纹理代，关闭后清理通过。 [Axmol 与 Cocos2d-x](https://github.com/axmolengine/axmol/wiki/Axmol-vs-Cocos2d%E2%80%90x) · [复测步骤](../tools/fixtures/README.md#build-the-axmol-fixture)

两个 Axmol 后端先收到移动到 (40,450) 的消息，再收到带有 (160,120) 坐标的按钮按下和抬起。引擎把抬起位置记录为最近一次移动的 (40,450)，场景未选中目标。每次按钮操作前送入对应的移动消息后，(160,120)、(400,300)、(640,480) 分别激活 1、5、9。鼠标映射验证应覆盖只有按钮坐标变化的接收端事件。 [Axmol 输入调度源码](https://github.com/axmolengine/axmol/blob/6c0dce6db4660feafe29dabb1ab3506ee76b0931/core/platform/RenderViewImpl.cpp#L1137-L1214) · [原生 OpenGL 事件](../work/fixtures/axmol-detached-3tvneln1/result.json) · [ANGLE 事件](../work/fixtures/axmol-detached-odc7k5m0/result.json)

串流映射现在会在目标窗口或目标坐标变化时先发送对应的移动消息。新映射器在独立 Win32 探针中只接收按钮事件，实际 Axmol 仍激活了 1、5、9，两种后端各自输出对应的共享纹理，宿主指针和焦点保持原样。常规输入测试同时检查同坐标省略重复移动、滚轮保留屏幕坐标，以及拖动期间保留已按下的按钮。 [映射器原生 OpenGL](../work/fixtures/axmol-detached-hmbdjedd/result.json) · [映射器 ANGLE D3D11](../work/fixtures/axmol-detached-l2k8sy5y/result.json) · [输入测试记录](../work/mapped-motion-tests/integrated-run.log)

EasyRPG 的后台测试将 Down 和 Return 直接送到各自按 PID 验证的 `SDL_app` 窗口。x86 与 x64 的引擎回放均记录六次预期输入，原生事件解释器依次进入三个选项分支。1440×1080 GPU 共享纹理中的三个分支色块逐像素匹配，两种架构的对应色块哈希一致。关闭场景会清空共享输出，过程中宿主指针和前台窗口保持原样。 [复测步骤](../tools/fixtures/README.md#run-the-easyrpg-fixture)

RPG Maker MV 的原创场景使用发布者提供的 MIT CoreScript、原生消息和选项窗口。两种 Pixi 模式都在 200% DPI 下从同一 Chromium 窗口结构采集，WGC 源为 1596×1196，共享输出为 1441×1080。探针把鼠标消息直接送到经 PID 验证的内容子窗，浏览器记录三组选项的预期坐标 (399,312)、(399,348)、(399,384) 以及 (60,350) 的右键取消。所有分支均由原生解释器执行，对应色块在两种模式下逐像素相同。关闭源窗口清空共享输出，宿主焦点和指针保持原样。 [CoreScript](https://github.com/rpgtkoolmv/corescript/tree/182e31449707ba7e406db0485c44c2a9d11e2dcd) · [复测步骤](../tools/fixtures/README.md#run-the-rpg-maker-mv-fixture)

RPG Maker MV 的带框缩窄测试保留同一个 Chromium 内容 HWND。内容顶边比父窗口客户区低 58 个物理像素。缩窄后，游戏画布在内容子窗内另有 76.5 CSS 像素的上黑边。WGC 从 1375×1080 切到 1026×1080 的新共享纹理。测试通过独立预览调用实际串流映射器，只送入按钮事件，映射器命中内容子窗，三个选项和右键取消都得到正确分支画面。第三项的中心点在物理 y≈1000，把整个子窗直接按 800×600 坐标拉伸会算出 y=1043，偏移超过半行。测试以画面中的实际选项位置为准，宿主焦点和指针保持原样。 [带框缩窄与映射记录](../work/fixtures/rpgmaker-mv-webgl-_bjznlck/result.json)

后台复测矩阵可以按需检查 Suika3、Axmol、EasyRPG 和 RPG Maker MV。用于实际复测的 `native-title-attachment-x64` 取得了 EasyRPG x86 三分支和 RPG Maker MV 带框缩窄后的正确画面。MV 测试还确认，源窗口关闭后，绑定的放大进程自动以退出码 0 结束并移除共享清单。同一候选下，Suika3 强制 GDI 再次产生精确的全黑像素哈希，矩阵记录为已观察到的后端限制。 [复测入口](../tools/fixtures/README.md#check-a-detached-compatibility-subset) · [EasyRPG x86](../work/fixtures/easyrpg-x86-detached-ty2daw_i/result.json) · [MV 复测矩阵](../work/fixtures/detached-matrix-gjinmui4/result.json) · [Suika3 GDI 复测矩阵](../work/fixtures/detached-matrix-_y4_1t6f/result.json)

| 测试候选 | SHA-256 |
| --- | --- |
| `native-next-x64`，Ren’Py 和 KirikiriZ 串流映射 | `5b601aad6cffdcc00b91bfbb38d66a6e2c527b7e1c825516c03236e1f7d69b8b` |
| `native-aligned-x64`，Ren’Py 和 KirikiriZ 同坐标 | `dfadab21209afe05833726ad8f9be57ae6fd4bfdd8b08f23bc3f3d3c57e692cb` |
| `native-crop-metrics-x64`，Godot 两种模式和子窗口裁剪 | `33ce94b2102c18e50ddcc3fff2c555f1a59e46caf00a5c49c9b67d18f4a38a34` |
| `native-live-viewport-x64`，TyranoScript 和 ONScripter 两种模式、动态裁剪和原引擎控件 | `6036d2b0f38f20f5e287299d59cdb12dc540d9136c0081f254f0f438393fc19a` |
| `native-detached-background-x64`，Suika3 后台 WGC 与传统后端、Axmol、EasyRPG 与 RPG Maker MV 后台 WGC | `833a7cdad2fc5429744ace43091693a6e51cc96ce099d4d456ba4baccfc23504` |
| `native-wgc-extent-x64`，RPG Maker MV 带框缩窄与纹理更新 | `1e3b5a4a2f311ee9139f05f2b0c72bd1e5c1e0d8ebf2452f0ce0bcdc3b4e9d80` |
| `native-title-attachment-x64`，EasyRPG x86、RPG Maker MV 带框缩窄、Suika3 GDI | `332e3799ccfc3a93f84c5de1ac501da812975955a23fda4706da3bb665f841bc` |

TyranoScript 基准使用无边框测试窗。两个进程都报告 Chromium 158.0.8127.90 和 WebGL 2，浏览器配置路径位于各自 E 盘运行目录。首次带框记录的 Win32 客户区比网页内容高约 57 个物理像素。如果按整个客户区的比例点选，网页第一个测试点会落在按钮上方。 [带框首次记录](../work/fixtures/tyrano-capture-_6lf8i6o/result.json)

带框场景随后独立测得同进程的 `Chrome_RenderWidgetHostHWND #498`。内容顶边比父客户区低 58 像素，底边超出父客户区 1 像素。以内容位置投影时，保留整个窗口的串流映射也能命中三个选择。从正常面板选择浏览器内容、保存并重启后，应用恢复该类名和控件 ID，源裁剪与测得的可见子区 (641,275,2239,1474) 一致，三个选择继续命中，WGC 输出发生变化。 [整个窗口结果](../work/fixtures/tyrano-capture-i74h3g5g/result.json) · [子区域配置验收](../work/fixtures/tyrano-capture-2pq7v7h_/result.json) · [配置文件](../work/fixtures/tyrano-capture-2pq7v7h_/disposable-app/config/vn-profiles.json)

## 右键、滚轮与历史回看

这一组输入测试使用候选 `6036d2b0f38f20f5e287299d59cdb12dc540d9136c0081f254f0f438393fc19a`。原创场景在预期的逻辑坐标 (400,300) 接收右键、正向滚轮和反向滚轮，探针核对场景动作、引擎上报坐标与输出变化。

Ren’Py 两种模式都能触发右键菜单、打开回看与关闭回看，三步分别改变了输出。串流映射下三个动作的引擎坐标均为 (339,303)。同坐标下三个动作均为预期的 (400,300)。 [串流映射](../work/fixtures/renpy-capture-x4f57t6e/result.json) · [同坐标](../work/fixtures/renpy-capture-9fspzpvy/result.json)

Godot 的 Vulkan Forward+ 和 OpenGL 3 Compatibility 两条路径均通过串流映射。三个动作用的是预期坐标 (400,300)，各自改变了输出采样，实际光标位置保持一致。两轮均记录到一次右键抬起后的额外移动事件 (359,286)。本轮验证范围为按钮和滚轮动作。 [Vulkan 记录](../work/fixtures/godot-vulkan-capture-d4yl3cyt/result.json) · [OpenGL 记录](../work/fixtures/godot-opengl-capture-lpfph7k9/result.json)

Godot 的进一步探针读取了源窗口 GUI 线程的鼠标捕获状态。两个后端都在右键按下后取得鼠标捕获，按住移动到 (639,479) 和抬起均到达预期坐标。抬起时取消捕获，随后收到 (359,286) 的额外移动事件，物理光标仍为 (1318,858)。OpenGL 的控件探针记录到按住移动时进入 9 号控件，抬起约 27 毫秒后收到该额外移动并退出 9 号控件的悬停。 [Vulkan 捕获状态](../work/fixtures/godot-vulkan-capture-tu3_yzei/result.json) · [OpenGL 捕获状态](../work/fixtures/godot-opengl-capture-n0oeve74/result.json) · [悬停变化](../work/fixtures/godot-opengl-capture-zuvsbar5/result.json) · [Godot 的 Win32 处理](https://github.com/godotengine/godot/blob/4.7.2-stable/platform/windows/display_server_windows.cpp#L6554) · [GetGUIThreadInfo](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getguithreadinfo)

KirikiriZ 使用默认 DirectInput 滚轮时，串流映射打开了右键菜单，滚轮动作 0/2。同坐标模式下，右键和两个滚轮动作全部生效，原窗口三个动作都记录在预期的客户区坐标 (400,300)，每步输出采样都发生变化。 [默认串流映射](../work/fixtures/kirikiri-capture-0fqf2bbc/result.json) · [默认同坐标](../work/fixtures/kirikiri-capture-bvh8dy5f/result.json) · [KirikiriZ 滚轮选项](https://krkrz.github.io/docs/kirikiriz/j/contents/CommandLine.html)

KirikiriZ 的原创场景用 `-wheel=message` 启动时，串流映射下菜单、打开回看、关闭回看全部生效。右键客户区坐标为预期的 (400,300)，滚轮回调提供的则是对应屏幕坐标 (560,505)。所测版本的源码直接传递 `WM_MOUSEWHEEL` 的屏幕坐标，窗口模式下保持原值。需要按鼠标位置判断滚动目标的场景仍需核对坐标。 [动作记录](../work/fixtures/kirikiri-capture-abziuwsx/result.json) · [KirikiriZ 窗口消息](https://github.com/krkrz/krkrz/blob/80a0b9a3b3d6976362303cf8fb506cd9824bc8cd/environ/win32/TVPWindow.cpp#L76) · [KirikiriZ 滚轮处理](https://github.com/krkrz/krkrz/blob/80a0b9a3b3d6976362303cf8fb506cd9824bc8cd/environ/win32/WindowFormUnit.cpp#L1689) · [Win32 坐标定义](https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-mousewheel)

## 子窗口、裁剪和对话框

| 渲染场景 | 捕获和输入 | 结果 |
| --- | --- | --- |
| D3D11 子窗口 | WGC 源捕获，串流映射，800×600 子窗口裁剪 | 3/3 命中原子窗口，2880×1800 输出更新。[记录](../work/fixtures/child-d3d11-capture-141lb_y9/result.json) |
| x86 D3D9 子窗口 | WGC 源捕获，同坐标，800×600 子窗口裁剪 | 3/3 由 Windows 直接命中原子窗口，800×600 输出更新。采样一次空输出，重试获得变更帧。[记录](../work/fixtures/child-d3d9-capture-5ho3jldx/result.json) |
| DPI-unaware GDI 子窗口 | GDI 源捕获，串流映射，200% 显示缩放 | 800×600 逻辑视口对应 1600×1200 物理区域。3/3 命中原子窗口，2880×1800 输出更新。[记录](../work/fixtures/child-gdi-capture-89ffnvw9/result.json) |

三个场景的顶层窗口都能创建 WGC 项，实测子 HWND 单独创建时返回 `0x80070057`。裁剪继续捕获顶层窗口，物理源矩形与原渲染子窗口客户区一致。DPI-unaware 场景按左、上、右、下测得 96、120、48、48 个物理像素，Per-Monitor V2 的对应边距为 48、60、24、24。三个场景的测试对话框获得前台焦点，中心点命中对话框，底下被禁用的源场景收到的额外点击为 0 次。 [WGC 窗口 API](https://learn.microsoft.com/windows/win32/api/windows.graphics.capture.interop/nf-windows-graphics-capture-interop-igraphicscaptureiteminterop-createforwindow)

独立的子窗口识别探针通过了 Per-Monitor V2 与 DPI-unaware 两组测试。它按类名和正数控件 ID 的层级识别唯一可见子窗口，检查子窗口重建、父子裁剪和重复身份。 [Per-Monitor V2 记录](../work/child-viewport-tests/run-20261201-192921/per-monitor-v2.jsonl) · [DPI-unaware 记录](../work/child-viewport-tests/run-20261201-192921/legacy-dpi.jsonl)

独立监测探针在父客户区保持不变时发现了子窗口尺寸变化，也识别出同一子窗口身份重建后的 DPI 从 192 变为 96。销毁回调在处理队列时到达，本轮排队约 31 毫秒，此时旧 HWND 已失效。探针用模态窗口和可控时钟验证了裁剪保留策略，旧裁剪维持到对话框关闭，并在关闭后持续缺失 350 毫秒时发出降级状态。 [监测记录](../work/child-viewport-tests/run-20261201-192921/monitor.jsonl) · [WinEvent 回调](https://learn.microsoft.com/windows/win32/api/winuser/nf-winuser-setwineventhook)

正常设置面板通过保存与重启测试。配置里的子区域只有版本号和类名、控件 ID 路径。重启后自动选回相同区域，点开始后 3/3 命中，WGC 输出随操作更新。静态测试候选为 `1677278d40d6ce4a29c9d58dbfacf96cb276323510abe2f202b620146fb67642`。 [面板测试](../work/fixtures/child-d3d11-capture-tq5c_0ii/result.json) · [实际保存文件](../work/fixtures/child-d3d11-capture-tq5c_0ii/disposable-app/config/vn-profiles.json)

动态候选 `6036d2b0f38f20f5e287299d59cdb12dc540d9136c0081f254f0f438393fc19a` 跟随子窗口从 800×600 变为 704×536，父窗口物理位置保持一致。新裁剪成功捕获，三个新的目标坐标全部命中。220 毫秒内的 15 次采样都保留裁剪。子窗口持续隐藏时，输出停止，设置面板提示已保存的子区域不可用，此段采样出现全父窗口裁剪 0 次。显示子窗口后再次点开始，能恢复当前裁剪并命中中心目标。 [动态验收](../work/fixtures/child-d3d11-capture-49j8wiio/result.json) · [首轮脚本以全父窗口为预期的原始记录](../work/fixtures/child-d3d11-capture-olhqgimv/result.json)

## 捕获后端与窗口可用性

源窗口测试固定使用 `native-live-viewport-x64`，以正常设置面板明确指定捕获方法。源是 800×600 的原创 GDI 窗口，系统显示缩放为 200%。输出由另一条独立 WGC 会话采样。

| 窗口状态 | 强制 WGC 的实际行为 |
| --- | --- |
| 正常可见 | 正常出帧，变更对白后输出哈希改变。 [记录](../work/window-backend-probes/wgc-visible-5uhp3kjv/result.json) |
| 开始前隐藏或最小化 | 设置面板要求选择可见窗口，两种状态均未启动后端。 [隐藏](../work/window-backend-probes/wgc-hidden-start-w27qsy5a/result.json) · [最小化](../work/window-backend-probes/wgc-minimized-start-svwu4bqg/result.json) |
| 放大中隐藏或最小化 | 两种状态下旧预览均停止出现在窗口枚举中。恢复源窗口后自动重建 WGC，恢复后修改对白可取得新帧。 [隐藏](../work/window-backend-probes/wgc-hidden-after-lcdjh5bs/result.json) · [最小化](../work/window-backend-probes/wgc-minimized-after-kvmm5rq8/result.json) |

Windows 提供两种分层窗口绘制方式。统一透明度由系统重定向传统绘制，再按窗口透明度合成。逐像素透明度由源窗口直接提交预乘 BGRA，透明度也会参与 Windows 对窗口的命中测试。 [微软分层窗口文档](https://learn.microsoft.com/en-us/windows/win32/winmsg/window-features#layered-windows)

不透明的 GDI 窗口通过 DWM 共享表面捕获。统一透明度 `175/255` 的原创窗口通过强制 WGC、GDI 和 DWM 共享表面捕获，三个组合都取得有内容的输出并跟随场景更新。DWM 一轮中，源窗口桌面标记的三个测点均从 RGB (51,80,101) 改为 (148,93,65)，符合黑色背景上的指定透明度。 [不透明 DWM](../work/window-backend-probes/dwm-visible-gdi-opaque-14vsl7l7/result.json) · [统一透明度 WGC](../work/window-backend-probes/wgc-visible-oeuj1aaw/result.json) · [统一透明度 GDI](../work/window-backend-probes/gdi-visible-5p18vtic/result.json) · [统一透明度 DWM](../work/window-backend-probes/dwm-visible-gdi-uniform-xu_7rwrl/result.json)

逐像素透明场景提交不透明、`150/255` 半透明和全透明三个区域。在两个对白状态中，三个桌面测点都显示预期 RGB，透明角的命中落到场景自己的黑色背板。直接捕获该源窗口的独立 WGC 会话取得 800×600 的有效画面。强制 WGC 和自动模式都成功取得 2880×1800 放大输出，并随源场景变化。自动模式实际只使用了 WGC。强制 GDI 和 DWM 都在初始化阶段的重定向位图 `GetObject` 查询失败，设置面板报告捕获失败。早期测试的逐像素夹具未通过源像素对照，以这些复测记录为准。 [强制 WGC](../work/window-backend-probes/wgc-visible-gdi-per-pixel-nk4jkuht/result.json) · [自动](../work/window-backend-probes/auto-visible-gdi-per-pixel-zcj7upj0/result.json) · [强制 GDI](../work/window-backend-probes/gdi-visible-gdi-per-pixel-7uikhfgp/result.json) · [强制 DWM](../work/window-backend-probes/dwm-visible-gdi-per-pixel-ch6vrfem/result.json)

x86 DirectDraw 7 场景使用 `DDSCL_NORMAL` 和绑定源窗口的裁剪器在 800×600 客户区绘制。强制 WGC、GDI 和 DWM 都取得 2880×1800 的全屏放大输出，修改对白会改变采样哈希。WGC 一轮中，初始静止的两帧全图 RGB 哈希一致，播放背景动画时三帧哈希各异，暂停之后两帧再次一致。三个映射目标 1、5、9 全部命中，右键、正向滚轮和反向滚轮均到达客户端坐标 (400,300) 并更新画面。宿主指针保持 (1318,858)。本轮的 DirectDraw 源始终使用窗口模式。 [WGC 与输入](../work/window-backend-probes/wgc-visible-ddraw-opaque-qk98welb/result.json) · [GDI](../work/window-backend-probes/gdi-visible-ddraw-opaque-yyyehld2/result.json) · [DWM](../work/window-backend-probes/dwm-visible-ddraw-opaque-3genrg7k/result.json) · [微软 DirectDraw 窗口协作级别](https://learn.microsoft.com/en-us/windows/win32/api/ddraw/nf-ddraw-idirectdraw7-setcooperativelevel)

### WGC 弹窗与脏区

独立探针在 Windows 11 26H2 `26300.10075` 捕获 640×400 的原创顶层窗口，两次使用同一像素格式和 `ReportOnly`，分别关闭和启用 `IncludeSecondaryWindows`。启用后，`GW_OWNER` 指向主窗的弹窗及同进程无所有者的 `WS_POPUP` 都出现在帧内。普通无所有者的重叠窗口及单独进程的无所有者 `WS_POPUP` 在本组测试中未进入帧。弹窗横跨主窗右边和下边时，帧内容和纹理仍为 640×400，只有源范围内的部分出现。前台和系统光标保持原样。 [干净运行](../work/wgc-secondary/independent-popup.jsonl) · [版本和程序校验和](../work/wgc-secondary/environment.json) · [Microsoft API 说明](https://learn.microsoft.com/en-us/uwp/api/windows.graphics.capture.graphicscapturesession.includesecondarywindows?view=winrt-26100)

同一 36×26 主窗色块更新在六组布置中都能通过像素确认。关闭该属性时，WGC 报告 `(29,61,38,28)` 的局部脏区。启用后，六组都报告覆盖完整 640×400 的脏区，包括仅主窗可见的情况。上游 Win32CaptureSample 在 `ReportOnly` 下从完整帧读像素，并在 `ReportAndRender` 下仅复制脏区。本轮维持产品默认捕获设置。 [Win32CaptureSample v1.5.0 源码](https://github.com/robmikh/Win32CaptureSample/blob/0c07c6a0fa0fa2a3582b08f1bb08185c68135f87/Win32CaptureSample/SimpleCapture.cpp#L122-L149)

## 基础窗口和鼠标

| 测试 | 条件和结果 |
| --- | --- |
| GDI 原创测试窗 | 800×600，GDI 或 WGC 源捕获，串流映射全屏。九点命中，黑边输入被拒绝，22 个鼠标事件按预期到达，真实光标位置保持一致。 |
| GDI 原创测试窗，窗口化 | WGC 捕获输出，九点命中。 [记录](../work/stream-check-20261201-103854-89396) |
| DPI-unaware GDI | 200% DPI 下，逻辑坐标、物理坐标与落点一致。 [记录](../work/stream-check-20261201-103913-84556) |
| 真实系统滚轮 | 发送到放大输出的滚轮到达原格子中心一次。测试结束恢复真实指针位置。 [记录](../work/stream-check-20261201-104256-84704) |
| Win32 D3D9 原创测试窗 | WGC 捕获放大输出取得有色像素。 [记录](../work/fixture-output-probe/run-20261201-103751/d3d9-result.json) |

复现命令和运行时校验见[测试场景说明](../tools/fixtures/README.md)。正式游戏、其他 Windows 版本和手柄的覆盖仍需实测。
