// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <string_view>

namespace Magpie {

inline constexpr std::string_view VN_BITMAP_STAGE_SHADER = R"VN_BITMAP(
Texture2D<float4> Original : register(t0);
RWTexture2D<unorm float4> Fitted : register(u0);

cbuffer BitmapRegion : register(b0) {
    uint2 SourceOrigin;
    uint2 RegionSize;
    uint IntegerScale;
    uint3 Padding;
};

[numthreads(16, 16, 1)]
void Main(uint3 dispatch : SV_DispatchThreadID) {
    if (any(dispatch.xy >= RegionSize)) {
        return;
    }
    const uint2 sourcePixel = SourceOrigin + dispatch.xy / IntegerScale;
    const uint2 targetPixel = SourceOrigin * IntegerScale + dispatch.xy;
    Fitted[targetPixel] = float4(Original.Load(int3(sourcePixel, 0)).rgb, 1.0);
}
)VN_BITMAP";

inline constexpr std::string_view VN_BITMAP_EFFECTIVE_SHADER = R"VN_GRID(
// SPDX-License-Identifier: GPL-3.0-only
// Lab-only 2 captured pixels -> 3 fitted pixels. Validate all cells before any write.
Texture2D<float4> Original : register(t0);
Buffer<uint> Checked : register(t1);
RWBuffer<uint> Checking : register(u0);
RWTexture2D<unorm float4> Fitted : register(u1);

cbuffer CellRegion : register(b0) {
    uint2 SourceOrigin;
    uint2 FittedOrigin;
    uint2 Cells;
    uint2 Padding;
};

static const uint MaxRGB = 0xFFFFFFu;
groupshared uint4 Local[64];

uint3 Codes(uint2 xy) {
    return uint3(round(Original.Load(int3(xy, 0)).rgb * 255.0));
}

uint RGB(uint2 xy) {
    const uint3 b = Codes(xy);
    return b.x | (b.y << 8) | (b.z << 16);
}

uint3 Unpack(uint color) {
    return uint3(color & 255u, (color >> 8) & 255u, color >> 16);
}

[numthreads(8, 8, 1)]
void Validate(uint3 dispatch : SV_DispatchThreadID, uint index : SV_GroupIndex) {
    uint4 state = 0;
    if (all(dispatch.xy < Cells)) {
        const uint2 base = SourceOrigin + dispatch.xy * 2;
        const uint anchor = RGB(base);
        const bool mismatch = RGB(base + uint2(1, 0)) != anchor ||
            RGB(base + uint2(0, 1)) != anchor || RGB(base + uint2(1, 1)) != anchor;
        const bool alternate = anchor != RGB(SourceOrigin);
        state = uint4(mismatch, alternate ? anchor : 0, alternate ? MaxRGB - anchor : 0, alternate);
    }
    Local[index] = state;
    GroupMemoryBarrierWithGroupSync();
    for (uint stride = 32; stride > 0; stride /= 2) {
        if (index < stride) {
            const uint4 other = Local[index + stride];
            Local[index].xyz = max(Local[index].xyz, other.xyz);
            Local[index].w += other.w;
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (index == 0) {
        InterlockedOr(Checking[0], Local[0].x);
        InterlockedMax(Checking[1], Local[0].y);
        InterlockedMax(Checking[2], Local[0].z);
        InterlockedAdd(Checking[3], Local[0].w);
    }
}

[numthreads(8, 8, 1)]
void Paint(uint3 dispatch : SV_DispatchThreadID) {
    if (any(dispatch.xy >= Cells) || Checked[0] || !Checked[3] ||
        Checked[1] != MaxRGB - Checked[2]) {
        return;
    }
    const int3 contrast = abs(int3(Unpack(Checked[1])) - int3(Codes(SourceOrigin)));
    if (max(contrast.x, max(contrast.y, contrast.z)) < 48) {
        return;
    }
    const uint2 base = SourceOrigin + dispatch.xy * 2;
    const uint2 fitted = FittedOrigin + dispatch.xy * 3;
    const float4 rgb = float4(Original.Load(int3(base, 0)).rgb, 1.0);
    [unroll]
    for (uint y = 0; y < 3; ++y) {
        [unroll]
        for (uint x = 0; x < 3; ++x) {
            Fitted[fitted + uint2(x, y)] = rgb;
        }
    }
}
)VN_GRID";

}
