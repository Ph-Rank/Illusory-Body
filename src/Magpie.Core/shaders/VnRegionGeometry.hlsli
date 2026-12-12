// SPDX-License-Identifier: GPL-3.0-only
cbuffer Geometry : register(b0) {
    uint2 SourceSize;
    uint2 FitSize;
    uint FitPasses;
    uint MaxDispatchPercent;
    uint AnimePasses;
};

// Sixteen half-open bounds, followed by the fast dense-frame decision.
// The dispatch ABI still exposes at most four rectangles to each effect.
static const uint DenseWord = 64u;
