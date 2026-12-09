# DirectComposition aligned-input probe

An opaque DirectComposition visual can be attached to a top-level layered window that belongs to the app. `CreateTargetForHwnd` binds the visual to that app-owned window. Its `topmost` argument controls the visual relative to children of that window. The separate Win32 `WS_EX_LAYERED | WS_EX_TRANSPARENT` rule passes mouse hit testing through the entire layered window. `HTTRANSPARENT` alone has a same-thread contract, and `WS_EX_NOACTIVATE` does not route mouse events. [DirectComposition target](https://learn.microsoft.com/en-us/windows/win32/api/dcomp/nf-dcomp-idcompositiondesktopdevice-createtargetforhwnd) · [Layered-window hit testing](https://learn.microsoft.com/en-us/windows/win32/winmsg/window-features#layered-windows) · [WM_NCHITTEST](https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-nchittest) · [Mouse activation](https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-mouseactivate)

The existing aligned path creates a layered, no-activate, transparent top-level popup at `SrcTracker::SrcRect()`, sets alpha to 255 and leaves cursor mapping and streaming mouse event routing dormant. `AdaptivePresenter` may choose the HWND flip path. The explicit DComp path uses the same popup and a virtual surface. Earlier live aligned fixture tests establish source hit delivery on those candidate builds. This probe checks the narrower variant with a forced DComp visual. See [ScalingWindow](../../src/Magpie.Core/ScalingWindow.cpp) and [AdaptivePresenter](../../src/Magpie.Core/AdaptivePresenter.cpp).

Aligned means physical screen identity with the current source viewport. Maintain half-open source client geometry in per-monitor-aware desktop pixels and translate it using the source window's current client mapping. Hide the read-only visual if the source is minimized, hidden, unavailable or moving across unconfirmed coordinates. When the source viewport changes, update the surface and window without activation and expose the visual after the first matching frame. Use source client coordinates after any `WM_DPICHANGED`, including when they disagree with the generic suggested overlay rectangle. This preserves the visible source target and the original application's normal focus and keyboard behavior. A separate control panel can accept input in its own extent. Mouse translucency establishes no general pen, touch or client-specific capture support. [SetWindowPos](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setwindowpos) · [WM_DPICHANGED](https://learn.microsoft.com/en-us/windows/win32/hidpi/wm-dpichanged) · [MapWindowPoints](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-mapwindowpoints) · [Foreground and keyboard behavior](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setforegroundwindow)

## Passive separate-process test

The harness finds a shell-owned unused monitor patch with no intersecting visible unrelated window. It creates an original fixture with a real child HWND and launches another process for the overlay. All windows show without activation. An ordinary layered control and each DComp control paint the same opaque RGB code so a desktop pixel sample establishes what is being displayed. The DComp variants use no transparent extended style, only `HTTRANSPARENT`, and `WS_EX_LAYERED | WS_EX_TRANSPARENT`. The script checks Win32 hit results on the root and child of the source, then repeats after hiding, resizing and realigning just its two test windows. It reads three scoped RGB points and records HWND owners, foreground/focus, pointer and clip. Source focus or input during the passive run fails the precondition. This test never sends input, warps the mouse, changes clipping or requests foreground ownership. [WindowFromPoint](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-windowfrompoint)

Build under x64 Visual Studio Developer PowerShell, from the repository root.

```powershell
New-Item -ItemType Directory -Path work/dcomp-probe/build -Force | Out-Null
Push-Location work/dcomp-probe/build
cl.exe /nologo /std:c++20 /utf-8 /EHsc /O2 /W4 /WX /DUNICODE /D_UNICODE `
  ../../../tools/dcomp_probe/LayeredVisual.cpp /Fe:LayeredVisual.exe `
  /link user32.lib gdi32.lib dcomp.lib d3d11.lib
Pop-Location
python -B tools/dcomp_probe/layered_visual.py `
  --runner work/dcomp-probe/build/LayeredVisual.exe `
  --work work/dcomp-probe/passive
```

## Current evidence

The tool built cleanly with `/W4 /WX`. The local passive preflight is recorded as blocked in `E:\VN-Upscaler\work\dcomp-probe\passive-v1\result.json`. The available work area was occupied by existing windows, so the script created no fixtures. The DirectComposition style combination has primary documentation and code inspection support. The new tool's visual and hit-test assertions remain live-verification work.

For a separately scoped trusted-input test, `LayeredVisual source-activatable` allows normal click activation and logs source mouse buttons, wheel, focus, keys and pointer messages. Align a `dcomp-through` fixture to it and let the OS deliver normal input while the source owns foreground. Compare signed source coordinates and keyboard ownership across the pass-through, after resize, and on teardown. Test-side `SendInput` can check the OS route when it already targets the validated owned fixture, while real user input is separate evidence. The passive probe does not claim either. [SendInput](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-sendinput)
