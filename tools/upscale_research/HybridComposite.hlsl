// SPDX-License-Identifier: GPL-3.0-only

Texture2D<float4> detail : register(t0);
Texture2D<float4> basePatch : register(t1);
RWTexture2D<float4> output : register(u0);

cbuffer Geometry : register(b0) {
    uint4 core;
    uint4 paint;
    uint2 cropOrigin;
    uint feather;
};

[numthreads(8, 8, 1)]
void Composite(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= paint.zw)) return;

    const uint2 pixel = id.xy + paint.xy;
    const float2 sourcePosition = (float2(pixel) + 0.5) * 0.5;
    const float2 distance = max(float2(core.xy) - sourcePosition, sourcePosition - float2(core.zw));
    const float edgeDistance = max(distance.x, distance.y);
    const uint2 detailPixel = pixel - cropOrigin * 2;
    const float4 sample = detail.Load(int3(detailPixel, 0));
    if (edgeDistance <= 0.0) {
        output[pixel] = sample;
    } else if (edgeDistance < feather) {
        const float weight = 1.0 - smoothstep(0.0, float(feather), edgeDistance);
        output[pixel] = lerp(basePatch.Load(int3(id.xy, 0)), sample, weight);
    }
}
