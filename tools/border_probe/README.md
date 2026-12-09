# 黑边草稿的边界

捕获区域框选里的 B 键读取当前 SDR 帧。已有原生算法把所有 RGB 通道都 ≤14 的连续整行或整列当作黑色候选，要求两侧都有足够宽的近对称暗带，邻接的实际像素明显变亮，帧内整体也要有足够的亮色证据。建议只会改草稿，接受前仍能手工移动边缘；没有建议时原草稿保留。

本工具直接编译并调用原生函数。19 个原创 BGRA 样本包含左右对称、非对称与单侧残留黑边、超宽画面、四周黑边、解码码值偏高、纯黑与淡出、边缘渐暗、暗纹理、彩色边框，以及可能在边缘的字幕和界面像素。带编码对照是实际 libx264 CRF34、8-bit BT.709 限幅 4:2:0 解码。负例预期保留整幅。

| 方法 | 可裁样本框到准确像素 | 可裁样本未给出 | 保留样本误给出框 |
| --- | ---: | ---: | ---: |
| 当前 B 草稿 | 2/8 | 6/8 | 4/11 |
| 要求边缘近中性、色值稳定且紧邻强分界，仍要求成对近对称 | 4/8 | 4/8 | 2/11 |
| 同样的边界检查，加可信内容宽高比精确约束 | 7/8 | 1/8 | 2/11 |

较严格的边界检查保住了有可见色调和结构的暗区。0–2 码值级别的装饰细节与解码噪声出现重叠，两种试验方法仍会误框。另一个误框是有意保留的纯黑画面边缘，它与真正的可裁黑边用例的整个 BGRA 帧以及名义内容比例完全相同。单帧像素和比例无法区分这两个用例。带有精确坐标的传输或引擎内容矩形会提供不同的信息。

实际编码对照的远端暗带解码后仍为 17。左侧第 126、127 列出现 12–21 码值与最大 5 码值的通道差，第 128 列才进入明亮内容。候选的安全检查在过渡处拒绝框选。提高容差可以覆盖这个样本，同时也容许更多真实暗区。宽高比从采集窗口形状猜测时没有独立证据。保留现有需要预览确认的草稿，用手工框选处理其余情况。本次试验版本留在工具目录。

## 复跑

在 Visual Studio 开发终端从项目根目录运行。生成的原始 BGRA 文件前 8 字节为小端宽、高，两者之后为逐行紧排的 8-bit BGRA。

~~~powershell
$repo = (Get-Location).Path
$probe = Join-Path $repo 'work/border-probe/rebuild'
New-Item -ItemType Directory $probe | Out-Null
Push-Location $probe
cl.exe /nologo /std:c++20 /EHsc /O2 /W4 /WX "/I$repo/src/VnUpscaler" "$repo/tools/border_probe/BorderProbe.cpp" "$repo/src/VnUpscaler/BlackBorders.cpp" /Fe:BorderProbe.exe
Pop-Location
python -B tools/border_probe/run_matrix.py --native "$probe/BorderProbe.exe" --work work/border-probe/replay --pyav work/codec-tools/pyav
~~~

若省略 PyAV，运行其余 18 个非编码样本。实测产物位于 work/border-probe/matrix-v2，包含每幅 PNG、实际 BGRA、MP4 对照、三个方法的矩形和全部哈希。
