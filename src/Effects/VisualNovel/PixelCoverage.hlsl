// SPDX-License-Identifier: GPL-3.0-only
// The pixel-area rule used by Magpie's port of libretro Pixellate, integrated
// along each axis so a small map overview can cover more than two source cells.
// https://github.com/libretro/common-shaders/blob/master/interpolation/shaders/pixellate.cg

//!MAGPIE EFFECT
//!VERSION 4

//!TEXTURE
Texture2D INPUT;

//!TEXTURE
Texture2D OUTPUT;

//!TEXTURE
//!WIDTH OUTPUT_WIDTH
//!HEIGHT INPUT_HEIGHT
//!FORMAT R16G16B16A16_FLOAT
Texture2D horizontal;

//!COMMON

// Integer boundaries keep both ends of the image aligned even at an odd size.
// D3D11 texture extents are at most 16384 so these products fit in uint.
struct Footprint {
    uint left, right, first, last;
};

Footprint SourceCells(uint pixel, uint sourceExtent, uint outputExtent) {
    Footprint f;
    f.left = pixel * sourceExtent;
    f.right = f.left + sourceExtent;
    f.first = f.left / outputExtent;
    f.last = (f.right - 1) / outputExtent;
    return f;
}

uint Coverage(Footprint f, uint cell, uint outputExtent) {
    return min(f.right, (cell + 1) * outputExtent) - max(f.left, cell * outputExtent);
}

//!PASS 1
//!DESC Horizontal pixel coverage
//!STYLE PS
//!IN INPUT
//!OUT horizontal

float4 Pass1(float2 pos) {
    uint2 input = GetInputSize();
    uint width = GetOutputSize().x;
    uint2 pixel = min(uint2(pos * uint2(width, input.y)), uint2(width, input.y) - 1);
    Footprint f = SourceCells(pixel.x, input.x, width);
    if (f.first == f.last) return INPUT.Load(int3(f.first, pixel.y, 0));
    float4 sum = 0;
    for (uint x = f.first; x <= f.last; ++x)
        sum += INPUT.Load(int3(x, pixel.y, 0)) * Coverage(f, x, width);
    return sum / input.x;
}

//!PASS 2
//!DESC Vertical pixel coverage
//!STYLE PS
//!IN horizontal
//!OUT OUTPUT

float4 Pass2(float2 pos) {
    uint2 outputSize = GetOutputSize();
    uint height = GetInputSize().y;
    uint2 pixel = min(uint2(pos * outputSize), outputSize - 1);
    Footprint f = SourceCells(pixel.y, height, outputSize.y);
    if (f.first == f.last) return horizontal.Load(int3(pixel.x, f.first, 0));
    float4 sum = 0;
    for (uint y = f.first; y <= f.last; ++y)
        sum += horizontal.Load(int3(pixel.x, y, 0)) * Coverage(f, y, outputSize.y);
    return sum / height;
}
