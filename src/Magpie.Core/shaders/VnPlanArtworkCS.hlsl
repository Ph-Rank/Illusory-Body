// SPDX-License-Identifier: GPL-3.0-only
#include "VnRegionGeometry.hlsli"

Buffer<uint> Decisions : register(t2);
RWByteAddressBuffer Origins : register(u1);
RWByteAddressBuffer Arguments : register(u2);

int4 Expand(int4 rect, int size, int2 canvas) {
    return clamp(rect + int4(-size, -size, size, size), 0, canvas.xyxy);
}

int4 Aligned(int4 rect, int width, int2 canvas) {
    const uint4 rounded = uint4(rect + int4(0, 0, width - 1, width - 1)) / uint(width) * uint(width);
    return min(int4(rounded), canvas.xyxy);
}

int FitStart(int texel, int inputWidth, int outputWidth) {
    // Sizes are limited to 16384. No product in this expression can overflow int32.
    const int numerator = 2 * outputWidth * texel + outputWidth - inputWidth;
    const uint denominator = 2u * uint(inputWidth);
    return int((uint(max(numerator, 0)) + denominator - 1u) / denominator);
}

int4 FitFootprint(int4 rect, int2 source, int2 output) {
    const int4 affected = clamp(int4(
        FitStart(rect.x - 2, source.x, output.x),
        FitStart(rect.y - 2, source.y, output.y),
        FitStart(rect.z + 1, source.x, output.x),
        FitStart(rect.w + 1, source.y, output.y)
    ), 0, output.xyxy);
    return Aligned(Expand(affected, 1, output), 16, output);
}

// Every pass gets the same choice of source rectangles. CuNNy's alternating
// scratch textures require the dependency halo for every output group written.
int4 Enclose(int4 a, int4 b) {
    if (any(a.zw <= a.xy)) return b;
    if (any(b.zw <= b.xy)) return a;
    return int4(min(a.xy, b.xy), max(a.zw, b.zw));
}

int4 InGroups(int4 pixels, int tile) {
    return int4(uint2(pixels.xy) / uint(tile), uint2(pixels.zw + tile - 1) / uint(tile));
}

uint Area(int4 rect) {
    int2 extent = max(0, rect.zw - rect.xy);
    return uint(extent.x * extent.y);
}

// All three shipped networks read one neighbouring input texel per layer.
// The first layer writes a 16x16 tile. The final 16x16 output tile covers
// 8x8 source pixels. Bounds are half-open and always clipped at the image edge.
int4 AnimeFootprint(uint passIndex, int4 dirty, int2 source) {
    if (AnimePasses == 4u) {
        // L overwrites layer 1 with layer 3. Restore every scratch pixel
        // overwritten by layer 1, using the persistent layer 2 texture.
        const int4 middle = Aligned(Expand(dirty, 2, source), 8, source);
        const int4 scratch = Aligned(Expand(middle, 1, source), 16, source);
        if (passIndex == 0u) return InGroups(scratch, 16);
        if (passIndex == 1u) return InGroups(middle, 8);
        if (passIndex == 2u) return InGroups(scratch, 8);
        return InGroups(Expand(dirty, 4, source), 8);
    }
    // VL and UL retain each feature layer between frames. Only changed
    // samples and their accumulated filter radius need to be rebuilt.
    const int4 rect = Expand(dirty, int(passIndex + 1u), source);
    return InGroups(rect, passIndex == 0u ? 16 : 8);
}

int4 PassFootprint(uint passIndex, int4 dirty) {
    const int2 source = int2(SourceSize);
    if (AnimePasses != 0u) return AnimeFootprint(passIndex, dirty, source);
    const int2 output = int2(FitSize);
    const int2 doubled = 2 * source;
    const int4 native = Aligned(Expand(dirty, 6, source) * 2, 16, doubled);
    if (passIndex < 6u) {
        // Each earlier layer reads one more texel beyond an aligned block.
        // Rounding that halo to the next full block adds exactly one group.
        return Expand(InGroups(native, 16), int(5u - passIndex), int2((SourceSize + 7u) / 8u));
    }
    const int4 art = FitFootprint(native, doubled, output);
    if (passIndex == 6) return InGroups(art, 16);
#ifdef VN_PLAN_DIALOGUE
    const int stride = int(max(1u, (SourceSize.y + 720u) / 1440u));
    const int pitch = stride * 32;
    const int2 tileCount = int2((SourceSize + uint(pitch) - 1u) / uint(pitch));
    const uint halfPitch = uint(pitch) >> 1;
    const int2 maskSize = int2((SourceSize + halfPitch - 1u) / halfPitch);
    const int4 fragments = InGroups(Expand(dirty, 3 * stride, source), pitch);
    if (passIndex == 7) return fragments;
    const int4 neighbors = Expand(fragments, 1, tileCount);
    if (passIndex == 8) return InGroups(min(neighbors * 2, maskSize.xyxy), 8);
    const int4 pixels = min(neighbors * pitch, source.xyxy);
    const int4 ink = int4(uint2(pixels.xy) * FitSize / SourceSize,
        (uint2(pixels.zw) * FitSize + SourceSize - 1u) / SourceSize);
    return InGroups(Enclose(art, Expand(ink, 1, output)), 8);
#else
    return 0;
#endif
}

void DirectPlan(uint passIndex, int4 rect, uint depth) {
    Origins.Store2(passIndex * 8u, uint2(rect.xy));
    Arguments.Store3(passIndex * 12u, uint3(rect.zw - rect.xy, depth));
}

[numthreads(1, 1, 1)]
void Plan(uint3 group : SV_GroupID) {
    const uint passIndex = group.x;
    const uint depth = (AnimePasses == 0u && passIndex == 7u) ? 4u : 1u;
    const int4 canvas = int4(0, 0, SourceSize);
    if (ForceFull != 0u || Decisions[16] != 0u) {
        DirectPlan(passIndex, PassFootprint(passIndex, canvas), depth);
        return;
    }
    int4 bins[4];
    [unroll] for (uint slot = 0; slot < 4; ++slot) bins[slot] = 0;
    int4 envelope = 0;
    uint count = 0;
    uint separateArea = 0;
    [unroll] for (uint i = 0; i < 4; ++i) {
        const uint p = i * 4u;
        int4 r = int4(Decisions[p], Decisions[p + 1], Decisions[p + 2], Decisions[p + 3]);
        if (r.x >= 0) {
            bins[count++] = r;
            envelope = Enclose(envelope, r);
            separateArea += Area(InGroups(Expand(r, 16, int2(SourceSize)), 16));
        }
    }
    if (count == 0u) {
        DirectPlan(passIndex, 0, depth);
        return;
    }
    // These costs select a schedule only. A missed sample or an inaccurate
    // proxy can increase work but can never mark changed pixels as unchanged.
    const uint joinedArea = Area(InGroups(Expand(envelope, 16, int2(SourceSize)), 16));
    const bool split = count > 1u && separateArea * 100u < joinedArea * 75u;
    const uint chosenArea = split ? separateArea : joinedArea;
    if (chosenArea * 100u >= Area(InGroups(canvas, 16)) * MaxDispatchPercent) {
        DirectPlan(passIndex, PassFootprint(passIndex, canvas), depth);
        return;
    }
    if (!split) {
        DirectPlan(passIndex, PassFootprint(passIndex, envelope), depth);
        return;
    }
    // Flatten only the small rectangles. At most one partial row is issued,
    // even when a narrow HUD change and a wide line of text differ in shape.
    uint groups = 0;
    [loop] for (uint region = 0; region < count; ++region) {
        int4 rect = PassFootprint(passIndex, bins[region]);
        Origins.Store4(80u + (passIndex * 4u + region) * 16u, uint4(rect.xy, rect.zw - rect.xy));
        groups += Area(rect);
    }
    const uint row = min(groups, max(64u, (groups + 65534u) / 65535u));
    Origins.Store2(passIndex * 8u, uint2(0xffffffffu, (row << 3u) | count));
    Arguments.Store3(passIndex * 12u, uint3(row, (groups + row - 1u) / row, depth));
}
