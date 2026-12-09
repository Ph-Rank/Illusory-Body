# Visual novel upscale benchmark

The fixture generator draws original synthetic graphics and dialogue with
Pillow. There are no extracted game frames, weights, or bundled fonts.
Sky gradients, hair lines, railings, thin CJK strokes, and translucent
dialogue panels use reproducible coordinates. The sequence includes 800×600
ADV dialogue reveal and choice, 1280×720 background pans, fades, and a full
NVL page.

From the project root, with Python, NumPy and Pillow available:

```powershell
python -B tools/visual_bench/benchmark.py generate --out E:/VN-Upscaler/work/visual_bench/dataset
python -B tools/visual_bench/benchmark.py compare --dataset E:/VN-Upscaler/work/visual_bench/dataset --out E:/VN-Upscaler/work/visual_bench/results
```

On Windows, the renderer uses SimSun and MS Gothic from the operating system.
Supply `--zh-font` and `--ja-font` to override them. The manifest records font
hashes, normalized dialogue bounds, artwork and text measurement regions,
and the rendering parameters. Keep font files local under their own terms.

The reference is drawn above target resolution, then box-downsampled to the
2× target. Box-downsampling a second time yields the simulated source.
The degradation is a controlled comparison and excludes game-specific
texture compression, DPI virtualization, quantization, and monitor behavior.

The comparator measures nearest-neighbor, bilinear, bicubic, Lanczos, and
Lanczos with dialogue protection. Optionally pass `--external DIR` with a PNG
named after every fixture, already cropped to the exact 2× target without
letterboxing. This includes both the actual external image and an offline
bilinear-protected composite of that image. A capture with the wrong dimensions
is rejected. The external runtime's capture path, GPU timing and behavior
are measured separately. Use repeatable `--capture NAME DIR` options to score
multiple actual GPU output directories without applying any CPU protection
to them.

Luma PSNR is reported for the whole image and the declared artwork/text
probes. Lower luma and gradient MAE mean closer agreement with the reference.
Temporal delta MAE measures error in frame-to-frame luma change, with the
reference's own change removed. A JSON `null` PSNR value denotes exact
match. None of these scores measures subjective reading ease, display
latency or power use. Use the contact sheets and practical reading checks
alongside the scores.

The CPU blend uses the shader's rectangle and outward smoothstep in
source-pixel units. Pillow quantizes the blend mask to eight bits. The
synthesized Lanczos composite is a CPU baseline. Performance about CuNNy
requires actual upstream and patched CuNNy shader outputs from the same run.

## CJK text experiments

The bitmap fixtures rasterize 1-bit glyphs at native source pixels, then preserve
their original grid in the rendered reference. Two additional 720p frames pan
the backdrop beneath a translucent dialogue panel while retaining the glyphs.

Run `experiment_text.py` on actual CuNNy outputs from `verify_dialogue.py` to
measure halo excess and temporal error in the known text probes. The tested
luminance-only clamps leave more halo excess or slightly higher gradient error
than the existing RGB clamp. These measurements support keeping the ordinary
CuNNy and range-clamp defaults.

`experiment_bitmap_fit.py` tests a separate DX11 final pass that reads both
the 2× CuNNy image and the original source. It uses the existing Bicubic scaler
for artwork and nearest sampling inside a manual bitmap-font rectangle after
fitting. At exact 2× and 3×, the fully protected area matches current source
nearest pixels byte for byte, and the area beyond the feather matches the
ordinary fitted art. Use only for chosen bitmap-font regions at integer
geometry. Thin antialiased text lost 2.8 dB peak signal-to-noise ratio in the
synthetic text probe, while native bitmap text gained about 26 dB in the same
controlled 2× comparison. The moving backdrop inside a translucent dialogue box
is point-sampled along with its lettering. No change is made to the application
shader, preset, or canonical dirty-region digest.

### Opt-in runtime stage

`VnBitmapStage` writes only a normalized, per-title region over the finished
ordinary Bicubic image. Its shader loads the matching texel directly from the
current captured source and replicates its color across an exact 2× or 3× cell.
The region includes a source texel when its center lies inside the selection.
The output of every surrounding pixel remains exactly as Bicubic rendered it.
An incompatible size, format, source identity or region leaves the overlay
inactive. The stage is intended for genuine native bitmap glyphs. Use a narrow
box around the lettering on translucent or decorated panels, because artwork
already composited into the selected source pixels also acquires the pixel grid.

At runtime, compile the final `Bicubic` with the metadata-only
`EffectCompilerFlags::VerifyVnBitmapFit`. This returns the verified digest
alongside the same bytecode and cache key as ordinary compilation. Use normal
Bicubic if verification fails. Give `VnBitmapStage::Initialize` the verified
digest, the immediate frontend-independent compute context, the cropped
original capture texture, the existing Bicubic output texture, and the region.
Call `DrawAfterFullFit()` after an ordinary full fit and before publication.
Recreate the stage and fully redraw on a crop, region, or device change.
Composing the stage with experimental retained dirty regions requires a separate
state and invalidation contract. The first integration should draw the full fit
when the bitmap mode is selected.

`VnBitmapStageTests.cpp` uses the actual stage on test textures. It verifies the
shader's resource layout, current-source writes, exact 2×/3× pixel boundaries,
and the fallbacks. `experiment_bitmap_stage.py` extends this to the original CJK
fixtures and uses ordinary fitted artwork from the application's actual shader
bytecode. It compares a deliberately selected text box with the full translucent
panel; both preserve the selected source pixels exactly.

The stage and registration guards passed on Intel, NVIDIA, and WARP. The
original mixed-panel comparison used Intel. At 2× on `bitmap43_complete`, the
tight text probe's luma PSNR was 27.46 dB for ordinary Bicubic and 76.37 dB
for either selected source rectangle. The antialiased probe fell from 25.21 to
22.57 dB when point-sampled. In the 3× pan, the tight box reproduced 28,143
temporal code changes. The whole panel reproduced 374,490 and also changed
316,650 RGB codes outside that text box. Ineligible 1.5× output matched
ordinary Bicubic exactly. The raw results and comparison image are in
`work/visual_bench/bitmap-stage-v1/`.

## H.264 restoration experiment

`encoded_restoration.py` drives the actual D3D11 EffectLab after local libx264
encode and decode. It uses BT.709 limited-range 4:2:0 with explicit conversion
and measures two CRF settings on the nine original clean fixtures. The three
frames per scene exercise the codec on the same source picture. CRF comparisons
measure controlled degradation, without network pacing or packet loss.

At CRF 23 and 34, 1× bilinear text averaged 42.27 and 37.43 dB luma PSNR.
The Soft restoration pass lowered those figures to 37.27 and 35.63 dB.
For 2× output, CuNNy averaged 32.21 and 30.88 dB for text. Soft plus CuNNy
averaged 30.78 and 30.17 dB. At CRF 34, Soft regained 0.27 dB of artwork over
CuNNy while the whole-image and text results worsened. The receive-side
production profile therefore keeps codec restoration disabled.

The complete local runs are `work/visual_bench/encoded-restore-v1` and
`work/visual_bench/encoded-restore-crf34-v2`. Build EffectLab and install the
pinned PyAV wheel into an isolated local package directory before following
`python -B tools/visual_bench/encoded_restoration.py --help`.
