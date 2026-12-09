// SPDX-License-Identifier: GPL-3.0-only

//!MAGPIE EFFECT
//!VERSION 4

//!TEXTURE
Texture2D INPUT;

//!TEXTURE
Texture2D OUTPUT;

//!TEXTURE
//!WIDTH OUTPUT_WIDTH
//!HEIGHT INPUT_HEIGHT
//!FORMAT R16G16B16A16_FLOAT
Texture2D Rows;

//!COMMON

float Sinc(float x) {
    const float angle = 3.14159265359 * x;
    return abs(x) < 1e-4 ? 1.0 : sin(angle) / angle;
}

float Weight(float distance, float cutoff) {
    const float x = distance / cutoff;
    // Two lobes limit the support and avoid the long ringing tails of a larger window.
    return abs(x) < 2.0 ? Sinc(x) * Sinc(x * 0.5) : 0;
}

//!PASS 1
//!DESC Horizontal reconstruction
//!STYLE PS
//!IN INPUT
//!OUT Rows

float3 SourceColor(int x, int y, int width) {
    return INPUT.Load(int3(clamp(x, 0, width - 1), y, 0)).rgb;
}

float4 Pass1(float2 pos) {
    const int2 input = GetInputSize();
    const int2 output = int2(GetOutputSize().x, input.y);
    const int2 target = min(int2(pos * output), output - 1);
    const float ratio = float(input.x) / output.x;
    const float centre = (target.x + 0.5) * ratio - 0.5;
    const int left = int(floor(centre));
    // Broaden the reconstruction filter when reducing a neural 2x result.
    const float cutoff = lerp(1.0, clamp(ratio, 1.0, 2.0), 0.75);
    const int taps = int(ceil(2.0 * cutoff));
    const float clampStrength = ratio < 1.0 ? 0.9 : 0.8;
    float3 sum = 0;
    float weights = 0;
    for (int offset = 1 - taps; offset <= taps; ++offset) {
        const float weight = Weight(centre - (left + offset), cutoff);
        sum += SourceColor(left + offset, target.y, input.x) * weight;
        weights += weight;
    }
    const float3 a = SourceColor(left, target.y, input.x);
    const float3 b = SourceColor(left + 1, target.y, input.x);
    const float3 color = sum / max(weights, 1e-5);
    return float4(lerp(color, clamp(color, min(a, b), max(a, b)), clampStrength), 1);
}

//!PASS 2
//!DESC Vertical reconstruction
//!STYLE PS
//!IN Rows
//!OUT OUTPUT

float4 Pass2(float2 pos) {
    const int2 output = GetOutputSize();
    const int inputHeight = GetInputSize().y;
    const int2 target = min(int2(pos * output), output - 1);
    const float ratio = float(inputHeight) / output.y;
    const float centre = (target.y + 0.5) * ratio - 0.5;
    const int top = int(floor(centre));
    // Broaden the reconstruction filter when reducing a neural 2x result.
    const float cutoff = lerp(1.0, clamp(ratio, 1.0, 2.0), 0.75);
    const int taps = int(ceil(2.0 * cutoff));
    const float clampStrength = ratio < 1.0 ? 0.9 : 0.8;
    float3 sum = 0;
    float weights = 0;
    for (int offset = 1 - taps; offset <= taps; ++offset) {
        const float weight = Weight(centre - (top + offset), cutoff);
        sum += Rows.Load(int3(target.x, clamp(top + offset, 0, inputHeight - 1), 0)).rgb * weight;
        weights += weight;
    }
    const float3 a = Rows.Load(int3(target.x, clamp(top, 0, inputHeight - 1), 0)).rgb;
    const float3 b = Rows.Load(int3(target.x, clamp(top + 1, 0, inputHeight - 1), 0)).rgb;
    const float3 color = sum / max(weights, 1e-5);
    const float3 result = lerp(color, clamp(color, min(a, b), max(a, b)), clampStrength);
    return float4(saturate(result), 1);
}
