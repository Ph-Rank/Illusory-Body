# Selected-frame dialogue rectangle proposal

`proposal.py` takes one already-captured source frame. It returns a normalized bounding rectangle for one coherent set of horizontal light dialogue lines or explains the abstention. When separate groups qualify, it returns the alternatives and leaves `proposal` empty. The program uses NumPy and Pillow with no engine callbacks, OCR, model weights or network. The coordinates refer to the current captured viewport. A future profile editor can preview a returned box so the user can amend it before saving. An abstention should preserve the existing saved selection.

The detector groups short connected components of local luminance contrast into horizontally coherent lines. It measures the strength and density of the ink signal relative to nearby pixels, rejects dominant repeated component shapes and checks regular vertical spacing and alignment across multiple lines. A small margin covers detached CJK punctuation. Horizontal light dialogue is the default in frames between 200 and 1,920 pixels per axis. Explicit dark polarity also accepts saturated dark ink where it increases local chroma against a bright surround. The detector abstains on single lines by design, including partial typewriter reveals. Names, command buttons, clock labels and other small UI outside the dialogue can stay outside the proposal. The pixels establish location evidence and carry no recognition of what the marks mean.

## Results

The 34-case matrix checks the existing procedural visual bench, both original CG fixtures, and deterministic extra controls. At a single selected instant, 20 text cases returned a proposal containing every authored glyph pixel. One frame with both dialogue and choices returned two exact candidates and no preferred group. Twelve frames abstained as expected, including the two original CGs without text, an empty dark panel, dense geometric clutter, repeated status pips, dim text and four typewriter stages. One difficult no-text frame with deliberately varied icons arranged as two dialogue baselines returned a false positive. Those visually similar marks are a reason to keep the preview and user confirmation step.

All accepted dark-background ADV, bitmap and panning cases covered the intended lines. The matrix also measured both partially transparent dialogue panels, both unbacked dialogue overlays, a full-screen NVL page and a centered three-line choice group. The 18 successful single candidates with a panel-area denominator used 6.4–44.0% of that area, with a median of 11.8%. The NVL denominator is its full-screen profile rectangle. The two unbacked examples use a matched reference panel geometry only for the area calculation.

One sequential run took a median of 51.7 ms per frame after PNG decode (30.1–97.7 ms). This is suitable for a selected-frame action; continuous detection or automatic application to a game title has no timing or quality evidence here. Calibration and stress fixtures share some background and font sources, and the repeated-pip filter was added after observing the decorative controls.

`E:\VN-Upscaler\work\dialogue-proposal\stress-v2` contains the light-text JSON and `contact.png`. Gold outlines show authored bounds and green outlines show proposals. `stress-v1` preserves the two decorative false positives seen before the repeated-shape guard.

### Dark and colored ink

Both original CGs were paired with selected dark polarity and whole-line author masks. The 9-pixel Japanese and Chinese grayscale antialiased text on light boxes, saturated purple bitmap text on cool light boxes, and dark navy antialiased text on textured translucent light panels all gave exact glyph containment (six cases). The two dark-red overlays without a light substrate abstained, as did the two textless artwork controls. Every previously observed light candidate rectangle and abstention reason was identical after the switch to exact integer preprocessing. The corpus remains limited to its authored scenes and horizontal scripts.

The product-independent native `BuildInkMask` takes existing top-down BGRA8 pixels plus row pitch and returns one byte per pixel with probable-ink and stronger-ink bits. The sums use Rec. 709 luma coefficients scaled by 10,000 and the exact replicated-edge 9×9 neighborhood. Rolling row and column sums use `O(width)` scratch space in addition to the output mask. Native and NumPy masks matched in 44 source frames at their authored polarity and 12 edge vectors across both polarities, including padded rows and nonuniform alpha. Native preprocessing alone had a median of 8.40 ms (6.01–19.12 ms). This excludes line grouping and the app's capture/readback. See `E:\VN-Upscaler\work\dialogue-proposal\dark-native-v1\dialogue-proposals.json`.

### Native picker

The existing `CaptureSnapshot.bgra` provides the top-down source frame to `OpenDialoguePicker`. Press T for light glyphs or Shift+T for dark glyphs. Analysis runs on the Windows thread pool. The picker updates its draft only when one region qualifies and no manual drag has started since the request. It preserves the prior selection on ambiguous, low-evidence and unsupported frames. Enter applies the current draft through the existing source/process validation path. Saving remains a separate panel action. The job cannot update a closed picker. In 4K the manual picker is still available, and the proposal returns unsupported before inspecting pixel memory.

The canonical dependency-free C++ implementation is in `src/VnUpscaler/DialogueDetector.cpp` and `DialoguePreprocess.cpp`. The evaluator compiles the same files as the product. The native and Python results match ordered candidate rectangles, types, line counts and outcomes across all 44 original frames and 102 more cases covering source-coordinate changes. The known decorative false positive remains in the original matrix. The earlier unguarded canonical run measured a median of 11.09 ms (7.39–24.67 ms) for the full in-memory detector, excluding capture and presentation. Updated exact parity is recorded in `E:\VN-Upscaler\work\dialogue-proposal\guarded-native-original` and `guarded-native-holdout`.

## Run

```powershell
python -B tools/dialogue_probe/proposal.py E:/path/to/source-frame.png
python -B tools/dialogue_probe/proposal.py E:/path/to/light-box.png --polarity dark
python -B tools/dialogue_probe/evaluate.py `
  --visual-bench work/visual_bench/dataset-v3 `
  --originals work/artwork-suite/originals-v1/dataset `
  --work work/dialogue-proposal/recheck --stress --dark
```

The evaluator uses the original CG glyph alpha masks and reconstructs procedural glyph masks from the authored label positions and verified fixture font hashes. The holdout typography and decorative rows are separately authored in the evaluator. The detector receives only pixels. Expected layouts, true glyph regions and panel bounds are reserved for scoring.

## Encoding and source-resampling experiment

The production detector preserved full glyph containment in all four existing CRF 34 frames at their authored extents. Six resampled no-text original backgrounds in the first follow-up all abstained. Pre-scaling or shifting the source before analysis exposed narrower boxes, including an approximately 95%-contained line split after 1.25× bilinear expansion. Those cases remain visible in `E:\VN-Upscaler\work\dialogue-proposal\codec-scale-v1\robustness.json`.

The guarded detector joins closely adjacent fragments on the same baseline. Gaps above half a line height require substantial horizontal overlap with another line in the selected group. A bounded horizontal margin covers detached punctuation. For exact 2× point-sampled input, it recovers the original pixel grid when every aligned 2×2 block has four identical RGB values. The near-duplicate control changes one art pixel, so the guard abstains with no change to the draft. The detector uses recovered sizes only within the original 200–1920 px source limit. Choosing an unmodified 4K frame therefore still abstains.

The expanded matrix contains 102 inputs derived from the same two originals, with clean and CRF 34 versions, varied bilinear scales and phases, exact point doubling, nearby controls, and altered point-grid cases. The baseline returned 63 exact proposals, 10 incorrect or incomplete single proposals and 29 results with no single proposal. The guarded route returned 75 exact proposals and 27 results with no single proposal. It excluded adjacent UI glyphs in one additional scene and abstained on the second scene despite visible dialogue. Across 59 cases where the original box was already exact and no point-grid recovery occurred, the guarded box area was 5.5–9.9% larger, with median growth of 7.2%. These cases are reuse and transformation evidence for these fixtures. The earlier decorative icon false positive remains a separate limitation.

```powershell
python -B tools/dialogue_probe/robustness.py `
  --dataset work/artwork-suite/originals-v1/dataset `
  --decoded work/artwork-suite/originals-v1/crf-34/decoded `
  --work work/dialogue-proposal/new-stress `
  --refine --holdout --exact-point --nearby-controls
```

Baseline and guarded rectangles are recorded in `E:\VN-Upscaler\work\dialogue-proposal\guarded-native-holdout\robustness.json`. Pass `--native <runner>` to check the guarded route against canonical C++ without invoking the desktop. The earlier `codec-scale-native` report verifies baseline mask, rectangle and decision parity across the first 38 inputs, including all four unchanged-extent CRF 34 frames.

To reproduce native mask and detector comparison in x64 Visual Studio Developer PowerShell, build the canonical C++ files with the test runner. Pass the resulting executable to the evaluator with `--native-preprocess work/dialogue-proposal/preprocess-build/DialoguePreprocess.exe --native-detector`. Use a new work path on each run.

```powershell
New-Item -ItemType Directory -Path work/dialogue-proposal/preprocess-build -Force | Out-Null
Push-Location work/dialogue-proposal/preprocess-build
cl.exe /nologo /std:c++20 /utf-8 /EHsc /O2 /W4 /WX /fp:precise /I../../../src/VnUpscaler `
  ../../../src/VnUpscaler/DialoguePreprocess.cpp ../../../src/VnUpscaler/DialogueDetector.cpp `
  ../../../tools/dialogue_probe/preprocess_cli.cpp `
  /Fe:DialoguePreprocess.exe
Pop-Location
```

## Private-window picker test

`PickerDraftTests.cpp` compiles the actual picker window procedure with the native detector, `BlackBorders.cpp` and the standalone `StreamingInput.cpp` build. For the compiler include flags, use the release `VnUpscaler` project's Core, generated C++/WinRT, WIL, fmt and shared-code paths. Enable `MAGPIE_STREAMING_INPUT_STANDALONE` and link `user32.lib` and `gdi32.lib`.

`test_picker.py` drives a message-only HWND that belongs to the test process. It sets Shift in that thread's keyboard table, then exercises the real timer, worker and completion callback. All nine cases passed, including T and Shift+T, multiple selections, absent text, inexact duplication, 4K, Escape, immediate Enter and key repeat. Existing foreground, pointer and clipping were identical before and after each invocation. The evidence covers the message-handler path with an invisible window and an in-memory profile callback substitute. [SetKeyboardState](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setkeyboardstate)

```powershell
python -B tools/dialogue_probe/test_picker.py `
  --runner work/dialogue-proposal/picker-test-build/PickerDraftTests.exe `
  --visual-bench work/visual_bench/dataset-v3 `
  --originals work/artwork-suite/originals-v1/dataset `
  --proposal-controls work/dialogue-proposal/guarded-native-original/controls `
  --holdout-variants work/dialogue-proposal/guarded-native-holdout/variants `
  --work work/dialogue-proposal/picker-draft-recheck
```

The first run is recorded in `E:\VN-Upscaler\work\dialogue-proposal\picker-draft-v1\result.json`.
