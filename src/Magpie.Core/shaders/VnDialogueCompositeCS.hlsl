// SPDX-License-Identifier: GPL-3.0-only
Texture2D<float4> original : register(t0);
Texture2D<float4> enhanced : register(t1);
Texture2D<float> mask : register(t2);
Texture2D<float4> workingImage : register(t3);
SamplerState linearClamp : register(s0);
RWTexture2D<float4> outputImage : register(u0);
#include "VnDialogueGeometry.hlsli"

float4 Source(int2 pixel) {
	return original.Load(int3(clamp(pixel, 0, int2(sourceSize) - 1), 0));
}

// A redrawn high-resolution edge disagrees with both possible engine stretch
// filters across a neighborhood. An isolated overlap at one texel is insufficient.
float2 StretchError(int2 pixel, uint2 lowSize) {
	pixel = clamp(pixel, 0, int2(sourceSize) - 1);
	float2 uv = (pixel + 0.5) / float2(sourceSize);
	float3 raw = Source(pixel).rgb;
	float3 linearColor = workingImage.SampleLevel(linearClamp, uv, 0).rgb;
	float3 pointColor = workingImage.Load(int3(min(uint2(uv * lowSize), lowSize - 1), 0)).rgb;
	float3 dl = abs(raw - linearColor), dp = abs(raw - pointColor);
	return float2(max(dl.r, max(dl.g, dl.b)), max(dp.r, max(dp.g, dp.b)));
}

[numthreads(8, 8, 1)]
void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
	group = DialogueGroup(2, group);
	if (group.z == 0xffffffffu) return;
	uint3 id = uint3(group.xy * 8u + thread.xy, group.z);
	if (any(id.xy >= outputSize)) return;
	float4 art = enhanced.Load(int3(id.xy, 0));
	int2 p = int2((id.xy + 0.5) * (float2(sourceSize) / float2(outputSize)));
	if (flags & 1) {
		uint2 lowSize;
		workingImage.GetDimensions(lowSize.x, lowSize.y);
		float2 error = StretchError(p, lowSize);
		error = max(error, StretchError(p + int2(1, 0), lowSize));
		error = max(error, StretchError(p - int2(1, 0), lowSize));
		error = max(error, StretchError(p + int2(0, 1), lowSize));
		error = max(error, StretchError(p - int2(0, 1), lowSize));
		art.rgb = lerp(art.rgb, Source(p).rgb, smoothstep(0.035, 0.12, min(error.x, error.y)));
	}

	float evidence = mask.Load(int3(uint2(p) / (16 * stride), 0));
	if (evidence == 0) {
		outputImage[id.xy] = art;
		return;
	}
	float3 native = Source(p).rgb;
	float3 w = Source(p - int2(1, 0)).rgb, n = Source(p - int2(0, 1)).rgb;
	float3 e = Source(p + int2(1, 0)).rgb, s = Source(p + int2(0, 1)).rgb;
	float3 lo = min(native, min(min(w,n), min(e,s))), hi = max(native, max(max(w,n), max(e,s)));
	float3 contrast = hi - lo;
	float edge = smoothstep(0.08, 0.34, evidence == 2 ? max(contrast.r, max(contrast.g, contrast.b))
		: dot(contrast, float3(0.2126, 0.7152, 0.0722)));
	if (!(flags & 2)) {
		// A destination pixel can cover two source pixels on each axis. At
		// fractional zoom their area coverage keeps repeating strokes even.
		float2 footprint = float2(sourceSize) / float2(outputSize);
		float2 start = id.xy * footprint;
		float2 first = floor(start);
		float2 weight = saturate((start + footprint - first - 1.0) / footprint);
		native = original.SampleLevel(linearClamp, (first + weight + 0.5) / sourceSize, 0).rgb;
	}
	outputImage[id.xy] = float4(lerp(art.rgb, native, edge), art.a);
}
