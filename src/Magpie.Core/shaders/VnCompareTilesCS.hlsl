// SPDX-License-Identifier: GPL-3.0-only
#include "VnRegionGeometry.hlsli"

Texture2D<float4> Previous : register(t0);
Texture2D<float4> Current : register(t1);
RWBuffer<uint> Bounds : register(u0);

groupshared uint TileChanged;

[numthreads(8, 8, 1)]
void Compare(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint index : SV_GroupIndex) {
    if (index == 0) {
        TileChanged = 0;
    }
    GroupMemoryBarrierWithGroupSync();

    const uint2 tileStart = group.xy * 16u;
    bool different = false;
    [unroll]
    for (uint y = 0; y < 16; y += 8) {
        [unroll]
        for (uint x = 0; x < 16; x += 8) {
            const uint2 p = tileStart + thread.xy + uint2(x, y);
            if (all(p < SourceSize)) {
                different = different || any(Previous.Load(int3(p, 0)) != Current.Load(int3(p, 0)));
            }
        }
    }
    // First observer owns the tile. No readback or second group
    // barrier is needed and equal tiles never write the global buffer.
    if (different) {
        uint observed;
        InterlockedOr(TileChanged, 1u, observed);
        if (observed) return;
        const uint2 farCorner = min(tileStart + 16u, SourceSize);
        const uint2 grid = (SourceSize + 15u) / 16u;
        // floor(4 * group / grid) without division. Rounding an odd
        // dimension must preserve the original quadrant boundary.
        const uint2 p = group.xy * 4u;
        const uint2 cell = uint2(p >= grid) + uint2(p >= grid * 2u) + uint2(p >= grid * 3u);
        const uint offset = 4u * (cell.y * 4u + cell.x);
        InterlockedMin(Bounds[offset], tileStart.x);
        InterlockedMin(Bounds[offset + 1], tileStart.y);
        InterlockedMax(Bounds[offset + 2], farCorner.x);
        InterlockedMax(Bounds[offset + 3], farCorner.y);
    }
}
