// SPDX-License-Identifier: LGPL-3.0-or-later
// SSimSuperRes by Shiandow. GLSL adaptation published by igv.
// Pinned source: https://gist.github.com/igv/2364ffa6e81540f29cb7ab4c9bc05b6b/15d93440d0a24fc4b8770070be6a9fa2af6f200b
// GLSL SHA-256: a8b27115840c60045250411b375e0188000217258ad776eeb51724c97815460f
// HLSL adaptation fixes scale at 2×, uses a shared Mitchell baseline, and adds an optional
// bounded luma correction. See LICENSE.SSimSuperRes in the research tools directory.

//!MAGPIE EFFECT
//!VERSION 4

//!PARAMETER
//!LABEL Correction strength
//!DEFAULT 1.0
//!MIN 0.0
//!MAX 1.0
//!STEP 0.05
float strength;

//!PARAMETER
//!LABEL Preserve baseline chroma
//!DEFAULT 0
//!MIN 0
//!MAX 1
//!STEP 1
int preserveChroma;

//!TEXTURE
Texture2D INPUT;

//!TEXTURE
//!WIDTH INPUT_WIDTH * 2
//!HEIGHT INPUT_HEIGHT * 2
Texture2D OUTPUT;

//!TEXTURE
//!WIDTH INPUT_WIDTH * 2
//!HEIGHT INPUT_HEIGHT * 2
//!FORMAT R16G16B16A16_FLOAT
Texture2D Base;

//!TEXTURE
//!WIDTH INPUT_WIDTH * 2
//!HEIGHT INPUT_HEIGHT
//!FORMAT R16G16B16A16_FLOAT
Texture2D Vertical;

//!TEXTURE
//!WIDTH INPUT_WIDTH
//!HEIGHT INPUT_HEIGHT
//!FORMAT R16G16B16A16_FLOAT
Texture2D Low;

//!TEXTURE
//!WIDTH INPUT_WIDTH
//!HEIGHT INPUT_HEIGHT
//!FORMAT R16G16_FLOAT
Texture2D Variance;

//!COMMON
static const float3 Y709 = float3(0.2126, 0.7152, 0.0722);
static const float4 MitchellMinus = float4(-0.0147395833333, 0.256135416667, 0.781947916667, -0.02334375);
// B=0.334 and C=0.333 at the eight 2× downsampling phase centers, normalized by their sum.
static const float Down[8] = {
    -0.007369791667, -0.011671875, 0.128067708333, 0.390973958333,
    0.390973958333, 0.128067708333, -0.011671875, -0.007369791667
};

int3 At(int2 pos, uint2 size) {
    return int3(clamp(pos, 0, int2(size) - 1), 0);
}

float BrightnessSquared(float3 rgb) {
    return dot(rgb * rgb, Y709);
}

//!PASS 1
//!DESC Mitchell 2× baseline
//!IN INPUT
//!OUT Base
//!BLOCK_SIZE 16, 16
//!NUM_THREADS 8, 8
groupshared float3 BaseTile[144];

void Pass1(uint2 blockStart, uint3 threadId) {
    const uint2 size = GetInputSize();
    const uint2 origin = blockStart / 2u;
    const uint lane = threadId.y * 8u + threadId.x;
    for (uint index = lane; index < 144u; index += 64u) {
        const int2 xy = int2(origin) + int2(index % 12u, index / 12u) - 2;
        BaseTile[index] = INPUT.Load(At(xy, size)).rgb;
    }
    GroupMemoryBarrierWithGroupSync();
    const uint2 source = origin + threadId.xy;
    if (any(source >= size)) return;

    float3 horizontal[10];
    [unroll]
    for (uint y = 0; y < 5u; ++y) {
        const uint row = (threadId.y + y) * 12u + threadId.x;
        horizontal[y * 2u] = BaseTile[row] * MitchellMinus.x + BaseTile[row + 1u] * MitchellMinus.y
            + BaseTile[row + 2u] * MitchellMinus.z + BaseTile[row + 3u] * MitchellMinus.w;
        horizontal[y * 2u + 1u] = BaseTile[row + 1u] * MitchellMinus.w + BaseTile[row + 2u] * MitchellMinus.z
            + BaseTile[row + 3u] * MitchellMinus.y + BaseTile[row + 4u] * MitchellMinus.x;
    }
    [unroll]
    for (uint x = 0; x < 2u; ++x) {
        const float3 minus = horizontal[x] * MitchellMinus.x + horizontal[x + 2u] * MitchellMinus.y
            + horizontal[x + 4u] * MitchellMinus.z + horizontal[x + 6u] * MitchellMinus.w;
        const float3 plus = horizontal[x + 2u] * MitchellMinus.w + horizontal[x + 4u] * MitchellMinus.z
            + horizontal[x + 6u] * MitchellMinus.y + horizontal[x + 8u] * MitchellMinus.x;
        Base[source * 2u + uint2(x, 0)] = float4(minus, 1.0);
        Base[source * 2u + uint2(x, 1)] = float4(plus, 1.0);
    }
}

//!PASS 2
//!DESC Vertical resampling statistics
//!IN Base
//!OUT Vertical
//!BLOCK_SIZE 8, 8
//!NUM_THREADS 8, 8
void Pass2(uint2 blockStart, uint3 threadId) {
    const uint2 inputSize = GetInputSize();
    const uint2 p = blockStart + threadId.xy;
    if (any(p >= uint2(inputSize.x * 2u, inputSize.y))) return;

    float4 moments = 0.0;
    [unroll]
    for (uint tap = 0u; tap < 8u; ++tap) {
        const float3 rgb = Base.Load(At(int2(p.x, p.y * 2u + tap) - int2(0, 3), inputSize * 2u)).rgb;
        moments += Down[tap] * float4(rgb, BrightnessSquared(rgb));
    }
    Vertical[p] = float4(moments.rgb, max(abs(moments.a - BrightnessSquared(moments.rgb)), 5e-7));
}

//!PASS 3
//!DESC Horizontal resampling statistics
//!IN Vertical
//!OUT Low
//!BLOCK_SIZE 8, 8
//!NUM_THREADS 8, 8
void Pass3(uint2 blockStart, uint3 threadId) {
    const uint2 size = GetInputSize();
    const uint2 p = blockStart + threadId.xy;
    if (any(p >= size)) return;

    float4 moments = 0.0;
    [unroll]
    for (uint tap = 0u; tap < 8u; ++tap) {
        const int2 xy = int2(p.x * 2u + tap, p.y) - int2(3, 0);
        const float3 rgb = Vertical.Load(At(xy, uint2(size.x * 2u, size.y))).rgb;
        moments += Down[tap] * float4(rgb, BrightnessSquared(rgb));
    }
    const float verticalVariance = 0.5 * (Vertical.Load(int3(p.x * 2u, p.y, 0)).a
        + Vertical.Load(int3(p.x * 2u + 1u, p.y, 0)).a);
    Low[p] = float4(moments.rgb, max(abs(moments.a - BrightnessSquared(moments.rgb)), 5e-7)
        + verticalVariance);
}

//!PASS 4
//!DESC Source and downsampled variance
//!IN INPUT, Low
//!OUT Variance
//!BLOCK_SIZE 8, 8
//!NUM_THREADS 8, 8
void Pass4(uint2 blockStart, uint3 threadId) {
    const uint2 size = GetInputSize();
    const uint2 p = blockStart + threadId.xy;
    if (any(p >= size)) return;

    const int2 offsets[5] = {int2(0, 0), int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1)};
    float3 src[5], recovered[5];
    float3 meanSource = 0.0, meanRecovered = 0.0;
    [unroll]
    for (int i = 0; i < 5; ++i) {
        const int3 coords = At(int2(p) + offsets[i], size);
        src[i] = INPUT.Load(coords).rgb;
        recovered[i] = Low.Load(coords).rgb;
        const float weight = i == 0 ? 0.5 : 0.125;
        meanSource += src[i] * weight;
        meanRecovered += recovered[i] * weight;
    }
    float2 variance = 0.0;
    [unroll]
    for (int tap = 0; tap < 5; ++tap) {
        const float weight = tap == 0 ? 0.5 : 0.125;
        variance += weight * float2(BrightnessSquared(src[tap] - meanSource),
            BrightnessSquared(recovered[tap] - meanRecovered));
    }
    Variance[p] = max(variance, 1e-6);
}

//!PASS 5
//!DESC SSimSuperRes faithfulness correction
//!IN Base, INPUT, Low, Variance
//!OUT OUTPUT
//!BLOCK_SIZE 8, 8
//!NUM_THREADS 8, 8
groupshared float4 LowTile[36];
groupshared float3 SourceTile[36];
groupshared float2 VarianceTile[36];

void Pass5(uint2 blockStart, uint3 threadId) {
    const uint2 size = GetInputSize();
    const uint2 p = blockStart + threadId.xy;
    if (strength <= 0.0) {
        if (all(p < size * 2u)) OUTPUT[p] = float4(saturate(Base.Load(int3(p, 0)).rgb), 1.0);
        return;
    }

    const uint lane = threadId.y * 8u + threadId.x;
    if (lane < 36u) {
        const int2 lowOrigin = int2(blockStart / 2u) - 1;
        const int3 coords = At(lowOrigin + int2(lane % 6u, lane / 6u), size);
        LowTile[lane] = Low.Load(coords);
        SourceTile[lane] = INPUT.Load(coords).rgb;
        VarianceTile[lane] = Variance.Load(coords);
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(p >= size * 2u)) return;

    const int center = int((threadId.y / 2u + 1u) * 6u + threadId.x / 2u + 1u);
    float meanSubpixelVariance = 0.0;
    [unroll]
    for (int y = -1; y <= 1; ++y) {
        [unroll]
        for (int x = -1; x <= 1; ++x) {
            const float weight = (x == 0 ? 0.5 : 0.25) * (y == 0 ? 0.5 : 0.25);
            meanSubpixelVariance += weight * LowTile[center + y * 6 + x].a;
        }
    }
    const float3 c0 = Base.Load(int3(p, 0)).rgb;
    // cos(PI * distance / 3) at the three 2× phase distances 0.75, 0.25 and 1.25.
    const float3 phaseMinus = float3(0.707106781, 0.965925826, 0.258819045);
    const float3 kx = (p.x & 1u) ? phaseMinus.zyx : phaseMinus;
    const float3 ky = (p.y & 1u) ? phaseMinus.zyx : phaseMinus;

    float3 diff = 0.0;
    float weightSum = 0.0;
    [unroll]
    for (int dx = -1; dx <= 1; ++dx) {
        [unroll]
        for (int dy = -1; dy <= 1; ++dy) {
            const int slot = center + dy * 6 + dx;
            const float4 sampled = LowTile[slot];
            const float2 localVariance = VarianceTile[slot];
            const float regression = -1.5 * sqrt(localVariance.x / max(localVariance.y + meanSubpixelVariance, 1e-6));
            const float divisor = max(BrightnessSquared(c0 - sampled.rgb) + sampled.a, 5e-7);
            const float weight = kx[dx + 1] * ky[dy + 1] / divisor;
            diff += weight * (SourceTile[slot] + sampled.rgb * regression - (1.0 + regression) * c0);
            weightSum += weight;
        }
    }
    const float3 correction = diff * (strength / weightSum);
    float3 output = saturate(c0 + correction);
    if (preserveChroma != 0) {
        const float3 baseColor = saturate(c0);
        const float lower = -min(baseColor.r, min(baseColor.g, baseColor.b));
        const float upper = 1.0 - max(baseColor.r, max(baseColor.g, baseColor.b));
        output = baseColor + clamp(dot(correction, Y709), lower, upper);
    }
    OUTPUT[p] = float4(output, 1.0);
}
