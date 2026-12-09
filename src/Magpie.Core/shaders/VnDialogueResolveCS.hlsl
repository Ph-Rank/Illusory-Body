// SPDX-License-Identifier: GPL-3.0-only
Texture2DArray<float> fragments : register(t0);
RWTexture2D<float> confirmed : register(u0);
#include "VnDialogueGeometry.hlsli"

uint Evidence(int2 tile, uint slice) {
	if (any(tile < 0) || any(tile >= int2(tiles))) return 0;
	return uint(fragments.Load(int4(tile, slice, 0)));
}

uint ConfirmedLine(int2 tile, uint slice, int2 step) {
	uint center = Evidence(tile, slice);
	uint before = Evidence(tile - step, slice), after = Evidence(tile + step, slice);
	// Neighboring color commands need the same pair of ink and background
	// colors. Ordinary luminance evidence carries a zero palette key.
	uint key = center >> 4;
	uint nearby = ((before >> 4) == key ? before : 0) | ((after >> 4) == key ? after : 0);
	// Bits 0 and 1 hold strong bright/dark strokes. Bits 2 and 3 hold
	// shorter strokes that only qualify next to strong strokes of the same ink.
	bool matched = (((center & (nearby >> 2)) | ((center >> 2) & nearby)) & 3) != 0;
	return matched ? (key != 0 ? 2 : 1) : 0;
}

[numthreads(8, 8, 1)]
void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
	group = DialogueGroup(1, group);
	if (group.z == 0xffffffffu) return;
	uint3 id = uint3(group.xy * 8u + thread.xy, group.z);
	if (any(id.xy * (16 * stride) >= sourceSize)) return;
	int2 tile = int2(id.xy / 2);
	uint horizontal = ConfirmedLine(tile, id.y & 1, int2(1, 0));
	uint vertical = ConfirmedLine(tile, 2 + (id.x & 1), int2(0, 1));
	confirmed[id.xy] = max(horizontal, vertical);
}
