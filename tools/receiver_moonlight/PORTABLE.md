# VN Moonlight receiver experiment for Windows x64

This is a portable development build of Moonlight Qt 6.2.0. It includes the Windows Qt 6.11.1 runtime, official Moonlight v22 libraries, the app-local Visual C++ runtime and the controller mapping database. It starts with the experimental SDR Lanczos filter off. The option is **Advanced Settings** → **Upscale SDR video with Lanczos (Experimental)**. A stream must actually use Vulkan and enlarge SDR video for the filter to run. HDR, other rendering backends, and unavailable hardware use their upstream paths.

The launch batch file sets its current directory to this folder before starting Moonlight so that `portable.dat` redirects the profile here. The application keeps Moonlight's ordinary update, compatibility and discovery behavior. Use the separate two-endpoint test conditions when checking a network-isolated session.

## Verified for this bundle

- Full Windows x64 Release compilation and link, reproducible application of all five patches on the pinned source, and static checks of every bundled x64 executable and DLL. The PE check includes normal and delay imports. The current development host had all referenced Windows system DLLs plus the Vulkan loader. This does not measure other Windows versions or GPU drivers.
- Offline settings checks with the original QML and an isolated INI, GPU filtering with libplacebo, native H.264 decoding with the pinned FFmpeg libraries through both Vulkan Video and D3D11VA, and input geometry and button checks using SDL's dummy desktop. The package's normal Moonlight executable has not been launched. No host was contacted.
- `SHA256SUMS.txt` covers every staged file except itself. An intentional run may add portable settings and log files afterward.

## Source and provenance

The receiver is based on Moonlight Qt commit `990229fbb8bd31348adb773c1a3f0a624145cb1d`. The package contains the upstream main archive, its pinned submodule archives, and all five project patches. In `provenance/source-archives.json`, extract each archive at its stated relative location in a new source directory. Apply the patches in this order.

1. `moonlight-990229f-vn-lanczos.patch`
2. `moonlight-990229f-vn-settings.patch`
3. `moonlight-990229f-viewport-boundary.patch`
4. `moonlight-990229f-vn-windows-decode-order.patch`
5. `moonlight-990229f-live-mouse-aspect.patch`

Use the declared Qt 6.11.1 Windows x64 MSVC SDK and the official Moonlight v22 dependencies. Put the contents of `Windows-x64.zip` under `libs/windows` in that source directory. In a Visual Studio 2026 x64 developer prompt with the Qt tools on PATH, run `qmake <source>\moonlight-qt.pro` from a separate build directory and build the Release configuration using `nmake release` or Qt Jom. See the deployment logs and source receipts in `provenance`. [Moonlight build requirements](https://github.com/moonlight-stream/moonlight-qt/blob/990229fbb8bd31348adb773c1a3f0a624145cb1d/README.md#building) · [Official Moonlight v22 dependency release](https://github.com/moonlight-stream/moonlight-qt-deps/releases/tag/v22) · [Official Qt 6.11.1 Windows x64 archives](https://download.qt.io/online/qtsdkrepository/windows_x86/desktop/qt6_6111/qt6_6111_msvc2022_64/)

Moonlight's GPL notice is in `licenses/Moonlight-GPL-3.0.txt`. Other known bundled components have their own notices in `licenses`. Qt's component metadata and the official dependency source and recipe revisions are recorded under `provenance`. [Qt open source licensing](https://www.qt.io/licensing/open-source-lgpl-obligations) · [Microsoft runtime redistribution information](https://learn.microsoft.com/en-us/cpp/windows/redistributing-visual-cpp-files)

See `TWO-ENDPOINT-VALIDATION.md` for the conditions before checking actual streaming on two endpoints.
