Texture2D<float4> source : register(t0);
RWBuffer<uint> picture : register(u0);
cbuffer WindowCorners : register(b0) { int4 straightEdges; }
groupshared uint groupHasPixel;

bool VisibleGamePixel(int2 p) {
	float4 color = source.Load(int3(p, 0));
	bool atCorner = (p.x < straightEdges.x || p.x >= straightEdges.z) && (p.y < straightEdges.y || p.y >= straightEdges.w);
	// WGC includes translucent DWM outline pixels at the rounded corners of
	// opaque windows. The game can still draw a single opaque pixel there.
	return any(color.rgb > 0) && (!atCorner || color.a >= 1.0);
}

// A dim loading indicator can be a single texel anywhere in the image.
// Texture.Load returns zero outside odd-sized edges, so no border is skipped.
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
	if (lane == 0) groupHasPixel = 0;
	GroupMemoryBarrierWithGroupSync();
	int2 p = int2(id.xy * 2);
	if (VisibleGamePixel(p) || VisibleGamePixel(p + int2(1, 0)) ||
		VisibleGamePixel(p + int2(0, 1)) || VisibleGamePixel(p + int2(1, 1))) InterlockedOr(groupHasPixel, 1);
	GroupMemoryBarrierWithGroupSync();
	if (lane == 0 && groupHasPixel) InterlockedOr(picture[0], 1);
}
