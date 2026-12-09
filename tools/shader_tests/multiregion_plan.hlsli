// Replaces the final planning stage of the production single-region test shader.

int4 Enclose(int4 a, int4 b) {
    if (a.x < 0) return b;
    if (b.x < 0) return a;
    return int4(min(a.xy, b.xy), max(a.zw, b.zw));
}

int4 ReadBin(uint index) {
    const uint first = index * 4u;
    return int4(Decisions[first], Decisions[first + 1], Decisions[first + 2], Decisions[first + 3]);
}

uint MakeRegion(int4 dirty, out uint4 passes[7]) {
    if (dirty.x < 0) {
        [unroll]
        for (uint index = 0; index < 7; ++index) passes[index] = 0;
        return 0;
    }

    const int2 source = int2(SourceSize);
    const int2 nativeSize = source * 2;
    const int4 native = Aligned(Expand(dirty, 6, source) * 2, 16, nativeSize);
    passes[5] = DispatchFor(native, 16);
    uint groups = passes[5].z * passes[5].w;
    int4 need = native / 2;
    [unroll]
    for (int index = 4; index >= 0; --index) {
        need = Aligned(Expand(need, 1, source), 8, source);
        passes[index] = DispatchFor(need, 8);
        groups += passes[index].z * passes[index].w;
    }
    passes[6] = HasFit ? DispatchFor(FitFootprint(native, nativeSize, int2(FitSize)), 16) : 0;
    return groups + passes[6].z * passes[6].w;
}

void WritePlan(uint halfIndex, uint passIndex, uint4 plan) {
    Origins.Store2(halfIndex * 64 + passIndex * 8, plan.xy);
    Arguments.Store3((halfIndex * 7 + passIndex) * 12, uint3(plan.zw, 1));
}

[numthreads(1, 1, 1)]
void Plan() {
    const uint nativePasses = 6;
    const uint passCount = nativePasses + HasFit;
    const uint2 fullNative = (SourceSize + 7u) / 8u;
    const uint2 fullFit = (FitSize + 15u) / 16u;

    if (ForceFull == 0u) {
        const int4 topLeft = ReadBin(0);
        const int4 topRight = ReadBin(1);
        const int4 bottomLeft = ReadBin(2);
        const int4 bottomRight = ReadBin(3);
        const int4 top = Enclose(topLeft, topRight);
        const int4 bottom = Enclose(bottomLeft, bottomRight);
        const int4 overall = Enclose(top, bottom);

        if (overall.x < 0) {
            [loop]
            for (uint passIndex = 0; passIndex < passCount; ++passIndex) {
                WritePlan(0, passIndex, 0);
                WritePlan(1, passIndex, 0);
            }
            return;
        }

        uint4 chosenA[7];
        uint4 chosenB[7];
        uint chosenGroups = MakeRegion(overall, chosenA);
        uint bestScore = chosenGroups;
        [unroll]
        for (uint index = 0; index < 7; ++index) chosenB[index] = 0;

        // Padding now supplies a group-equivalent penalty for selecting another region.
        // Every compare tile changed at most one quadrant. The two proposals therefore
        // cover every changed tile even when a tile falls directly on the center line.
        const int4 left = Enclose(topLeft, bottomLeft);
        const int4 right = Enclose(topRight, bottomRight);
        [unroll]
        for (uint axis = 0; axis < 2; ++axis) {
            const int4 a = axis == 0 ? top : left;
            const int4 b = axis == 0 ? bottom : right;
            if (a.x >= 0 && b.x >= 0) {
                uint4 candidateA[7];
                uint4 candidateB[7];
                const uint groups = MakeRegion(a, candidateA) + MakeRegion(b, candidateB);
                const uint score = groups + Padding;
                if (score < bestScore) {
                    bestScore = score;
                    chosenGroups = groups;
                    [unroll]
                    for (uint passIndex = 0; passIndex < 7; ++passIndex) {
                        chosenA[passIndex] = candidateA[passIndex];
                        chosenB[passIndex] = candidateB[passIndex];
                    }
                }
            }
        }

        const uint fullGroups = fullNative.x * fullNative.y * nativePasses
            + fullFit.x * fullFit.y * HasFit;
        if (chosenGroups * 100u < fullGroups * MaxDispatchPercent) {
            [loop]
            for (uint passIndex = 0; passIndex < passCount; ++passIndex) {
                WritePlan(0, passIndex, chosenA[passIndex]);
                WritePlan(1, passIndex, chosenB[passIndex]);
            }
            return;
        }
    }

    [loop]
    for (uint passIndex = 0; passIndex < passCount; ++passIndex) {
        WritePlan(0, passIndex, uint4(0, 0, passIndex < nativePasses ? fullNative : fullFit));
        WritePlan(1, passIndex, 0);
    }
}
