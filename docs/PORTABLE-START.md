# VN Upscaler 隔离版

打开游戏，从开始菜单或 E 盘的「启动 VN Upscaler」打开程序。在主页点「开始放大」，在三秒内切到游戏。倒计时结束时，程序会放大最前面的游戏窗口。主页如显示快捷键，也可直接在游戏中按键。Windows 首次使用时会询问画面捕获权限。

在放大画面上点选游戏选项或滚动回看。把指针移到画面顶部中央可以打开工具栏、切换全屏、截图或停止放大。

默认使用 Anime4K。可以在「设置」调整画质与语言，所选画质会在下次开始放大时应用到所有游戏。桌面串流使用相同的启动流程。

## 安装和数据位置

本地开发候选要求 Windows 11 24H2 或更新版本、x64 和 NTFS。注册阶段验证可写卷，日常启动复核 Windows 运行身份和磁盘环境。安装文件和研发记录可保存在 E 盘。在符合条件的环境中，从完整解压目录执行 `Register-Player.ps1`，再从开始菜单打开。

使用 Windows 信任的签名包时，将配套的 `VnUpscaler.Identity.msix` 放在注册脚本旁边。此安装方式可以关闭开发人员模式。没有配套签名包的开发候选使用 Windows 松散包注册，需要开启开发人员模式。 [文件隔离的验证范围](docs/ARCHITECTURE.md)

主界面和渲染进程以 Windows AppContainer 的 app silo 运行。启动和鼠标协助进程使用当前 Windows 用户权限。放大画面使用独立窗口，程序设置、缓存和日志使用包的 `LocalState`。游戏继续管理自己的文件和存档。使用开始菜单入口启动完整程序。

- [使用说明](docs/VN-Upscaler.md)
- [UU 远程](docs/UU-REMOTE.md)
- [兼容性记录](docs/COMPATIBILITY.md)
- [Magpie 原理和本项目的实现](docs/ARCHITECTURE.md)

`BUILD-MANIFEST.json` 列出源码提交和各文件的 SHA-256。
