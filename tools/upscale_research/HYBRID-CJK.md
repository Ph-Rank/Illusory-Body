# Cropped CuNNy for antialiased dialogue

This D3D11 experiment keeps an exact 2× RAVU Lite-AR R3 or fixed-chroma SSimSuperRes artwork render. A second `EffectDrawer` runs the checked stock CuNNy 4x16 NVL over a cropped copy of the current source. The composite only writes a title-specific dialogue rectangle and a smooth collar around it. The stock RGB output supplies the exact inside of the rectangle, while the art base supplies the rest of the frame. The experiment lives outside the native app and uses the same MagpieFX compiler and drawers as the app.

The manual rectangle is specified in half-open source pixel coordinates after any window cropping. For the original fixtures it covers both authored antialiased CJK glyph bounds plus three source pixels. The default smoothstep collar adds six source pixels. For each output pixel, the blend uses the largest distance past any core edge, evaluated at the output pixel center in source coordinates. The painted support is clipped to valid source bounds and extended by another six source pixels for the CuNNy input copy. Each of the six stock passes contributes a radius of one source pixel through the longest dependency, and the final direct bilinear source read has radius one. The retained support cannot see an artificial crop edge. If the copy ends on a source edge, both the full and cropped shaders clamp to that real edge. The driver receives native unmodified CuNNy shaders in both cases.

The composite uses integer `Load` coordinates in the 2× stock detail and in a copy of just the corresponding RGBA8 artwork patch. It writes into the existing base output through its ordinary UAV, avoiding typed RGBA8 UAV reads and a full-frame extra copy. In an interactive pipeline the copies, local convolution and final blend can be queued on the same immediate context. Allocations and parameters are fixed for one source geometry and rectangle. They would have to be rebuilt on crop or source size changes. A title profile could snap a normalized manually chosen rectangle to source pixels after checking its current viewport. Failures or unsupported scales can select the ordinary artwork path. No product integration or automatic region detection is part of this experiment.

The study runs synthetic odd dimensions and image corners, a full region, a one-pixel core, a zero-feather case and a short-halo negative control. An A→B→A test reuses GPU textures while replacing the source twice. Core RGBA8 codes are compared against a full CuNNy render, unpainted codes against the independently rendered base, and feather codes against a float64 CPU blend with a one-code rounding allowance. The artwork matrix uses two original generated backdrops, Windows MS Gothic and SimSun rendered by the fixture script, and the existing controlled H.264 CRF 34 branch. Fixture and metric definitions are in [Artwork suite](ARTWORK-SUITE.md). These glyph scores measure error against authored high-resolution masks. They do not measure reading speed or OCR accuracy.

## Observed results

All eight stock-halo synthetic geometries and all three alternating frames matched full CuNNy byte-for-byte in the core and the base byte-for-byte outside the collar. Synthetic collar arithmetic differed by at most one code. The zero-halo control differed from full CuNNy in 1,067 of the 1,440 core pixels while the exterior stayed exact. All eight original CG comparisons had zero core, exterior and CPU collar differences. The crop consumed 4.31% of the 724×542 source and 5.72% of the 836×470 source.

| 2× path | Clean art luma MAE | Clean AA glyph luma MAE | CRF 34 art luma MAE | CRF 34 AA glyph luma MAE |
| --- | ---: | ---: | ---: | ---: |
| RAVU | 4.58 | 32.20 | 7.06 | 40.87 |
| RAVU + cropped CuNNy | 4.58 | 24.82 | 7.06 | 35.92 |
| Fixed-chroma SSim | 4.72 | 32.41 | 7.10 | 37.42 |
| Fixed-chroma SSim + cropped CuNNy | 4.72 | 24.82 | 7.10 | 35.92 |
| Full CuNNy | 4.05 | 24.82 | 6.96 | 35.92 |

On an Intel Arc 140T (`8086:7D51`) with native FP16 support, each row below used 25 valid timestamps per path. Values are median and p90 in ms.

| Source | Base | Base only | Cropped hybrid | Full CuNNy |
| --- | --- | ---: | ---: | ---: |
| 724×542 | RAVU | 0.271 / 0.291 | 1.493 / 1.616 | 11.072 / 12.127 |
| 836×470 | RAVU | 0.259 / 0.280 | 1.512 / 1.611 | 11.367 / 12.294 |
| 724×542 | Fixed-chroma SSim | 0.863 / 0.895 | 2.119 / 2.647 | 11.431 / 12.126 |
| 836×470 | Fixed-chroma SSim | 0.848 / 0.995 | 2.111 / 2.438 | 10.960 / 11.833 |

The RAVU hybrid reduced median GPU chain time by 86.5–86.7% versus full CuNNy in these runs and preserved the RAVU art style outside the selected area. Choose the narrowest stable region that contains the complete dialogue and favor pixels that already look alike in both filters at the collar. The dedicated bitmap preservation experiment covers integer-scale pixel fonts. Effects that change source coordinates, final scales other than 2×, other adapters, and performance with live capture or encoding are outside this evidence.

Local results are under `E:\VN-Upscaler\work\hybrid-cjk`. `originals-v1` contains clean and CRF 34 contact sheets and matrix scores. `parity-v3` contains geometry and alternating-source cases. `timing-v2` records the raw timestamps, sample counts and paired results. The latter two used runner SHA-256 `4887022100494aab39b12e535301214fd83551395489f9fd10fa22d56fcca6f4`.

### Capture-format checks

The two palette fixtures and both artwork bases passed on Intel (`8086:7D51`), NVIDIA (`10DE:2D18`) and WARP (`1414:008C`). Each selected device produced byte-identical RGBA output from RGBA8 and BGRA8 storage for the base, full CuNNy and hybrid paths. Core and exterior matched the per-device reference in all cases. Feather arithmetic was within one output code. The source alpha values span 0 to 255 across the two fixtures. Every rendered alpha was 255, including the core, collar and exterior, consistent with the three existing opaque-output shaders. Under native precision selection all three reported support for the shader's `min16float` variant. Across devices, hybrid and full CuNNy codes in these fixtures differ by up to four between Intel and NVIDIA and by up to two between Intel and WARP.

The detailed reports are in `storage-intel-v2`, `storage-nvidia-v2`, and `storage-warp-v2` under the same work directory. Each records the actual adapter, storage format, channel proofs and runner SHA-256 `87240abb6fe7909df404dd38bdd79a28db4e7b3af72d347b40d44b918091adce`.

### ROI load sweep

An independent 724×542 BGRA8 run on Intel Arc 140T collected 20 valid timestamps per path and rectangle. The percentage below is the actual processed crop, including collar and six-pixel halo. Memory is the sidecar texel payload before GPU allocation alignment. All six cores and exteriors met the same exactness check.

| Rectangle | Source crop | Sidecar texels (MiB) | RAVU median (ms) | Hybrid median / p90 (ms) | Full CuNNy median (ms) |
| --- | ---: | ---: | ---: | ---: | ---: |
| Tight glyphs | 4.31% | 1.04 | 0.28 | 1.58 / 1.74 | 11.73 |
| Full-width dialogue strip | 11.99% | 2.92 | 0.29 | 2.47 / 3.25 | 11.65 |
| Center quarter | 29.02% | 7.26 | 0.29 | 4.63 / 5.17 | 12.32 |
| Center half | 54.43% | 13.72 | 0.27 | 7.28 / 7.84 | 11.96 |
| Nearly full | 88.20% | 22.23 | 0.26 | 10.35 / 11.28 | 11.61 |
| Full frame | 100.00% | 25.45 | 0.28 | 12.68 / 13.64 | 12.01 |

On this machine the benefit recedes as the ROI grows and reverses on a full-frame selection. A per-title UI can show the processed crop percentage to help users choose a stable region for dialogue. These six timings characterize one adapter and source size. They do not establish a device-independent cutoff. The report is in `roi-sweep-intel-v1`.

## Build and reproduce

Run under the x64 Visual Studio Developer PowerShell after a Release native host build. The build helper links the offscreen probe directly against the existing Core library using the Conan dependency paths in a complete MSBuild host log. Use fresh work directories for the parity and matrix commands. Python dependencies are Pillow and NumPy.

```powershell
python -B tools/upscale_research/build_hybrid_lab.py `
  --core-lib work/native-build-x64/Magpie.Core.lib `
  --generated 'obj/x64/Release/Magpie.Core/Generated Files' `
  --link-log $hostBuildLog --out work/hybrid-cjk/build
python -B tools/upscale_research/hybrid_study.py --mode parity `
  --runner work/hybrid-cjk/build/HybridLab.exe --work work/hybrid-cjk/parity
python -B tools/upscale_research/hybrid_study.py --mode matrix `
  --runner work/hybrid-cjk/build/HybridLab.exe --work work/hybrid-cjk/originals `
  --dataset work/artwork-suite/originals-v1/dataset `
  --decoded work/artwork-suite/originals-v1/crf-34/decoded
```

For GPU timing, use `--samples 25` in matrix mode and omit `--decoded` to use the two clean inputs. Each invocation warms up all three paths, then rotates path order by round and records raw D3D11 GPU timestamp queries. Hybrid time includes base, source-crop GPU copy, local CuNNy, the base-patch GPU copy and the blend. Compilation, allocations, capture, CPU readback, PNG output and presentation are outside the measurement.

Use `--mode storage --adapter intel`, `nvidia` or `warp` for paired RGBA8 and BGRA8 storage. The probe verifies the selected adapter before drawing, so a DXGI fallback cannot stand in for a requested device. Two palettes make channel order and alpha visible to the comparison. WIC first loads RGBA8. The probe swaps its storage bytes on setup only before creating the BGRA8 texture, preserving the original values for shader sampling. The GPU copies use the corresponding source format throughout. The three scaler outputs are compared across formats in all four channels, and the reference model's usual opaque alpha is checked in every output pixel. The fixture represents the format used by live capture. It does not open or intercept a live capture stream.

Use `--mode sweep --dataset … --bases ravu --adapter intel --storage bgra --samples 20` to vary the crop workload while keeping the source, renderer and timestamp protocol fixed. This run includes a narrow text rectangle, the same vertical band at full width, a quarter, a half, a nearly full region and a full-frame selection. The report records the actual fraction after adding the feather and stock six-pixel halo.

The study stages original CuNNy files from the project and checks the normalized stock SHA-256 `df0f8c5d233777997d32d6dc064b88e6181c26dbf4987fd1471cf569d700fd81`. RAVU shader and LUT provenance are documented in [Upscaler comparisons](README.md). Fixed-chroma SSim provenance and terms are in [SSimSuperRes](SSIM-SUPER-RES.md). The new harness and composite shader use GPL-3.0-only, and copied upstream effect files retain their original project terms.
