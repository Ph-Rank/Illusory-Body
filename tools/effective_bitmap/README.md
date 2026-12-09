# 已放大点阵对白的实际整数网格

老引擎可能把原始字形先用最近邻放成 2×。当宿主正好把这张捕获纹理 Fit 到 1.5× 时，同一个作者像素可以占 3×3 个输出像素。条件涉及有效纹理尺寸、手工区域和网格相位。其余画面继续来自已经完成的普通 Fit。

实验只处理捕获与有效拟合宽、高都严格满足 3:2 的情况。手工区域向内收齐到完整的捕获 2×2 单元。应用裁剪偏移之后，单元的局部边界必须落在偶数像素坐标，才能映射成整数输出像素。奇数裁剪偏移在能补偿奇数全局相位时可通过。与目标尺寸差一个像素、部分单元、未经补偿的半像素相位均不触发写入。

当前帧在指定区域内须恰好存在两种 RGB8，且每个 2×2 单元的四个 RGB 必须逐码相同，两色至少有一通道相差 48。裁到 AA 或纹理的区域通常多于两色。已经被引擎准确复制的 AA 依然有多个色级，因此必须保留普通 Fit，仅检查重复网格不足以通过。空框、第三种颜色、一个 RGB 通道差 1、两色过于接近也不会写入捕获区域。每帧都检查，已确认的标题设置表示用户希望在该固定区域尝试。单色装饰仍可能拥有符合规则的两级采样，区域由用户框选。

## 验证

CPU 使用前一次原创文字/小人场景的 768×360 源图先精确复制成 1536×720。13 案例全部符合预期，四个通过的案例中，每个输出单元和独立作者源图的精确 3× 完全一致，其余输出 RGBA 也逐码一致。示例中把普通双三次画面和只替换已验证区域的版本上下对照。

D3D11 包含一个校验 compute pass 和一个写入 pass。第一遍按 2×2 单元检查 RGB，按工作组归约，再将失配、第二色界限与计数写到 4 个 uint。第二遍只在全区校验通过时对每格写 3×3。输出位置与普通 Fit 使用相同坐标。校验在同一 immediate context 按帧清零，输出先完成普通 Fit，阶段内没有 CPU Map、记录屏幕或像素读回。

WARP 1414:008C、Intel 8086:7D51、NVIDIA 10DE:2D18 都运行实际 D3D11 着色。每台设备各有 18 个 GPU 渲染、6 个几何弃权和 6 个时序补测，覆盖 BGRA8 与 RGBA8。时序补测在同一输入、输出和验证资源上先排好新内容、失配、恢复三个帧，再做测试读回。逐帧拿完整 RGBA 与独立渲染参考和区外哨兵比较。源 alpha 可在单元内逐像素变化。区域内输出 alpha 固定为 255，区域外保留本来逐像素的 alpha。时序和合成清晰度为离屏证据，应用呈现、玩家文字主观体验和显卡耗时需要另测。

## 复跑

~~~powershell
python -B tools/effective_bitmap/effective_bitmap.py --showcase work/glyph-patch/mixed-v2/clean-page.png --work work/effective-bitmap/replay

# 在 Visual Studio 开发终端运行。
$repo = (Get-Location).Path
$probe = Join-Path $repo 'work/effective-bitmap/rebuild'
New-Item -ItemType Directory $probe | Out-Null
Push-Location $probe
cl.exe /nologo /std:c++20 /EHsc /O2 /W4 /WX /DWIN32_LEAN_AND_MEAN /DNOMINMAX "$repo/tools/effective_bitmap/StageCheck.cpp" /Fe:StageCheck.exe /link d3d11.lib dxgi.lib d3dcompiler.lib
Pop-Location
& "$probe/StageCheck.exe" tools/effective_bitmap/EffectiveBitmap.hlsl warp
& "$probe/StageCheck.exe" tools/effective_bitmap/EffectiveBitmap.hlsl 0x8086
& "$probe/StageCheck.exe" tools/effective_bitmap/EffectiveBitmap.hlsl 0x10de
~~~

实测位于 work/effective-bitmap/cpu-v1 和 gpu-v2。工具及着色器采用 GPL-3.0-only。
