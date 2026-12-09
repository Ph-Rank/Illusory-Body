// SPDX-License-Identifier: GPL-3.0-only
// Explicit scRGB to encoded SDR mapping for opaque WGC sources.

Texture2D<float4> Source : register(t0);
RWTexture2D<unorm float4> Output : register(u0);

cbuffer Settings : register(b0) {
    uint2 Size;
    float WhiteScale;
    float Knee;
    uint UseShoulder;
    uint3 Padding;
};

float FiniteOrZero(float value) {
    return isfinite(value) ? value : 0.0;
}

float3 FitNegativeGamut(float3 color) {
    const float lowest = min(color.r, min(color.g, color.b));
    if (lowest >= 0.0) {
        return color;
    }
    const float luminance = dot(color, float3(0.2126, 0.7152, 0.0722));
    if (luminance <= 0.0) {
        return 0.0;
    }
    // Move toward the D65 neutral at the same luminance until all channels are nonnegative.
    return max(0.0, luminance + (color - luminance) * (luminance / (luminance - lowest)));
}

float3 NormalizeRange(float3 color) {
    if (UseShoulder == 0) {
        return saturate(color);
    }
    const float peak = max(color.r, max(color.g, color.b));
    if (peak <= Knee) {
        return color;
    }
    const float excess = peak - Knee;
    const float room = 1.0 - Knee;
    const float rolledPeak = Knee + room * excess / (room + excess);
    // A common scale keeps linear channel ratios for colors already inside the gamut.
    return color * (rolledPeak / peak);
}

float EncodeSrgb(float value) {
    return value <= 0.0031308 ? 12.92 * value : 1.055 * pow(value, 1.0 / 2.4) - 0.055;
}

[numthreads(16, 16, 1)]
void Main(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size)) {
        return;
    }
    const float4 input = Source.Load(int3(id.xy, 0));
    const float3 linearSrgb = float3(FiniteOrZero(input.r), FiniteOrZero(input.g),
                                    FiniteOrZero(input.b)) * WhiteScale;
    const float3 sdr = saturate(NormalizeRange(FitNegativeGamut(linearSrgb)));
    const float4 encoded = float4(EncodeSrgb(sdr.r), EncodeSrgb(sdr.g), EncodeSrgb(sdr.b),
                                  saturate(FiniteOrZero(input.a)));
    // Place values at code centers before the typed store, including half-alpha ties.
    Output[id.xy] = round(saturate(encoded) * 255.0) / 255.0;
}
