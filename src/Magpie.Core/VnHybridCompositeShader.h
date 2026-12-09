// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <string_view>

namespace Magpie {

inline constexpr std::string_view VN_HYBRID_COMPOSITE_SHADER = R"(
Texture2D<float4> Detail : register(t0);
Texture2D<float4> ArtPatch : register(t1);
RWTexture2D<float4> Art : register(u0);

cbuffer Geometry : register(b0) {
	uint4 core;
	uint4 paint;
	uint2 cropOrigin;
	float feather;
};

[numthreads(8, 8, 1)]
void Main(uint3 threadId : SV_DispatchThreadID) {
	if (any(threadId.xy >= paint.zw)) {
		return;
	}
	const uint2 output = paint.xy + threadId.xy;
	const float2 sourcePosition = (float2(output) + 0.5) * 0.5;
	const float2 beyondCore = max(float2(core.xy) - sourcePosition, sourcePosition - float2(core.zw));
	const float edgeDistance = max(beyondCore.x, beyondCore.y);
	const float4 detail = Detail.Load(int3(output - cropOrigin * 2, 0));
	if (edgeDistance <= 0.0) {
		Art[output] = detail;
	} else if (edgeDistance < feather) {
		const float weight = 1.0 - smoothstep(0.0, feather, edgeDistance);
		Art[output] = lerp(ArtPatch.Load(int3(threadId.xy, 0)), detail, weight);
	}
}
)";

}
