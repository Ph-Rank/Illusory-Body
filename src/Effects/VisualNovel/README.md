# Dialogue-protected CuNNy

This MagpieFX effect uses the original CuNNy 4x16 NVL computation for the
entire frame. Its final pass samples the original frame, then blends towards
that bilinear reconstruction inside the dialogue rectangle. With mode 1, it instead
limits the neural reconstruction to the color range of the four neighboring
source texels. The blend fades only outside the box, in source-pixel units. It introduces no temporal state
and does not attempt to separate a semi-transparent dialogue box from the art
behind it.

Bounds are normalized to the processed source area after capture cropping.
Zero strength or reversed/empty bounds select the original CuNNy reconstruction.
In mode 0, a full-frame rectangle at strength 1 selects bilinear everywhere.
Mode 1 at full strength limits RGB channel overshoot inside the rectangle.
The effect still executes the CuNNy passes in either case. CuNNy's
output size remains exactly twice the input on each axis.

Run `python src/Effects/VisualNovel/generate_dialogue_shader.py --check` to verify
the generated file. Run without `--check` to regenerate it. The generator
checks the original CuNNy shader against a SHA-256 hash with normalized line
endings before applying a small change to the final pass.

The generated shader preserves the upstream GPLv3-or-later header and the
original CuNNy weights from Magpie v0.13.0 (commit
`1a6f6c60cbd448b0e303e704f1225f0a4f3254ce`). The original file is
`src/Effects/CuNNy2/CuNNy-4x16-NVL.hlsl`.
