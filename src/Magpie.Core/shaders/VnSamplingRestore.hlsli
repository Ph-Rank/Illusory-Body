// SPDX-License-Identifier: GPL-3.0-only
cbuffer CaptureDimensions : register(b0) {
	uint2 Size;
	uint RecoveryEnabled;
	uint Reserved;
};

#define TAP_COUNT 24
struct FilterRow {
	uint First;
	float Restored[TAP_COUNT];
	float Predicted[TAP_COUNT];
};

Texture2D<float4> Source0 : register(t0);
Texture2D<float4> Source1 : register(t1);
Texture2D<float4> Source2 : register(t2);
StructuredBuffer<FilterRow> Filters : register(t3);
RWTexture2D<float4> Output0 : register(u0);
RWTexture2D<float4> Output1 : register(u1);

#if defined(GRID_HORIZONTAL)

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= Size)) return;
	FilterRow filter = Filters[id.x];
	float3 restored = 0;
	float3 predicted = 0;
	[unroll]
	for (uint tap = 0; tap < TAP_COUNT; ++tap) {
		float3 value = Source0.Load(int3(filter.First + tap, id.y, 0)).rgb;
		restored += filter.Restored[tap] * value;
		predicted += filter.Predicted[tap] * value;
	}
	Output0[id.xy] = float4(restored, 1);
	Output1[id.xy] = float4(predicted, 1);
}

#elif defined(GRID_VERTICAL)

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= Size)) return;
	FilterRow filter = Filters[id.y];
	float3 restored = 0;
	float3 predicted = 0;
	[unroll]
	for (uint tap = 0; tap < TAP_COUNT; ++tap) {
		int3 sampleAt = int3(id.x, filter.First + tap, 0);
		restored += filter.Restored[tap] * Source0.Load(sampleAt).rgb;
		predicted += filter.Predicted[tap] * Source1.Load(sampleAt).rgb;
	}
	float3 mismatch = abs(predicted - Source2.Load(int3(id.xy, 0)).rgb);
	Output0[id.xy] = float4(restored, 1);
	Output1[id.xy] = float4(max(max(mismatch.r, mismatch.g), mismatch.b), 0, 0, 0);
}

#else

groupshared float Residual[14][14];

[numthreads(8, 8, 1)]
void main(uint3 group : SV_GroupID, uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
	if (!RecoveryEnabled) {
		if (all(id.xy < Size)) Output0[id.xy] = Source0.Load(int3(id.xy, 0));
		return;
	}
	int2 tile = int2(group.xy * 8) - 3;
	for (uint i = lane; i < 14 * 14; i += 64) {
		int2 sampleAt = clamp(tile + int2(i % 14, i / 14), 0, int2(Size) - 1);
		Residual[i / 14][i % 14] = Source2.Load(int3(sampleAt, 0)).x;
	}
	GroupMemoryBarrierWithGroupSync();
	if (any(id.xy >= Size)) return;
	uint2 last = (id.xy & 7) + 7;
	float mismatch = 0;
	[unroll]
	for (uint dy = 1; dy <= 7; ++dy) {
		[unroll]
		for (uint dx = 1; dx <= 7; ++dx)
			mismatch = max(mismatch, Residual[last.y - dy][last.x - dx]);
	}
	float4 original = Source0.Load(int3(id.xy, 0));
	float3 recovered = Source1.Load(int3(id.xy, 0)).rgb;
	// A mismatch around a stroke usually means that ink was drawn after the
	// artwork was scaled. Keep those samples at their original resolution.
	float protection = saturate((mismatch * 255.0 - 1.35) / 2.85);
	Output0[id.xy] = float4(lerp(recovered, original.rgb, protection), original.a);
}

#endif
