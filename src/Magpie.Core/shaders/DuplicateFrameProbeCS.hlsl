// SPDX-License-Identifier: GPL-3.0-only
RWBuffer<uint> changed : register(u0);
Texture2D<float4> currentFrame : register(t0);
Texture2D<float4> previousFrame : register(t1);

[numthreads(64, 1, 1)]
void main(uint3 thread : SV_GroupThreadID) {
	uint2 extent;
	currentFrame.GetDimensions(extent.x, extent.y);
	const int3 pixel = int3(uint2(thread.x & 7, thread.x >> 3) * (extent - 1) / 7, 0);
	// Only a mismatch is conclusive. The exhaustive comparison still checks
	// every color pixel when these points happen to have stayed the same.
	if (any(currentFrame.Load(pixel).rgb != previousFrame.Load(pixel).rgb)) {
		InterlockedOr(changed[0], 1u);
	}
}
