// SPDX-License-Identifier: GPL-3.0-only
// Optional, source-resolution bilateral correction for a manually selected dialogue area.

//!MAGPIE EFFECT
//!VERSION 4

//!PARAMETER
//!DEFAULT 0.0
//!MIN 0.0
//!MAX 1.0
//!STEP 0.001
float textLeft;

//!PARAMETER
//!DEFAULT 0.0
//!MIN 0.0
//!MAX 1.0
//!STEP 0.001
float textTop;

//!PARAMETER
//!DEFAULT 1.0
//!MIN 0.0
//!MAX 1.0
//!STEP 0.001
float textRight;

//!PARAMETER
//!DEFAULT 1.0
//!MIN 0.0
//!MAX 1.0
//!STEP 0.001
float textBottom;

//!PARAMETER
//!DEFAULT 4.0
//!MIN 1.0
//!MAX 16.0
//!STEP 0.5
float feather;

//!PARAMETER
//!DEFAULT 0.0
//!MIN 0.0
//!MAX 1.0
//!STEP 0.05
float lumaStrength;

//!PARAMETER
//!DEFAULT 0.0
//!MIN 0.0
//!MAX 1.0
//!STEP 0.05
float chromaStrength;

//!TEXTURE
Texture2D INPUT;

//!TEXTURE
//!WIDTH INPUT_WIDTH
//!HEIGHT INPUT_HEIGHT
Texture2D OUTPUT;

//!PASS 1
//!IN INPUT
//!OUT OUTPUT
//!BLOCK_SIZE 8
//!NUM_THREADS 64

static const float3 LUMA = float3(0.2126, 0.7152, 0.0722);

void Pass1(uint2 blockStart, uint3 threadId) {
    const uint2 pixel = blockStart + Rmp8x8(threadId.x);
    const uint2 size = GetOutputSize();
    if (any(pixel >= size)) return;

    const float4 original = INPUT.Load(int3(pixel, 0));
    const float2 center = float2(pixel) + 0.5;
    const float2 start = float2(textLeft, textTop) * size;
    const float2 end = float2(textRight, textBottom) * size;
    const float2 boundaryDistance = min(center - start, end - center);
    float weight = smoothstep(0.0, feather, min(boundaryDistance.x, boundaryDistance.y));
    if (any(end <= start) || max(lumaStrength, chromaStrength) <= 0.0 || weight <= 0.0) {
        OUTPUT[pixel] = original;
        return;
    }

    const float originalLuma = dot(original.rgb, LUMA);
    float3 estimate = 0.0;
    float sumWeight = 0.0;
    float low = originalLuma;
    float high = originalLuma;
    [unroll]
    for (int y = -2; y <= 2; ++y) {
        [unroll]
        for (int x = -2; x <= 2; ++x) {
            const int2 samplePoint = clamp(int2(pixel) + int2(x, y), 0, int2(size) - 1);
            const float3 rgb = INPUT.Load(int3(samplePoint, 0)).rgb;
            const float luma = dot(rgb, LUMA);
            low = min(low, luma);
            high = max(high, luma);
            const float match = saturate(1.0 - abs(luma - originalLuma) * (255.0 / 23.0));
            const float neighborhood = match * match / float(1 + x * x + y * y);
            estimate += rgb * neighborhood;
            sumWeight += neighborhood;
        }
    }
    const float3 rgbDelta = estimate / sumWeight - original.rgb;
    const float lumaDelta = dot(rgbDelta, LUMA);
    const float preserve = 1.0 - 0.8 * smoothstep(22.0 / 255.0, 74.0 / 255.0, high - low);
    const float safeLuma = clamp(lumaDelta, -4.0 / 255.0, 4.0 / 255.0) * preserve * lumaStrength;
    const float3 rawChroma = rgbDelta - lumaDelta;
    // A common scale keeps the signed chroma correction neutral in luma.
    const float peak = max(abs(rawChroma.x), max(abs(rawChroma.y), abs(rawChroma.z)));
    const float3 safeChroma = rawChroma * min(1.0, (8.0 / 255.0) / max(peak, 1e-6)) * chromaStrength;
    OUTPUT[pixel] = float4(saturate(original.rgb + weight * (safeLuma + safeChroma)), original.a);
}
