# Illusory Body

面向视觉小说的 Windows 实时画面放大工具。打开游戏后，可以选择窗口放大或全屏放大。把鼠标移到放大画面的顶部中央，即可切换模式、截图或停止放大。

## 下载和启动

1. 前往 [Releases](https://github.com/Ph-Rank/Illusory-Body/releases)，下载文件名以 `-test-win-x64.zip` 结尾的 Windows 测试版。
2. 核对页面提供的 SHA-256。若 ZIP 的文件属性中显示「解除锁定」，勾选后将整个 ZIP 解压到 NTFS 磁盘。
3. 在 Windows 设置中开启「开发人员模式」，双击解压目录中的 `InstallAndStart.cmd`。之后也可以从开始菜单打开 Illusory Body。

测试版需要 Windows 11 24H2 或更新版本（x64）。选择放大方式后，三秒内切换到游戏。点击托盘里的 Illusory Body 图标可重新打开主窗口。

## 开发与许可

[构建说明](tools/build/README.md)涵盖原生程序、WinUI 前端与打包流程。此版本使用的构建提交记录在预发布页面及测试包的 `package/BUILD-MANIFEST.json`。

本项目基于 Blinue 及贡献者开发的 [Magpie](https://github.com/Blinue/Magpie)，依照 [GNU GPL v3](LICENSE) 提供。内置效果与第三方依赖保留各自的署名和许可。
