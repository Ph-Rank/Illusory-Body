# 本机输入到共享画面时序

测试源是项目自己绘制的 800×600 原创 GDI 场景，固定在后台，不激活。脚本只给它的确切窗口发送计时消息。源窗口收到消息后改变一块标记颜色，并记录派发和 GDI 提交的同一 QPC 时钟。独立进程在 1440×1080 的放大共享纹理读取 1 像素，核对序号和画面后记录第三段时间。所有序号按次序出现，测试前后保留无关的前台窗口和系统指针位置。

在本机 Intel 集显、60 Hz 显示、WGC、效果上限 60 帧的条件下，默认全量 CuNNy 交替使用两次轮询和两次到帧唤醒，每组 32 个颜色标记。每组使用相同的伪随机时序，共记录 192 个实测事件。p95 取每组第 31 个排序值。

| 放大和读取 | 组内中位数 | 组内 p95 | 读取线程等待次数 |
| --- | ---: | ---: | ---: |
| CuNNy，轮询 | 51.97、51.35 ms | 65.16、62.60 ms | 472、475 |
| CuNNy，到帧事件 | 46.23、46.64 ms | 51.46、53.56 ms | 84、84 |
| RAVU 背景 + CuNNy 对白，到帧事件 | 34.78 ms | 54.88 ms | 83 |
| Lanczos，到帧事件 | 33.65 ms | 42.79 ms | 84 |

消息派发到 GDI 提交的中位必须单独解释。剩余时间同时包含桌面合成、WGC、处理、与独立进程共享以及读回。其中等待次数只是试验接收端循环走入等待分支的次数，包含静置和纹理尚未可用期间。OBS 按自己的视频时钟接收纹理，表中的差值仅适用于这个主动等待的接收端。物理鼠标、编码、网络和客户端输出在本次计时范围之外。 [原始时序](../../work/input-to-texture-rdrl5g0r/result.json)

共享描述文件保持 v1。支持该功能的写入端使用与纹理同用户、同 Windows 会话的自动复位 `_Ready` 事件，只在写入后发信号。读取端始终通过原有 D3D11 键控互斥保护资源。事件是唤醒提示，旧版写入及读取端可继续轮询。 [Windows 事件对象](https://learn.microsoft.com/en-us/windows/win32/sync/event-objects)

从仓库根目录运行。三个二进制都由当前项目构建。

```powershell
python -B tools/StreamProbe/input_to_texture.py --scaler 'artifacts/native-gpu-inventory-x64/VnUpscaler.exe' --fixture 'artifacts/input-timing-tools/VnEngineFixture.exe' --reader 'artifacts/input-timing-tools-v2/SharedTextureCheck.exe' --gpu min-power --case cunny:poll --case cunny:event --case cunny:event --case cunny:poll --case hybrid:event --case lanczos:event --samples 32
```
