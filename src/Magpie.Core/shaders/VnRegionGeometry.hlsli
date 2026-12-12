// SPDX-License-Identifier: GPL-3.0-only
cbuffer Geometry : register(b0) {
    uint2 SourceSize;
    uint2 FitSize;
    uint HasFit;
    uint ForceFull;
    uint MaxDispatchPercent;
    uint AnimePasses;
};
