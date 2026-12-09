# Fixture build and capture tests

The native fixture renders an original 800×600 dialogue scene and a nine-point grid. GDI draws the backing bitmap into the window. D3D9 uploads the same bitmap and presents through its windowed blt swap chain. D3D11 uploads it and presents through a windowed DXGI flip chain. All three handle window resize and log their own input events. [DXGI flip model](https://learn.microsoft.com/windows/win32/direct3ddxgi/dxgi-flip-model)

## Build and exercise the fixture

Run from the checkout in PowerShell 7 with MSVC v145 and a Windows SDK.

~~~powershell
.\tools\fixtures\Build-Fixture.ps1 -Platform Both
.\tools\fixtures\Build-Fixture.ps1 -Platform Both -Smoke
~~~

The smoke tests spin up duration-bound windows in turn. They check process exit, an actual API presentation, expected source client dimensions, and target 5 for in-process window messages. For legacy GDI they check reported DPI 96. The Win32 pass also covers windowed DirectDraw 7. Each run writes new logs under work/fixtures. Those checks measure the fixture and its event instrumentation. The upscaler and streaming client need independent capture and input tests.

A typical direct launch from the checkout follows.

~~~powershell
.\work\fixtures\bin\VnEngineFixture.exe --renderer d3d9 --width 800 --height 600 --log E:\VN-Upscaler\work\fixtures\d3d9-manual.jsonl
~~~

Use work/fixtures/bin/Win32/VnEngineFixture.exe for an x86 source. The native renderer can be `gdi`, `ddraw`, `d3d9`, or `d3d11`. The DirectDraw renderer uses windowed DirectDraw 7 and the source HWND's clipper. Options include --legacy-dpi for an unaware window, --nvl for a full-page text view, --log-move, paired --x and --y, and --duration in seconds. Duration-bound runs open without activating and close on their own.

F1 switches between ADV and full-page text. F2 animates the background. Left click and Space advance the line. Right click opens the menu. Wheel up opens the backlog and wheel down returns to dialogue. The fixture logs the client and screen coordinates, source HWND and dimensions, and the physical desktop cursor where available. Its event target is a 1–9 grid index or 0 for a miss. The 3 × 3 grid centers are at 20%, 50%, and 80% in each axis. Input generated with --self-test has synthetic set to true. With --poll-cursor, input actions use the cursor position queried by the source. The trace records the message target, polled target and effective target.

Run `python -B tools/fixtures/check-input-delivery.py` after building the x64 fixture. It launches two offscreen, nonactivating copies of the staged GDI original and posts the same three left-click sequences. Both copies receive the three targets. The copy that uses message coordinates advances three lines, and the copy that reads the unchanged desktop pointer advances zero. The script accepts no target arguments and writes only under `work/fixtures/input-delivery-*`.

## Check Windows capture backends

Use `test-window-backends.py` with a native upscaler candidate and the `OutputCapture.vcxproj` sampler described below. It opens an isolated settings panel and chooses the explicit source capture backend. The output is then read by an independent WGC session that verifies a changed frame after a dialogue advance. Each run writes fixture events, application logs and `result.json` under `work/window-backend-probes`.

~~~powershell
python -B tools/fixtures/test-window-backends.py `
  --scaler-exe E:/VN-Upscaler/artifacts/native-live-viewport-x64/VnUpscaler.exe `
  --sampler-exe E:/VN-Upscaler/artifacts/stream-probe/OutputCapture.exe `
  --backend wgc --state minimized-after
~~~

`--backend` accepts `wgc`, `gdi`, `dwm` and `auto`. Use `--state` to choose `visible`, `hidden-start`, `minimized-start`, `hidden-after` or `minimized-after`. The `after` cases require the old preview to disappear while the source is unavailable and a fresh scene change to be captured after restoration. The report records whether restoration restarted automatically.

For a layered source, select `--surface uniform` or `--surface per-pixel` with the default GDI renderer. The native window submits either a constant alpha to `SetLayeredWindowAttributes` or real premultiplied BGRA pixels to `UpdateLayeredWindow`. Its own black backdrop makes three known marker points verifiable before the upscaler starts. The probe records these points only after confirming their owning window and checks both original scene states. It also samples WGC directly on the verified original source. Output hashes measure whether a usable, changing frame reaches the preview.

Use `--renderer ddraw --backend wgc --cadence --input-audit` with the Win32 fixture. Cadence reads dense frame hashes after the opening text settles, during movement and after stopping at the current animation phase. The input audit checks three mapped targets, the right-click menu, and both wheel actions. It verifies the original scene events, preview changes for menu and history, and physical cursor position.

To reproduce the direct Windows host's double-click behavior, use an x64 Visual Studio Developer PowerShell. The probe compiles the same host point adapter and shared mapper as the lab. Its only source HWND is an offscreen original scene with `CS_DBLCLKS`.

```powershell
New-Item -ItemType Directory -Path E:/VN-Upscaler/work/host-dblclick-probe -Force | Out-Null
Set-Location E:/VN-Upscaler/work/host-dblclick-probe
cl /nologo /std:c++20 /W4 /WX /EHsc /DWIN32_LEAN_AND_MEAN /DNOMINMAX /DMAGPIE_STREAMING_INPUT_STANDALONE /I E:/VN-Upscaler/src/Magpie.Core E:/VN-Upscaler/tools/InputTests/HostDoubleClickProbe.cpp E:/VN-Upscaler/tools/sunshine_host_lab/WindowPointer.cpp E:/VN-Upscaler/src/Magpie.Core/StreamingInput.cpp /Fe:HostDoubleClickProbe.exe /link User32.lib
.\HostDoubleClickProbe.exe
```

Two down/up packets select the item with zero opens. Supplying the Win32 double-click event to the shared mapper opens the item once. Both sequences preserve the existing foreground, keyboard focus, pointer and mouse capture.

## Inspect WGC secondary windows

Build `tools/fixtures/WgcSecondaryWindows.vcxproj` in Release x64 with the Windows 10.0.26100 SDK. The independent probe runs on Windows 11 24H2 or later, uses the exact HWND of its original no-activate window, and retains the existing foreground and cursor position. It samples five known-palette points in each WGC frame and records dimensions and dirty rectangles. The separate-process control is a second copy of the same fixture with its own popup. [Microsoft WGC property](https://learn.microsoft.com/en-us/uwp/api/windows.graphics.capture.graphicscapturesession.includesecondarywindows?view=winrt-26100) · [Pinned Win32CaptureSample](https://github.com/robmikh/Win32CaptureSample/tree/0c07c6a0fa0fa2a3582b08f1bb08185c68135f87)

~~~powershell
MSBuild .\tools\fixtures\WgcSecondaryWindows.vcxproj /p:Configuration=Release /p:Platform=x64
.\artifacts\wgc-secondary\WgcSecondaryWindows.exe > .\work\wgc-secondary\result.jsonl
~~~

Run with an existing foreground window and schedule the same desktop separately from other popup fixtures. On the E-drive lab, a suspended MSBuild tracking child recovered on a new build with `/p:TrackFileAccess=false /p:MultiProcessorCompilation=false`.

## Run the Ren’Py fixture

The fixture uses the official Ren’Py 8.6.2 Windows x64 runtime, which boots the original test scene under a real SDL and OpenGL stack. Download the pinned archive into work, then verify and prepare its runtime.

~~~powershell
New-Item -ItemType Directory -Path .\work\renpy-sdk -Force
curl.exe --location --fail --output .\work\renpy-sdk\renpy-8.6.2-sdk.zip https://renpy.org/dl/8.6.2/renpy-8.6.2-sdk.zip
python .\tools\fixtures\prepare-renpy.py
python .\tools\fixtures\run-renpy.py --lint
python .\tools\fixtures\run-renpy.py --duration 25
~~~

The SHA-256 pinned in prepare-renpy.py is the published ZIP asset digest. Preparation extracts the Windows runtime files and skips the optional NVIDIA driver profile helper. The runner supplies an isolated save path and creates a new work/renpy-fixture run directory. The JSON it prints identifies the process, trace and work directory. Use --wait if the launcher should wait for completion. The engine fixture logs SDL mouse and keyboard events separately from the nine real Ren’Py button activations. [Ren’Py 8.6.2 release](https://github.com/renpy/renpy/releases/tag/8.6.2.26112614) · [Ren’Py CLI](https://www.renpy.org/doc/html/cli.html)

## Run the KirikiriZ fixture

The fixture uses the upstream KirikiriZ 1.4.0r2 Win32 engine and an original 800×600 TJS scene. Its official Windows BasicDrawDevice presents with Direct3D 9. The x86 native GDI fixture covers the older software blit path. [KirikiriZ 1.4.0r2 release](https://github.com/krkrz/krkrz/releases/tag/1.4.0r2) · [Rendering changes from Kirikiri 2](https://krkrz.github.io/updatefromkr2.html)

~~~powershell
New-Item -ItemType Directory -Path .\work\kirikiri-sdk -Force
curl.exe --location --fail --output .\work\kirikiri-sdk\krkrz_20171225r2.7z https://github.com/krkrz/krkrz/releases/download/1.4.0r2/krkrz_20171225r2.7z
python .\tools\fixtures\run-kirikiri.py --prepare
python .\tools\fixtures\run-kirikiri.py --duration 25 --wait
~~~

Preparation verifies the archive's pinned SHA-256 and extracts only the engine binary and notices. The upstream release executable is unsigned. Each run creates a new work/kirikiri-fixture directory for the original scene, engine logs, and saves. The runner reports the process identity and UTF-16 engine console log path. Use --message-wheel to test Win32 wheel messages. The documented engine default uses DirectInput. [KirikiriZ command-line options](https://krkrz.github.io/docs/kirikiriz/j/contents/CommandLine.html)

## Run the Godot fixture

The original Halcyon Signal scene uses real Godot Control input and Button activation. The pinned Windows x64 4.7.2 engine can run the scene on Vulkan Forward+ or OpenGL 3 Compatibility. Preparation checks the SHA-256 published for the GitHub release asset and the project's published SHA-512. The runner redirects the engine's user data, caches, and logs into a new work/godot-fixture directory. [Godot 4.7.2 release](https://github.com/godotengine/godot-builds/releases/tag/4.7.2-stable) · [Godot command line](https://docs.godotengine.org/en/stable/tutorials/editor/command_line_tutorial.html)

~~~powershell
New-Item -ItemType Directory -Path .\work\godot-sdk -Force
$release = 'https://github.com/godotengine/godot-builds/releases/download/4.7.2-stable'
curl.exe --location --fail --output .\work\godot-sdk\Godot_v4.7.2-stable_win64.exe.zip "$release/Godot_v4.7.2-stable_win64.exe.zip"
curl.exe --location --fail --output .\work\godot-sdk\SHA512-SUMS.txt "$release/SHA512-SUMS.txt"
python .\tools\fixtures\run-godot.py --prepare
python .\tools\fixtures\run-godot.py --headless
python .\tools\fixtures\run-godot.py --driver vulkan --duration 20 --wait
~~~

Use --driver opengl for the same scene on Compatibility. Use --engine godot-vulkan or --engine godot-opengl in the capture runner. A capture pass requires the ready event to name the requested active driver, so an automatic fallback stays visible in the evidence. The headless run verifies scene initialization and tracing.

## Run the TyranoScript fixture

The original Signal Room scene uses TyranoScript V603b choice tags over an original WebGL2 background. Its portable NW.js 0.121.0 runtime runs Chromium 158. The runner verifies the official NW.js checksum and the pinned TyranoScript download bytes. The engine stays in local work directories. The project tracks the original scene and preparation code. [TyranoScript V603b](https://tyrano.jp/dl/v6) · [TyranoScript engine terms](https://github.com/ShikemokuMK/tyranoscript/blob/master/LICENCE.txt) · [NW.js 0.121.0](https://nwjs.io/blog/v0.121.0/)

~~~powershell
New-Item -ItemType Directory -Path .\work\tyrano-sdk, .\work\nwjs-sdk -Force
$nw = 'https://dl.nwjs.io/v0.121.0'
curl.exe --location --fail --output .\work\nwjs-sdk\SHASUMS256.txt "$nw/SHASUMS256.txt"
curl.exe --location --fail --output .\work\nwjs-sdk\nwjs-v0.121.0-win-x64.zip "$nw/nwjs-v0.121.0-win-x64.zip"
curl.exe --location --fail --output .\work\tyrano-sdk\tyranoscript_v603b.zip https://tyrano.jp/download/studio/tyranoscript_v603b.zip
python .\tools\fixtures\run-tyrano.py --prepare
python .\tools\fixtures\run-tyrano.py --duration 20 --wait
~~~

Every run gets its own NW.js user data directory under work/tyrano-fixture. The ready event reports the actual profile path, Chromium version, CSS viewport, and device-pixel ratio. Use --engine tyrano in the capture runner to verify the choice targets. Add --tyrano-native-frame to verify input against the measured Chromium content HWND within a framed window. Add --child-profile-ui in the framed case to verify the saved child selector and actual crop through the normal settings panel.

## Run the ONScripter fixture

The original scene runs on Ogapee ONScripter 20230825 with SDL 1.2.15 WinDIB. PowerShell 7, Python with Pillow, MSVC v145, and Windows SDK 10.0.26100 are required. The build helper verifies the pinned engine and library commits and stages all work on E. The launcher renders original scene assets with the local Segoe UI font and records actual engine button IDs and logical coordinates in `events.jsonl`.

~~~powershell
$runtime = .\tools\fixtures\Build-ONScripterFixtureRuntime.ps1 -Architecture x86 | Select-Object -Last 1
python -B .\tools\fixtures\test-capture.py `
  --scaler-exe E:/VN-Upscaler/artifacts/native-live-viewport-x64/VnUpscaler.exe `
  --sampler-exe E:/VN-Upscaler/artifacts/stream-probe/OutputCapture.exe `
  --engine onscripter --onscripter-runtime $runtime.Path --mode aligned --clicks
~~~

The x64 build uses the unmodified upstream sources. The x86 build prepares a new checkout, applies the supported static-library settings to its Win32 projects and keeps Windows API structures at their required packing inside the SDL header. Running `--mode stream` on either architecture reproduces valid capture and accurate button coordinates with no selected target because WinDIB polls the host pointer for hover. [Compatibility record](../../docs/COMPATIBILITY.md#真实引擎)

The inspected ONScripter-EN i686 releases route stdout and stderr through the Windows AppData known folder. This fixture uses a locally built Ogapee runtime with an E-only working directory and explicit SDL drivers. [Ogapee Windows build notes](https://ogapee.github.io/www/win/) · [SDL dependency bundle](https://github.com/ogapee/onscripter_win/tree/871735c11da8aa2a3244b74a6c1926a926d5170f)

## Run the Suika3 fixture

The original Lantern Yard scene uses NovelML choices and a Ray action trace in the portable Suika3 26.07.13 LTS Win64 runtime. Prepare the official executable and pinned technical configuration under `work`. The runner checks SHA-256 for both files before preparing the original scene, private saves, and generated assets on E. Python with Pillow and the Windows Segoe UI font are required. [Suika3 LTS release](https://github.com/awemorris/suika3/releases/tag/26.07.13) · [Pinned source](https://github.com/awemorris/suika3/tree/4d9d0f3961710734fdc59139d8f159ea6ed0918f)

~~~powershell
$sdk = 'work/suika3-sdk/runtime-26.07.13'
New-Item -ItemType Directory -Path $sdk -Force
curl.exe --location --fail --output "$sdk/suika3-win64.exe" 'https://github.com/awemorris/suika3/releases/download/26.07.13/suika3-win64.exe'
curl.exe --location --fail --output "$sdk/template-config.ini" 'https://raw.githubusercontent.com/awemorris/suika3/4d9d0f3961710734fdc59139d8f159ea6ed0918f/game/config.ini'
python -B .\tools\fixtures\test-suika3-detached.py `
  --scaler-exe E:/VN-Upscaler/artifacts/native-detached-background-x64/VnUpscaler.exe `
  --reader-exe E:/VN-Upscaler/artifacts/shared-startup-probe/SharedTextureCheck.exe
~~~

Run the detached probe with an existing separate foreground window. The probe requires that window to keep focus while the scene is open, posts test input directly to the known `AppRender` child, verifies the NovelML option and its exact color in the shared texture, and checks cleanup. For interactive testing, select `--engine suika3` in the regular capture runner when the engine can open in the foreground.

Use `--preselect 9` to settle an engine-confirmed scene before capture starts. This gives `--capture wgc`, `--capture gdi`, and `--capture dwm` a common known input. The background test recorded matching colors with WGC and a black texture with the other two backends.

## Build the Axmol fixture

The original Tide Logger scene exercises the native Windows GLFW stack in Axmol, the open-source Cocos2d-x descendant. The build uses the pinned Axmol v2.11.5 SDK and its pinned axslcc 1.14.0 shader compiler. It uses the installed Visual Studio 2026 x64 toolchain, keeps engine work and shaders under E, and copies runtime resources as ordinary files for exFAT. [Axmol v2.11.5](https://github.com/axmolengine/axmol/releases/tag/v2.11.5) · [axslcc v1.14.0](https://github.com/axmolengine/axslcc/releases/tag/v1.14.0) · [Axmol and Cocos2d-x](https://github.com/axmolengine/axmol/wiki/Axmol-vs-Cocos2d%E2%80%90x)

~~~powershell
New-Item -ItemType Directory -Path .\work\axmol-sdk -Force
curl.exe --location --fail --output .\work\axmol-sdk\axmol-2.11.5.zip 'https://github.com/axmolengine/axmol/releases/download/v2.11.5/axmol-2.11.5.zip'
curl.exe --location --fail --output .\work\axmol-sdk\axslcc-1.14.0-win64.zip 'https://github.com/axmolengine/axslcc/releases/download/v1.14.0/axslcc-1.14.0-win64.zip'
python -B .\tools\fixtures\build-axmol.py --backend native-gl
python -B .\tools\fixtures\test-axmol-detached.py `
  --runtime E:/VN-Upscaler/work/axmol-sdk/portable-native-gl/bin/VnAxmolFixture/Release/VnAxmolFixture.exe `
  --scaler-exe E:/VN-Upscaler/artifacts/native-detached-background-x64/VnUpscaler.exe `
  --reader-exe E:/VN-Upscaler/artifacts/shared-startup-probe/SharedTextureCheck.exe
~~~

The launcher records the active GL renderer and GL version from the scene's context. Keep an existing foreground window available for the detached probe. The fixture uses a private working directory and an explicit Axmol writable path on E. To use the interactive capture runner, pass `--engine axmol --axmol-runtime` with the same fixture executable when the engine can open in the foreground.

Use `--backend angle` in both Axmol build and detached probe commands, then point `--runtime` at `portable-angle`, to compare against ANGLE. The reported renderer in this run was GLES 3.0 over Direct3D 11. `--verify-button-coordinates` tests Axmol's reuse of the last motion coordinates when the incoming press and release carry a different position.

Build `tools/InputTests/InputTests.vcxproj` in Release x64 and add `--routing-probe E:/VN-Upscaler/artifacts/input-tests/InputTests.exe` to the detached probe to exercise the actual mapper. Each test sends only an input pair at the preview, asserts the original Axmol choice and corresponding shared texture, and checks that the host cursor and existing foreground window stay in place.

## Run the EasyRPG fixture

The runner generates an original 320×240 Beacon Log visual novel scene, including its XML game data, three native branch commands, 8-bit picture assets, and window skin. The official EasyRPG Player executables, global settings, saves, logs, and SDL temporary directories stay on E. The runner checks the Windows archive SHA-256 and PE architecture and uses explicit paths with the Runtime Package disabled. [EasyRPG Player downloads](https://easyrpg.org/player/downloads/) · [EasyRPG Player 0.8.1.1 source](https://github.com/EasyRPG/Player/tree/78328fa29f465315291e161130e6682f69410370) · [liblcf 0.8.1 source](https://github.com/EasyRPG/liblcf/tree/92c4450a1bc1acb58bd02bbb99b57e5036919cdf)

~~~powershell
New-Item -ItemType Directory -Path .\work\easyrpg-sdk -Force
$base = 'https://easyrpg.org/downloads/player/0.8.1.1'
curl.exe --location --fail --output .\work\easyrpg-sdk\easyrpg-player-0.8.1.1-windows-x64.zip "$base/easyrpg-player-0.8.1.1-windows-x64.zip"
curl.exe --location --fail --output .\work\easyrpg-sdk\easyrpg-player-0.8.1.1-windows.zip "$base/easyrpg-player-0.8.1.1-windows.zip"
python -B .\tools\fixtures\test-easyrpg-detached.py --architecture x64 `
  --scaler-exe E:/VN-Upscaler/artifacts/native-detached-background-x64/VnUpscaler.exe `
  --reader-exe E:/VN-Upscaler/artifacts/shared-startup-probe/SharedTextureCheck.exe
~~~

Use `--architecture x86` for the 32-bit Player. Run with an existing separate foreground window. The probe sends native Down and Return messages to the exact owned fixture window and checks the Player's event recording and all original scene colors in the native shared texture.

## Run the RPG Maker MV fixture

Causeway Dispatch is an original dialogue and choice scene using the publisher's MIT-licensed RPG Maker MV Community CoreScript v1.3b. The preparation script assembles the six original engine modules in the pinned source order and generates its own window skin and other required images. The test uses portable NW.js 0.121.0 and keeps engine source, executable, Chromium profile, and logs under E. The tracked fixture contains its original scene and preparation code. [CoreScript license](https://github.com/rpgtkoolmv/corescript/blob/182e31449707ba7e406db0485c44c2a9d11e2dcd/LICENSE) · [CoreScript v1.3b](https://github.com/rpgtkoolmv/corescript/releases/tag/v1.3b) · [NW.js 0.121.0](https://nwjs.io/blog/v0.121.0/)

~~~powershell
New-Item -ItemType Directory -Path .\work\mv-sdk, .\work\nwjs-sdk -Force
$core = '182e31449707ba7e406db0485c44c2a9d11e2dcd'
curl.exe --location --fail --output ".\work\mv-sdk\mv-corescript-$core.zip" "https://codeload.github.com/rpgtkoolmv/corescript/zip/$core"
$nw = 'https://dl.nwjs.io/v0.121.0'
curl.exe --location --fail --output .\work\nwjs-sdk\nwjs-v0.121.0-win-x64.zip "$nw/nwjs-v0.121.0-win-x64.zip"
curl.exe --location --fail --output .\work\nwjs-sdk\SHASUMS256.txt "$nw/SHASUMS256.txt"
python -B .\tools\fixtures\test-rpgmaker-mv-detached.py --renderer webgl `
  --scaler-exe E:/VN-Upscaler/artifacts/native-detached-background-x64/VnUpscaler.exe `
  --reader-exe E:/VN-Upscaler/artifacts/shared-startup-probe/SharedTextureCheck.exe
~~~

Repeat with `--renderer canvas` for Pixi Canvas 2D. Leave an existing separate window in the foreground. The probe sends the four actions to the verified Chromium content child and verifies trusted DOM mouse coordinates, native interpreter branches, and exact output color patches after every selection. The CoreScript choice list requires a second click to confirm a row that was not already selected. For a standalone visible window, run `python -B .\tools\fixtures\run-rpgmaker-mv.py --renderer webgl`.

Build `tools/InputTests/InputTests.vcxproj` in Release x64 and add `--routing-probe E:/VN-Upscaler/artifacts/input-tests/InputTests.exe --native-frame-and-resize` to exercise the production mouse mapper. This case resizes its own framed source window between the first and second choices, then compares the actual updated capture, browser area, input coordinates, and shared-texture generation.

## Check executable and exact-window profiles

Build the native Release x64 app first. The standalone profile probe uses the production serializer and tests original v1 data, distinct window profiles on one executable, exact title and class matching, and the atomic revert to the executable default.

~~~powershell
msbuild .\tools\fixtures\ProfileScopeTests.vcxproj /p:Configuration=Release /p:Platform=x64 `
  '/p:VnProfilesCoreLibrary=E:\VN-Upscaler\work\native-build-x64\Magpie.Core.lib'
$run = Join-Path (Resolve-Path .\work\profile-scope-tests) ("run-" + (Get-Date -Format yyyyMMdd-HHmmss) + "-$PID")
.\artifacts\profile-scope-tests\ProfileScopeTests.exe $run
~~~

For an isolated native build, pass its core library path and set `VnProfilesCoreGenerated` to the corresponding `obj/Magpie.Core/Generated Files` directory.

## Check Windows integrity-level input handling

Build `tools/InputTests/InputTests.vcxproj` in Release x64. Run `E:/VN-Upscaler/artifacts/input-tests/InputTests.exe --uipi-probe` from the ordinary desktop session. The probe places its windows outside the virtual screen and runs the production mouse mapper for a medium-to-medium control. It then relaunches the same probe on a token reduced to Low and verifies Windows rejects the input to its original Medium window. The existing focus and pointer position are checked throughout. [Microsoft PostMessageW documentation](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-postmessagew)

Run `--uipi-wgc-probe` to observe Windows Graphics Capture against the same owned marker window. This mode briefly displays a 256×192 test window without activating it. It verifies exact start conditions and records either matching source pixels or the point where Windows denied the reduced process.

Run `InputTests.exe --reparent-input-probe` to exercise the production mouse mapper when an owned child moves between roots mid-drag. The case uses offscreen windows and verifies that ordinary delivery resumes within the selected source and a nested move within the same root preserves the gesture.

Run `InputTests.exe` for the source-point interface check. This exercises a new video viewport and source crop after the owned child resizes while both mouse buttons are held, with exact black-bar handling, release flags, wheel coordinates, and focus and capture invariance. The same suite opens an original modal or disables an intermediate container during a held press and verifies that both local and source-point routes stop the gesture and recover on the next fresh click.

## Check a detached compatibility subset

`check-detached-matrix.py` defaults to a prerequisite plan for the staged Suika3, Axmol, EasyRPG, and RPG Maker MV cases. Supply the exact candidate and the local shared-texture reader to inspect their readiness. Launch an explicitly selected subset with `--run` and one `--case` per fixture. Keep one separate foreground window present during these background tests.

~~~powershell
python -B .\tools\fixtures\check-detached-matrix.py `
  --scaler-exe E:/VN-Upscaler/artifacts/native-title-attachment-x64/VnUpscaler.exe `
  --reader-exe E:/VN-Upscaler/artifacts/shared-startup-probe/SharedTextureCheck.exe

python -B .\tools\fixtures\check-detached-matrix.py --run --case easyrpg-x86 --case mv-framed-resize --case suika3-gdi `
  --scaler-exe E:/VN-Upscaler/artifacts/native-title-attachment-x64/VnUpscaler.exe `
  --reader-exe E:/VN-Upscaler/artifacts/shared-startup-probe/SharedTextureCheck.exe `
  --routing-probe E:/VN-Upscaler/artifacts/input-tests/InputTests.exe
~~~

The matrix stores its summary, candidate and reader hashes, and per-case output under `work/fixtures/detached-matrix-*`. Each harness retains its own original scene actions, frame proof, and cleanup record. A source-close check records automatic owner exit or the empty manifest used by earlier builds, followed by clean exit and manifest removal. The summary reports an observed backend limit only when the selected backend produces the full known black pixel hash after Suika3 confirms a settled original choice. The route recorded for each case identifies direct fixture input or the production mouse mapper in an offscreen preview. The results cover local capture and shared texture delivery. Each case runs in its own Windows job so interruption or timeout closes the fixture process family. [Windows job objects](https://learn.microsoft.com/en-us/windows/win32/procthread/job-objects)

## Capture coverage

Build the window sampler as shown in [Streaming input probes](../StreamProbe/README.md). Run one source at a time in the interactive lab desktop.

~~~powershell
python -B .\tools\fixtures\test-capture.py --scaler-exe E:\VN-Upscaler\artifacts\native-aligned-x64\VnUpscaler.exe --sampler-exe E:\VN-Upscaler\artifacts\stream-probe\OutputCapture.exe --engine renpy --mode aligned --clicks
~~~

The runner checks that the source belongs to the original open-source scene or native fixture before launching the upscaler against its window. The sampler checks the preview identity, counts nonblack and colored lattice points, and computes a sample hash in memory. Each run records exact executable paths, the candidate digest, geometry, and test evidence under work/fixtures.

Use `--help` for the available source fixtures. Use --clicks with an engine fixture to verify targets 1, 5, and 9 and a changed capture sample. In stream mode the runner sends window messages to the scaled preview with the desktop pointer stationary. Aligned mode checks that source and output dimensions and screen coordinates match, verifies Windows hit testing resolves to the source, and briefly positions and restores the desktop pointer while reproducing clicks through the OS. This is a local window-capture and input test. A transport acceptance run must exercise a connected client.

Use --controls with a concrete engine to exercise a right-click menu, wheel-up backlog, and wheel-down return. The runner checks the engine's recorded action and a change in the independently captured preview for each step. KirikiriZ uses its documented default wheel handling unless --message-wheel is passed to this fixture.

Use --capture-trace by itself with Godot in stream mode to observe the source GUI thread's mouse-capture owner across right-button down, mapped motion and release. The engine trace includes subsequent motion and host cursor positions.

## Child render surface and owned dialog

The native fixture's --child-client option places the scene in a separate child HWND with unequal margins. F3 opens a real dialog owned by the top-level fixture. The source stays bound to that top-level window for capture and focus. The child defines the rendered viewport.

~~~powershell
python -B .\tools\fixtures\test-capture.py --scaler-exe E:\VN-Upscaler\artifacts\native-crop-metrics-x64\VnUpscaler.exe --sampler-exe E:\VN-Upscaler\artifacts\stream-probe\OutputCapture.exe --engine child-d3d11 --mode stream --crop-child --clicks --modal-check
~~~

Choose child-gdi, child-d3d9, or child-d3d11. Use --capture gdi and --legacy-dpi to cover a DPI-unaware software surface. The runner reads the physical rectangles of the root client, root DWM frame, and child client. It checks the HWND parent relationship and exact process image. With --crop-child it sends the child bounds as four fractions of the root client and compares the active source rectangle to the child's measured viewport. The modal check verifies the dialog is foreground, owns its center point, and receives priority over clicks routed at the disabled source.

On the development machine, WGC created items for the three fixture root HWNDs and reported dimensions matching their DWM frames. Each corresponding child HWND returned 0x80070057. WGC capture of the root plus the child viewport rendered and updated with D3D11 and x86 D3D9 sources. GDI capture of the root also updated with an unaware child at 200% scale. The same 48, 60, 24, 24 logical margins measured 96, 120, 48, 48 physical pixels on the unaware fixture. [CreateForWindow](https://learn.microsoft.com/windows/win32/api/windows.graphics.capture.interop/nf-windows-graphics-capture-interop-igraphicscaptureiteminterop-createforwindow) · [DWM window attributes](https://learn.microsoft.com/windows/win32/api/dwmapi/ne-dwmapi-dwmwindowattribute)

For automatic viewport tracking later, retain the root as the capture and foreground identity. Revalidate the explicitly selected child and its parent chain and recompute its clipped physical rectangle after geometry or DPI changes. A saved crop can carry normalized bounds. A live HWND is usable while its original process and parent relationship are still confirmed. Browser and composition-hosted content may use a visual surface without a separate child HWND, so the existing explicit crop also applies there.

The selector and monitor probes use passive offscreen windows. Run both DPI modes and the monitor check from the checkout.

~~~powershell
MSBuild .\tools\fixtures\ChildViewportTests.vcxproj /p:Configuration=Release /p:Platform=x64
.\artifacts\child-viewport-tests\ChildViewportTests.exe
.\artifacts\child-viewport-tests\ChildViewportTests.exe --legacy-dpi
.\artifacts\child-viewport-tests\ChildViewportTests.exe --monitor
~~~

The version 1 selector contains a root-relative path of Win32 class names and positive child control IDs. Zero represents an absent ID. It reports multiple visible matches as ambiguous. The monitor prototype observes snapshots on a caller-controlled clock. Its 100 ms polling interval is a starting value. After a transient missing match it carries the last confirmed crop through a modal pause or until the missing match persists for 350 ms. The WinEvent probe logs when notifications arrive during child-only resizing and replacement, including when Windows has already invalidated a destroyed handle.

For the normal panel round trip, replace --crop-child with --child-profile-ui. The harness creates a disposable copy of the exact scaler binary and effects, saves the chosen child identity, relaunches the panel, and starts scaling from the restored option. Add --viewport-transitions on a build with live tracking to verify child-only resize, a brief hide, an explicit stop on sustained unavailability, and recovery after Start.

For manual coverage, check dialogue advance, a right-click menu, wheel backlog, and recovery after Alt+Tab on each runtime. Record architecture, renderer and actual client or drawable size, Windows display scale, output mode, and capture path. A future original Unity/Ink scene can add a Unity player and its chosen renderer. [Ink Unity Integration](https://github.com/inkle/ink-unity-integration)

## AliceSoft System 4

The original harbour map under `xsystem4/` is compiled to AIN6 with alice-tools and runs with xsystem4's SACT2 implementation. The map includes a draggable boat, 12 selectable cells and a translucent full-page logbook. The scene records its own input coordinates and the chosen or dropped cell. The artwork comes from this project's drawings and text.

Place the official Windows ZIP files in `work/xsystem4-sdk/xsystem4/xsystem4-1.0.0.zip` and `work/xsystem4-sdk/alice-tools/alice-tools-0.13.0.zip`. The launcher verifies their SHA-256 before extracting. [xsystem4 1.0.0](https://github.com/nunuhara/xsystem4/releases/tag/1.0.0) · [alice-tools 0.13.0](https://github.com/nunuhara/alice-tools/releases/tag/0.13.0)

Run these commands from the repository root. The final command opens the registered player and uses normal keyboard and pointer input inside the new test scene. It saves the processed map, the logbook, geometry and game events under `work/fixtures/registered-system4-*/`.

~~~powershell
python -B tools/fixtures/run-xsystem4.py --prepare
python -B tools/fixtures/run-xsystem4.py --duration 3 --check
python -B tools/fixtures/test-isolated-system4.py
~~~

## Run the original Windows NScripter engine

The NScripter scene draws three native text sprites over the background and changes their contents when a player selects a map action. The test uses the normal player button, the game's own Windows menu and three physical pointer locations. The SDK runs from a fresh directory under `work/nscripter-fixture`. The launcher verifies the native executable and its Lua DLL against the author's published files. [NScripter 3.07](https://nscripter.com/nscripter/) · [Pinned SDK tree](https://github.com/NaokiTakahashi/NScripter/tree/b4b8087193d4797f12294a3656d569891bd1f6c1)

~~~powershell
git clone https://github.com/NaokiTakahashi/NScripter.git work/nscripter-sdk/official-307
git -C work/nscripter-sdk/official-307 checkout --detach b4b8087193d4797f12294a3656d569891bd1f6c1
python -B tools/fixtures/test-isolated-engines.py --engine nscripter
~~~
