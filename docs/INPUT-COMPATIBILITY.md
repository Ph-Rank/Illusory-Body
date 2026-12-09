# 按作品检查鼠标兼容性

隔离版在放大画面上接收点击和滚轮，再按游戏当前绘图区域换算物理坐标。游戏窗口保持在原位置。游戏已占满全屏且两边坐标完全一致时，由 Windows 直接将鼠标、触笔和触摸交给游戏。核对结果时同时检查游戏收到的坐标、游戏查询的光标位置和实际选中的项目。跨设备 UU 和具体作品还需要各自的端到端测试。

## 前期输入实验与复测


用作品自己的窗口先操作一次，记下目标、预期动作和画面反馈。打开 VN Upscaler，点击「开始放大」，在三秒内将游戏切到前台再试一次。串流时可在接收端重复相同操作。适合复测的动作包括打开回看、选项菜单和拖动音量滑块。

| 动作 | 核对方式 |
| --- | --- |
| 单击 | 在画面中心和四角各点一次，确认命中对应的控件。全屏黑边和窗口边框的点击应保持作品状态。 |
| 右键 | 打开作品支持的菜单或回看，按原作规定的方式关闭，再确认正文仍可点击。 |
| 滚轮 | 在同一控件上各滚一格，分别确认向上和向下。若作品本身用滚轮开启历史，检查回到正文的路径。 |
| 双击 | 在支持双击的控件上连续点两次。对只能逐句推进的场景，按原生窗口的行为核对推进句数。 |
| 拖动 | 在有滑块或拖动控件的地方按住，缓慢跨过几个可见刻度，放开后再移动鼠标。确认拖动期间位置连续，放开后停止跟随。 |
| 对话框 | 打开游戏自己的独立对话框，点其中的取消或返回。核对被遮挡的作品区域保持原样，关闭后能继续操作。 |

默认增强层和游戏使用同一组屏幕坐标。对照时也可查看指针悬停反馈、滚轮目标和松开位置。以下开发记录比较了早期的鼠标消息映射与 Windows 的原生投递。已复现的 Ren’Py、KirikiriZ 和 ONScripter 差异见兼容记录。[引擎和串流兼容记录](COMPATIBILITY.md)

拖动过程中，如果引擎把渲染子窗移出已选窗口，映射会结束这次拖动。原创对照中，迁出的子窗收到的映射事件从三次降为零，鼠标移动继续交给原来的窗口。同一个根窗口内调整子窗层级时，拖动和抬起都能继续投递。同时按住左右键时，迁出的子窗不会收到迟到的抬起事件，接下来的独立右键按下只含右键标志。六次只读采样显示，前台线程的活动窗口和键盘焦点控件都保持一致。 [变更前记录](../work/input-reparent-probe/baseline-20261201-155434-88696.log) · [双键与焦点复测](../work/input-reparent-probe/multi-source/reparent-and-focus.log)

编码画面坐标入口通过了独立 Win32 窗口测试。空闲时点黑边不投递输入，按住左右键期间改变画面矩形和源窗口大小，移动与两次抬起继续按更新后的区域投递。拖出右边缘时位置限制在画面边界，滚轮保留带符号的屏幕坐标。每次调用都维持 Windows 的鼠标捕获和焦点状态。 [坐标入口测试](../work/input-source-point/local-and-remote.log)

在 200% DPI 的桌面上，400×300 逻辑像素的旧式子窗实际占 800×600 个物理像素。本机预览映射通过左键测试，编码画面坐标入口通过右键测试，两种入口都准确投递了拖动和滚轮。 [两种入口的 DPI 复测](../work/input-legacy-source-point/result.log)

Windows 的消息队列只能确认投递。屏幕外的两个原创 GDI 窗口使用相同的程序和三组坐标，分别读取消息坐标和物理光标坐标。两次实验的九条消息都成功入队，两个窗口收到的按钮目标都是第 1、5、9 格。读取消息坐标时，场景推进三句；读取物理光标时，三个应用内目标都为空，场景保持原句。焦点和宿主光标全程未变。引擎原本的动画也可能自行更新画面，仅观察像素变化无法给鼠标动作确认。 [微软 PostMessageW 文档](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-postmessagew) · [投递与剧情推进的对照数据](../work/fixtures/input-delivery-p2wf74nh/result.json)

按作品验证时，先把按钮、滚轮和拖动标为待验证，再分别记录实际反馈。用户可在已选作品的菜单或回看中执行可撤销动作，在确认反馈后为当前窗口保存相应的鼠标模式。进程的权限、窗口启用状态和坐标只帮助定位投递问题。Raw Input 注册查询的范围是调用方进程，无从判断其他窗口是否正在通过设备输入操作；自动发送悬停也可能改变作品状态。自带测试场景可以额外报告操作结果，用来区分已投递的消息和已执行的动作。 [微软 Raw Input 注册查询文档](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getregisteredrawinputdevices)

使用 SDL 3.4.22 原始鼠标路径的相对模式，需要实际的设备输入并由游戏自己的键盘焦点窗口接收。Windows 源码中启用原始鼠标后，普通窗口移动和按钮消息不会生成对应的 SDL 事件。使用相对鼠标的章节或小游戏，应单独验证串流主机的设备输入链路。 [SDL 相对模式入口](https://github.com/libsdl-org/SDL/blob/4efb4a0d95e8187a77f2574d197e6843e483c5bf/src/video/windows/SDL_windowsmouse.c#L699-L702) · [SDL 普通消息与原始输入](https://github.com/libsdl-org/SDL/blob/4efb4a0d95e8187a77f2574d197e6843e483c5bf/src/video/windows/SDL_windowsevents.c#L1452-L1510) · [SDL 原始输入焦点](https://github.com/libsdl-org/SDL/blob/4efb4a0d95e8187a77f2574d197e6843e483c5bf/src/video/windows/SDL_windowsevents.c#L581-L607)

本机映射能转发预览收到的 Win32 双击消息。GameStream 定向窗口实验目前把每次按下和抬起分别映射。测试中的原创 Win32 窗口专门通过双击打开条目。在相同位置连续收到两组按下和抬起时，窗口选中了条目，打开次数为零；让同一个映射入口处理明确的 `WM_LBUTTONDBLCLK` 时，条目打开一次。引擎自行识别的双击需按作品复测。 [微软双击消息说明](https://learn.microsoft.com/en-us/windows/win32/learnwin32/mouse-clicks) · [定向窗口对照](../work/host-dblclick-probe/result.log)

打开独立对话框禁用根窗口，或只禁用中间容器时，Windows 会同时禁用其后代。修复后的两个映射入口都清除原先的拖动状态，仍存活的子窗只收到取消和离开消息。对话框关闭后，迟到的抬起保持静默，新一轮点击正常工作。 [微软 EnableWindow 文档](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-enablewindow) · [修复前记录](../work/modal-input-probe/baseline/result.log) · [修复后记录](../work/modal-input-probe/production/local-and-remote.log)

如果启动时提示源窗口的完整性级别较高，当前版本会在开始采集前停止。同坐标和后台输出也使用这项检查。独立探针用非提权的原创窗口验证了 Windows 的消息限制。同完整性级别对照收到移动、按下、抬起三个事件，降低发送进程的完整性级别后，Windows 返回错误 5，窗口没有收到鼠标事件。探针全程保持宿主焦点和指针位置。 [微软 PostMessageW 文档](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-postmessagew) · [原生探针证据](../work/uipi-probe/uipi-20261201-152009-145180.log)

同一个原创窗口的独立 WGC 对照得到 256×192 画面，九个 RGB 测点均与原始图案逐值一致。在本机将采集进程的完整性级别降到 Low 后，Windows 在创建窗口采集对象时返回 `0x80070005`，该进程未取得画面。 [原始 WGC 对照](../work/uipi-probe/wgc-stage-20261201-153752-146444.log)

接收端复测时，先在实机窗口调整一次视频显示区域，从视频内容中心和四角重复点击，检查接收器边框、黑边和系统光标形状。缩放比例、捕获方式、显示器、更改前后的输入模式和发生偏移的动作，是复现报告最有用的信息。 [原创回归场景](../tools/fixtures/README.md)
