# WinUI 主界面

从 Windows 开始菜单或 E 盘快捷方式启动。主界面使用系统 Mica，默认跟随 Windows 显示语言，支持简体中文、繁体中文、日语和英语。主页顶部的状态卡片提供开始、取消倒计时、停止放大和画质对比，倒计时以圆环和任务栏进度显示。倒计时结束后，程序读取前台窗口。主页下方可快速切换画质和画面大小，也能打开截图文件夹、OBS 说明和故障排查。「设置」页按放大、性能、外观与语言分组，列出 Anime4K、CuNNy、RAVU Lite 和 Pixel Coverage 及各自的适用场景。画质会自动保存，下次开始放大时对所有游戏生效。「帮助」页提供 OBS 显示器采集步骤、截图文件夹、常见问题和日志。首次使用由 Windows 询问画面捕获授权。 [隔离版操作](VN-Upscaler.md)

## 早期便携界面的设计记录


便携版的 `VnUpscaler.exe` 会打开 WinUI 3 主界面。界面借鉴 Magpie v0.13 的 WinUI 2 左侧导航和分组设置卡片，主页用于游戏放大，设置页提供应用选项。随包提供 WinUI 和 .NET 运行时。 [Magpie 导航源码](https://github.com/Blinue/Magpie/blob/v0.13.0/src/Magpie/RootPage.xaml) · [微软独立部署说明](https://learn.microsoft.com/windows/apps/package-and-deploy/unpackage-winui-app)

主窗口使用 Windows 11 为普通主窗口提供的标准云母 Mica Base。标题栏、导航和内容区共用这一系统背景。Windows 按照当前主题、窗口焦点和系统透明效果设置显示材质或纯色。 [微软云母材质说明](https://learn.microsoft.com/windows/apps/design/style/mica)

| 页面 | 可用操作 |
| --- | --- |
| 主页 | 选择游戏窗口和画质，点「开始放大」。 |
| 主页 → 游戏设置 | 保存当前游戏的设置。「画质」提供更多放大算法和画面对比。「画面来源」包含读取方式和裁剪。「窗口与性能」包含窗口大小、显卡和帧率。 |
| 设置 | 更改语言和主题，查看快捷键、日志，或向 OBS 发送画面。 |

首页提供「清晰（推荐）」和「轻量」。选中的其他画质也会显示在首页。程序根据放大倍数和实际字体决定是否保留原笔画。本机和桌面串流使用同一个「开始放大」。旧版手动对白预设按其基础算法载入，第一次打开旧配置时保留原文件。

界面偏好保存在便携目录的 `config/ui-preferences.json`，游戏设置仍读写原有 `config/vn-profiles.json`。从旧便携目录迁移游戏配置时，可将 `vn-profiles.json` 复制到新版的 `config` 目录。两套偏好各自保存。运行 `VnUpscaler.exe --classic --language zh-Hans` 可以直接打开经典面板。

WinUI 通过随它启动的本地引擎进程调用原有捕获、D3D11 渲染、输入和配置逻辑。控制消息走进程继承的两条管道。应用关闭时引擎清理当前放大或共享输出。文件选择对话框样式和窗口系统菜单随 Windows。

[使用说明和命令行](VN-Upscaler.md) · [UU 远程](UU-REMOTE.md) · [构建和打包](../tools/build/README.md)
