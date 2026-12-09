// SPDX-License-Identifier: GPL-3.0-only
// Reference retained for the independent ABI-1 and two-slot experiments.
cbuffer Geometry : register(b0) {
    uint2 SourceSize;
    uint2 FitSize;
    uint HasFit;
    uint ForceFull;
    uint MaxDispatchPercent;
    uint Padding;
};

Texture2D<float4> Previous : register(t0);
Texture2D<float4> Current : register(t1);
RWBuffer<uint> Bounds : register(u0);
Buffer<uint> Decisions : register(t2);
RWByteAddressBuffer Origins : register(u1);
RWByteAddressBuffer Arguments : register(u2);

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
    if (different) {
        InterlockedOr(TileChanged, 1u);
    }
    GroupMemoryBarrierWithGroupSync();

    if (index == 0 && TileChanged != 0u) {
        const uint2 farCorner = min(tileStart + 16u, SourceSize);
        InterlockedMin(Bounds[0], tileStart.x);
        InterlockedMin(Bounds[1], tileStart.y);
        InterlockedMax(Bounds[2], farCorner.x);
        InterlockedMax(Bounds[3], farCorner.y);
    }
}

int4 Expand(int4 rect, int size, int2 canvas) {
    return clamp(rect + int4(-size, -size, size, size), 0, canvas.xyxy);
}

int4 Aligned(int4 rect, int width, int2 canvas) {
    return clamp((rect + int4(0, 0, width - 1, width - 1)) / width * width, 0, canvas.xyxy);
}

int FitStart(int texel, int inputWidth, int outputWidth) {
    // Sizes are limited to 16384. No product in this expression can overflow int32.
    const int numerator = 2 * outputWidth * texel + outputWidth - inputWidth;
    const int denominator = 2 * inputWidth;
    return numerator / denominator + int(numerator % denominator > 0);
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

uint4 DispatchFor(int4 rect, int tile) {
    return uint4(rect.xy / tile, (rect.zw - rect.xy + tile - 1) / tile);
}

void WritePlan3D(int passIndex, uint4 plan, uint depth) {
    Origins.Store2(passIndex * 8, plan.xy);
    Arguments.Store3(passIndex * 12, uint3(plan.zw, depth));
}

void WritePlan(int passIndex, uint4 plan) {
    WritePlan3D(passIndex, plan, 1);
}

#ifdef VN_PLAN_DIALOGUE
void PlanDialogue() {
    const int2 source = int2(SourceSize);
    const int2 output = int2(FitSize);
    const int stride = max(1, (source.y + 720) / 1440);
    const int pitch = stride * 32;
    const int2 tileCount = (source + pitch - 1) / pitch;
    const int2 maskSize = (source + pitch / 2 - 1) / (pitch / 2);

    if (ForceFull == 0 && Decisions[0] == 0xffffffffu) {
        WritePlan3D(7, 0, 4);
        WritePlan(8, 0);
        WritePlan(9, 0);
        return;
    }
    const int4 dirty = ForceFull != 0 ? int4(0, 0, source) :
        int4(Decisions[0], Decisions[1], Decisions[2], Decisions[3]);
    // Each fragment samples three extra source samples along its reading
    // direction. Each confirmed half-cell also consults the adjacent tiles.
    const int4 samples = Expand(dirty, 3 * stride, source);
    const int4 fragmentTiles = int4(samples.xy / pitch, (samples.zw + pitch - 1) / pitch);
    const int4 neighbors = Expand(fragmentTiles, 1, tileCount);
    const int4 mask = min(neighbors * 2, maskSize.xyxy);
    WritePlan3D(7, DispatchFor(fragmentTiles, 1), 4);
    WritePlan(8, DispatchFor(Aligned(mask, 8, maskSize), 8));

    const int4 pixels = min(neighbors * pitch, source.xyxy);
    const int4 ink = int4(pixels.xy * output / source, (pixels.zw * output + source - 1) / source);
    // Include the underlying art even where the old and new mask are zero.
    const int2 nativeSize = source * 2;
    const int4 native = Aligned(Expand(dirty, 6, source) * 2, 16, nativeSize);
    const int4 art = FitFootprint(native, nativeSize, output);
    const int4 inkWithRounding = Expand(ink, 1, output);
    const int4 affected = int4(min(inkWithRounding.xy, art.xy), max(inkWithRounding.zw, art.zw));
    WritePlan(9, DispatchFor(Aligned(affected, 8, output), 8));
}
#endif

[numthreads(1, 1, 1)]
void Plan() {
#ifdef VN_PLAN_DIALOGUE
    PlanDialogue();
#endif
    const uint nativePasses = 6;
    const uint passCount = nativePasses + HasFit;
    const uint2 fullNative = (SourceSize + 7u) / 8u;
    const uint2 fullFit = (FitSize + 15u) / 16u;
    const uint fullGroupCount = fullNative.x * fullNative.y * nativePasses
        + fullFit.x * fullFit.y * HasFit;

    if (ForceFull == 0u && Decisions[0] == 0xffffffffu) {
        [loop]
        for (uint passIndex = 0; passIndex < passCount; ++passIndex) {
            WritePlan(passIndex, uint4(0, 0, 0, 0));
        }
        return;
    }

    // A full dispatch also fills every cached output on the first input.
    if (ForceFull != 0u) {
        [loop]
        for (uint passIndex = 0; passIndex < passCount; ++passIndex) {
            WritePlan(passIndex, uint4(0, 0, passIndex < nativePasses ? fullNative : fullFit));
        }
        return;
    }

    const int4 dirty = int4(Decisions[0], Decisions[1], Decisions[2], Decisions[3]);
    const int2 source = int2(SourceSize);
    const int2 nativeSize = source * 2;
    const int4 native = Aligned(Expand(dirty, 6, source) * 2, 16, nativeSize);
    uint4 region[7];
    region[5] = DispatchFor(native, 16);
    uint groups = region[5].z * region[5].w;
    int4 need = native / 2;
    [unroll]
    for (int passIndex = 4; passIndex >= 0; --passIndex) {
        need = Aligned(Expand(need, 1, source), 8, source);
        region[passIndex] = DispatchFor(need, 8);
        groups += region[passIndex].z * region[passIndex].w;
    }
    if (HasFit != 0u) {
        region[6] = DispatchFor(FitFootprint(native, nativeSize, int2(FitSize)), 16);
        groups += region[6].z * region[6].w;
    }
    const bool tooLarge = groups * 100u >= fullGroupCount * MaxDispatchPercent;
    [loop]
    for (uint passIndex = 0; passIndex < passCount; ++passIndex) {
        WritePlan(passIndex, tooLarge
            ? uint4(0, 0, passIndex < nativePasses ? fullNative : fullFit)
            : region[passIndex]);
    }
}
