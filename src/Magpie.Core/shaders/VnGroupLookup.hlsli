// SPDX-License-Identifier: GPL-3.0-only
// Each 80-byte record contains a 16-byte header followed by four rectangles.
// Each drawer binds a subview beginning with its own first pass.
// The effect compiler embeds the same function in generated MagpieFX shaders.
#ifndef VN_HLSL_SOURCE
#define VN_HLSL_SOURCE(code) code
#endif
VN_HLSL_SOURCE(
uint3 VnResolveSparse(ByteAddressBuffer origins, uint passIndex, uint3 group, uint packed) {
    uint ordinal = group.y * (packed >> 3u) + group.x;
    uint first = passIndex * 80u + 16u;
    uint count = packed & 7u;
    uint4 rectangles[4];
    uint chosen = 4u;
    uint2 at = 0u;
    [unroll] for (uint i = 0; i < 4u; ++i) {
        uint4 rect = i < count ? origins.Load4(first + i * 16u) : uint4(0, 0, 0, 0);
        rectangles[i] = rect;
        if (chosen == 4u) {
            uint area = rect.z * rect.w;
            if (ordinal < area) {
                uint width = max(1u, rect.z);
                at = rect.xy + uint2(ordinal % width, ordinal / width);
                chosen = i;
            } else {
                ordinal -= area;
            }
        }
    }
    // A shared filter halo belongs to the first rectangle that contains it.
    bool skip = chosen == 4u;
    [unroll] for (uint previous = 0; previous < 3u; ++previous) {
        uint4 earlier = rectangles[previous];
        skip = skip || (previous < chosen && all(at - earlier.xy < earlier.zw));
    }
    return uint3(at, skip ? 0xffffffffu : group.z);
}
uint3 VnResolveGroup(ByteAddressBuffer origins, uint passIndex, uint3 group) {
    uint2 header = origins.Load2(passIndex * 80u);
    uint3 result = uint3(group.xy + header, group.z);
    [branch] if (header.x == 0xffffffffu) result = VnResolveSparse(origins, passIndex, group, header.y);
    return result;
}
)
#undef VN_HLSL_SOURCE
