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

int4 FitFootprint(int4 rect, int2 source, int2 output, int radius) {
    const int4 affected = clamp(int4(
        FitStart(rect.x - radius, source.x, output.x),
        FitStart(rect.y - radius, source.y, output.y),
        FitStart(rect.z + radius - 1, source.x, output.x),
        FitStart(rect.w + radius - 1, source.y, output.y)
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
    // VL and UL retain each feature layer across frames. Only changed
    // samples and their accumulated filter radius need to be rebuilt.
    int4 pixels = Expand(dirty, int(passIndex + 1u), source);
    if (AnimePasses == 4u && passIndex < 3u) {
        // L overwrites layer 1 with layer 3. Restore every scratch pixel
        // overwritten by layer 1, using the persistent layer 2 texture.
        const int4 middle = Aligned(Expand(dirty, 2, source), 8, source);
        const int4 scratch = Aligned(Expand(middle, 1, source), 16, source);
        pixels = passIndex == 1u ? middle : scratch;
    }
    return InGroups(pixels, passIndex == 0u ? 16 : 8);
}

uint NetworkPasses() {
    return AnimePasses == 0u ? 6u : AnimePasses;
}

// A pass sees one shared rectangle list in the order used by the drawers.
// Every filter reads the working surface unless the renderer explicitly
// excludes its stage from the regional plan.
int4 PassFootprint(uint passIndex, int4 dirty) {
    const int2 source = int2(SourceSize);
    const int2 output = int2(FitSize);
    const int2 doubled = 2 * source;
    const uint network = NetworkPasses();
    const int4 native = Aligned(Expand(dirty, int(network), source) * 2, 16, doubled);
    int4 result = 0;
    [branch] if (passIndex < network) {
        if (AnimePasses != 0u) {
            result = AnimeFootprint(passIndex, dirty, source);
        } else {
            // CuNNy reuses feature maps. Include every source group needed
            // by the aligned 2x output, growing one group per earlier pass.
            result = Expand(InGroups(native, 16), 5 - int(passIndex), int2((SourceSize + 7u) / 8u));
        }
    } else {
        // Bicubic has four taps. The two-pass reconstruction filter uses
        // up to eight taps per axis, including its downscale cutoff.
        const int4 art = FitPasses == 0u ? native :
            FitFootprint(native, doubled, output, FitPasses == 2u ? 4 : 2);
        if (passIndex < network + FitPasses) {
            // Horizontal reconstruction preserves the input row index.
            const int4 rows = int4(art.x, native.y, art.z, native.w);
            result = InGroups(FitPasses == 2u && passIndex == network ? rows : art, 16);
        }
#ifdef VN_PLAN_DIALOGUE
        else {
            const uint stage = passIndex - network - FitPasses;
            const int stride = int(max(1u, (SourceSize.y + 720u) / 1440u));
            const int pitch = stride * 32;
            const int2 tileCount = int2((SourceSize + uint(pitch) - 1u) / uint(pitch));
            const uint halfPitch = uint(pitch) >> 1;
            const int2 maskSize = int2((SourceSize + halfPitch - 1u) / halfPitch);
            const int4 fragments = InGroups(Expand(dirty, 3 * stride, source), pitch);
            const int4 neighbors = Expand(fragments, 1, tileCount);
            const int4 pixels = min(neighbors * pitch, source.xyxy);
            const int4 ink = int4(uint2(pixels.xy) * FitSize / SourceSize,
                (uint2(pixels.zw) * FitSize + SourceSize - 1u) / SourceSize);
            result = stage == 0u ? fragments :
                (stage == 1u ? InGroups(min(neighbors * 2, maskSize.xyxy), 8) :
                InGroups(Enclose(art, Expand(ink, 1, output)), 8));
        }
#endif
    }
    return result;
}

void DirectPlan(uint passIndex, int4 rect, uint depth) {
    Origins.Store2(passIndex * 80u, uint2(rect.xy));
    Arguments.Store3(passIndex * 12u, uint3(rect.zw - rect.xy, depth));
}

[numthreads(1, 1, 1)]
void Plan(uint3 group : SV_GroupID) {
    const uint passIndex = group.x;
    const uint depth = (passIndex == NetworkPasses() + FitPasses) ? 4u : 1u;
    const int4 canvas = int4(0, 0, SourceSize);
    if (Decisions[DenseWord] != 0u) {
        DirectPlan(passIndex, PassFootprint(passIndex, canvas), depth);
        return;
    }
    // Group the same dirty tiles in quadrants, four bands by row or
    // column, or up to four individual occupied cells. Every pass makes
    // the same choice in source space before expanding its own filters.
    int4 candidates[16];
    [unroll] for (uint k = 0; k < 16; ++k) candidates[k] = 0;
    int4 envelope = 0;
    uint occupied = 0;
    [loop] for (uint i = 0; i < 16u; ++i) {
        const uint p = i * 4u;
        const int4 r = int4(Decisions[p], Decisions[p + 1], Decisions[p + 2], Decisions[p + 3]);
        if (r.z == 0) continue;
        const uint quadrant = ((i >> 1u) & 1u) | ((i >> 2u) & 2u);
        const uint row = 4u + (i >> 2u);
        const uint column = 8u + (i & 3u);
        candidates[quadrant] = Enclose(candidates[quadrant], r);
        candidates[row] = Enclose(candidates[row], r);
        candidates[column] = Enclose(candidates[column], r);
        if (occupied < 4u) candidates[12u + occupied] = r;
        ++occupied;
        envelope = Enclose(envelope, r);
    }
    if (occupied <= 1u) {
        DirectPlan(passIndex, occupied ? PassFootprint(passIndex, envelope) : 0, depth);
        return;
    }
    uint best = 0;
    uint separateArea = 0xffffffffu;
    [loop] for (uint first = 0; first < (occupied <= 4u ? 16u : 12u); first += 4u) {
        uint cost = 0;
        [unroll] for (uint j = 0; j < 4u; ++j) {
            const int4 r = candidates[first + j];
            if (r.z > 0) cost += Area(InGroups(Expand(r, 16, int2(SourceSize)), 16));
        }
        if (cost < separateArea) {
            separateArea = cost;
            best = first;
        }
    }
    int4 bins[4];
    uint count = 0;
    [unroll] for (uint j = 0; j < 4u; ++j) {
        bins[j] = 0;
        int4 chosen = candidates[best + j];
        if (chosen.z > 0) bins[count++] = chosen;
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
        Origins.Store4(passIndex * 80u + (region + 1u) * 16u, uint4(rect.xy, rect.zw - rect.xy));
        groups += Area(rect);
    }
    const uint row = min(groups, max(64u, (groups + 65534u) / 65535u));
    Origins.Store2(passIndex * 80u, uint2(0xffffffffu, (row << 3u) | count));
    Arguments.Store3(passIndex * 12u, uint3(row, (groups + row - 1u) / row, depth));
}
