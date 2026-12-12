// SPDX-License-Identifier: GPL-3.0-only
#include "VnRegionGeometry.hlsli"

Texture2D<float4> Previous : register(t0);
Texture2D<float4> Current : register(t1);
RWBuffer<uint> Bounds : register(u0);

// A positive result goes straight to the complete graph. Every other frame is
// still compared pixel for pixel, including single-pixel changes between probes.
RWByteAddressBuffer CompareArguments : register(u3);
groupshared uint SampleChanges[4];

[numthreads(8, 8, 1)]
void Probe(uint3 thread : SV_GroupThreadID, uint index : SV_GroupIndex) {
    // Exactly one probe group precedes every comparison. Start each
    // quadrant empty before the tile dispatch atomically expands it.
    if (index < 16) Bounds[index] = (index & 2u) ? 0u : 0xffffffffu;
    if (index < 4) SampleChanges[index] = 0;
    GroupMemoryBarrierWithGroupSync();
    const uint2 p = min((thread.xy * 2u + 1u) * SourceSize / 16u, SourceSize - 1u);
    if (any(Previous.Load(int3(p, 0)) != Current.Load(int3(p, 0)))) {
        const uint quadrant = uint(thread.x >= 4u) + 2u * uint(thread.y >= 4u);
        InterlockedAdd(SampleChanges[quadrant], 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    if (index == 0) {
        uint spread = 0;
        [unroll] for (uint i = 0; i < 4; ++i) spread += uint(SampleChanges[i] >= 5u);
        bool dense = spread >= 3;
        Bounds[16] = uint(dense);
        CompareArguments.Store3(0, uint3(dense ? uint2(0, 0) : (SourceSize + 15u) / 16u, 1));
    }
}
