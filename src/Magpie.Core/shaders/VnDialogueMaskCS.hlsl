// SPDX-License-Identifier: GPL-3.0-only
// A cell describes a short piece of a text line in the current original frame.
// Sampling a halo keeps strokes that cross cell boundaries in the vote.
Texture2D<float4> original : register(t0);
RWTexture2DArray<float> mask : register(u0);
#include "VnDialogueGeometry.hlsli"

groupshared float values[16][38];
groupshared uint colors[16][38];
groupshared uint2 rowInk[16];
// Two lanes visit the even and odd columns of each 32-pixel row.
// Combine their votes before evaluating whole-stroke connectivity.
groupshared float2 rowRange[32];
groupshared uint2 rowPalette[32];
groupshared float2 cellRange;
groupshared uint4 partialCounts[32];
groupshared uint2 partialInk[32];
groupshared uint partialHigh[32];
groupshared uint2 cellColors;
groupshared uint paletteKey;
groupshared uint highColorRows[16];
groupshared uint4 endpointCounts[16];

uint3 UnpackColor(uint packed) {
	return (packed >> uint3(16, 8, 0)) & 255u;
}

// Each color uses ten bits. The two endpoints and four stroke flags still
// fit exactly in the R32_FLOAT fragment surface that the resolve pass reads.
uint PaletteColor(uint3 rgb) {
	return ((rgb.r >> 5) << 7) | ((rgb.g >> 4) << 3) | (rgb.b >> 5);
}

// Parallel curves can have as many alternating runs as letters, especially
// in a radar or map icon. Look for a stroke that joins the middle of another
// stroke and has clear background on either side of its narrow arm.
bool HasPaletteJunction(uint polarity, uint2 valid) {
	uint invert = polarity != 0 ? 0xffffffffu : 0;
	uint columns = 0xffffffffu >> (32 - valid.x);
	uint a = (highColorRows[0] ^ invert) & columns, b = (highColorRows[1] ^ invert) & columns;
	uint c = (highColorRows[2] ^ invert) & columns, d = (highColorRows[3] ^ invert) & columns;
	[loop] for (uint y = 2; y + 2 < valid.y; ++y) {
		uint e = (highColorRows[y + 2] ^ invert) & columns;
		uint horizontal = c & (c << 1) & (c >> 1) & (c << 2) & (c >> 2);
		uint vertical = a & b & c & d & e;
		uint stemY = (b & a & ~(a << 2) & ~(a >> 2)) | (d & e & ~(e << 2) & ~(e >> 2));
		uint stemX = ((c << 1) & (c << 2) & ~((a | e) << 2)) | ((c >> 1) & (c >> 2) & ~((a | e) >> 2));
		if ((horizontal & stemY) | (vertical & stemX)) return true;
		a = b; b = c; c = d; d = e;
	}
	return false;
}

// A shorter run (such as small ruby) needs a strong section of the same
// polarity in the adjacent part of the line before it may affect the picture.
uint StrokeEvidence(uint polarity, bool rejectFan = false) {
	uint rows = 0, joins = 0, shapeChanges = 0, previous = 0, occupied = 0, totalInk = 0;
	uint previousRuns = 0, runLevels = 0, runChanges = 0;
	uint growth = 0, contraction = 0, widening = 0, narrowing = 0, gaps = 0;
	[unroll] for (uint y = 0; y < 16; ++y) {
		uint ink = rowInk[y][polarity];
		uint runs = countbits(ink & ~(ink << 1));
		bool supports = runs >= 2 && runs <= 10;
		if (supports) {
			occupied |= ink;
			totalInk += countbits(ink);
			runLevels |= 1u << runs;
			++rows;
			if (previous && countbits(ink & (previous | (previous << 1) | (previous >> 1))) >= 2) {
				++joins;
				// Several wires marching diagonally can mimic a text fragment.
				// Translation by a pixel leaves such a cross-section unchanged.
				const uint interior = 0x7ffffffe;
				uint difference = min(countbits((ink ^ previous) & interior),
					min(countbits((ink ^ (previous << 1)) & interior), countbits((ink ^ (previous >> 1)) & interior)));
				shapeChanges += difference >= 2;
				runChanges += runs != previousRuns;
				if (rejectFan) {
					const int span = firstbithigh(ink) - firstbitlow(ink);
					const int priorSpan = firstbithigh(previous) - firstbitlow(previous);
					const int change = span - priorSpan;
					growth += max(change, 0);
					contraction += max(-change, 0);
					widening += change > 0;
					narrowing += change < 0;
				}
			}
		}
		gaps += rejectFan && previous != 0 && !supports;
		previous = supports ? ink : 0;
		previousRuns = runs;
	}
	int span = firstbithigh(occupied) - firstbitlow(occupied);
	uint strong = joins * 3 >= rows * 2 && shapeChanges >= 4 && runChanges >= 3 &&
		countbits(runLevels) >= 3 && countbits(occupied & ~(occupied << 1)) >= 2 && span >= 10;
	// Converging cables give repeated, joined runs whose outside edges narrow
	// almost the entire height of a fragment. They should not start a text line.
	if (rejectFan && rows >= 12 && gaps == 0 && ((widening >= 7 && growth >= 14 && growth > 2 * contraction) ||
		(narrowing >= 7 && contraction >= 14 && contraction > 2 * growth))) strong = 0;
	uint weak = rows >= 2 && joins >= 1 && shapeChanges >= 1 && span >= 5 && totalInk >= 8;
	return strong | (weak << 2);
}

[numthreads(16, 8, 1)]
void main(uint3 cell : SV_GroupID, uint lane : SV_GroupIndex) {
	cell = DialogueGroup(0, cell);
	// This pass shares samples across the group. Even the final partial
	// dispatch row must reach every barrier before suppressing its write.
	bool scheduled = cell.z < 4u;
	cell = scheduled ? cell : uint3(0, 0, 0);
	// Each 32 x 32 tile has two horizontal and two vertical line fragments.
	// The very same stroke detector operates in reading-direction coordinates.
	bool vertical = cell.z >= 2;
	int2 origin = int2(vertical ? cell.yx : cell.xy) * 32 + int2(0, (cell.z & 1) * 16);
	int2 source = int2(vertical ? sourceSize.yx : sourceSize);
	int2 valid = clamp(int2((uint2(source) + stride - 1) / stride) - origin, 0, int2(32, 16));
	for (uint i = lane; i < 38 * 16; i += 128) {
		uint row = i / 38, column = i % 38;
		int2 pixel = (origin + int2(int(column) - 3, row)) * int(stride);
		pixel = clamp(pixel, 0, source - 1);
		float3 color = original.Load(int3(vertical ? pixel.yx : pixel, 0)).rgb;
		values[row][column] = dot(color, float3(0.2126, 0.7152, 0.0722));
		uint3 rgb = uint3(round(saturate(color) * 255));
		colors[row][column] = (rgb.r << 16) | (rgb.g << 8) | rgb.b;
	}
	GroupMemoryBarrierWithGroupSync();
	if (lane < 32) {
		uint row = lane / 2;
		float2 range = float2(1, 0);
		uint2 palette = uint2(0xffffff, 0);
		[unroll] for (uint x = lane % 2; x < 32; x += 2) {
			bool inside = x < uint(valid.x) && row < uint(valid.y);
			float center = values[row][x + 3];
			range = float2(min(range.x, inside ? center : 1), max(range.y, inside ? center : 0));
			uint packed = colors[row][x + 3];
			palette = uint2(min(palette.x, inside ? packed : 0xffffffu), max(palette.y, inside ? packed : 0u));
		}
		rowRange[lane] = range;
		rowPalette[lane] = palette;
	}
	GroupMemoryBarrierWithGroupSync();
	bool nativeSize = all(sourceSize == outputSize);
	if (lane == 0) {
		float2 range = rowRange[0];
		uint2 palette = rowPalette[0];
		[unroll] for (uint y = 1; y < 32; ++y) {
			range = float2(min(range.x, rowRange[y].x), max(range.y, rowRange[y].y));
			palette = uint2(min(palette.x, rowPalette[y].x), max(palette.y, rowPalette[y].y));
		}
		uint3 low = UnpackColor(palette.x), high = UnpackColor(palette.y);
		uint3 difference = max(low, high) - min(low, high);
		bool colored = range.y - range.x <= 0.12 && any(difference >= 96) && all(valid > 0);
		paletteKey = colored ? 1u + (PaletteColor(low) << 10) + PaletteColor(high) : 0u;
		cellRange = colored ? float2(0, 1) : range;
		cellColors = palette;
	}
	GroupMemoryBarrierWithGroupSync();
	// Older command screens often distinguish selected text by hue alone.
	// Classify its strokes in palette space only when the entire fragment can
	// subsequently be verified against the same two exact source colors.
	if (paletteKey != 0) {
		for (uint i = lane; i < 38 * 16; i += 128) {
			uint row = i / 38, column = i % 38, color = colors[row][column];
			values[row][column] = color == cellColors.x ? 0 : color == cellColors.y ? 1 : 0.5;
		}
	}
	GroupMemoryBarrierWithGroupSync();
	// Low contrast can still be valid for horizontal native text.
	// Palette fragments above already have a unit range. Suppress
	// arithmetic only, so every thread still reaches the group barrier.
	float span = cellRange.y - cellRange.x;
	bool candidate = scheduled && all(valid > 0) && (span > 0.38 || (nativeSize && !vertical));
	[branch] if (candidate && lane < 32) {
		uint row = lane / 2;
		uint4 ends = 0;
		uint2 bits = 0;
		uint highColor = 0;
		[unroll] for (uint x = lane % 2; x < 32; x += 2) {
			bool inside = x < uint(valid.x) && row < uint(valid.y);
			float v = values[row][x + 3];
			float left = values[row][x], right = values[row][x + 6];
			float narrowLeft = values[row][x + 1], narrowRight = values[row][x + 5];
			float bright = v - max(min(left, narrowLeft), min(right, narrowRight));
			float dark = min(max(left, narrowLeft), max(right, narrowRight)) - v;
			if (inside && bright > 0.14 && v > 0.46) bits.x |= 1u << x;
			if (inside && dark > 0.14 && v < 0.54) bits.y |= 1u << x;
			if (inside && v == 1) highColor |= 1u << x;
			ends.x += inside && v <= cellRange.x + 0.14 * span;
			ends.y += inside && v >= cellRange.y - 0.14 * span;
			if (nativeSize) {
				ends.z += inside && v <= cellRange.x + 1.5 / 255.0;
				ends.w += inside && v >= cellRange.y - 1.5 / 255.0;
			}
		}
		partialCounts[lane] = ends;
		partialInk[lane] = bits;
		partialHigh[lane] = highColor;
	}
	GroupMemoryBarrierWithGroupSync();
	[branch] if (candidate && lane < 16) {
		uint4 counts = 0;
		uint2 ink = 0;
		uint high = 0;
		[unroll] for (uint j = 0; j < 2; ++j) {
			uint index = lane * 2 + j;
			counts += partialCounts[index];
			ink |= partialInk[index];
			high |= partialHigh[index];
		}
		endpointCounts[lane] = counts;
		rowInk[lane] = ink;
		highColorRows[lane] = high;
	}
	GroupMemoryBarrierWithGroupSync();
	if (lane == 0) {
		if (!scheduled) return;
		if (!candidate) {
			mask[cell] = 0;
			return;
		}
		uint4 ends = 0;
		[unroll] for (uint y = 0; y < 16; ++y) ends += endpointCounts[y];
		uint minority = min(ends.x, ends.y);
		if (paletteKey != 0) {
			uint type = 0;
			if (minority >= 8 && ends.x + ends.y == uint(valid.x * valid.y)) {
				uint polarity = ends.y <= ends.x ? 0u : 1u;
				type = StrokeEvidence(polarity);
				if ((type & 1) && !HasPaletteJunction(polarity, uint2(valid))) type &= 4u;
				type <<= polarity;
			}
			mask[cell] = type ? (paletteKey << 4) | type : 0;
			return;
		}
		bool discrete = cellRange.y - cellRange.x > 0.38 && minority >= 8 &&
			(uint(valid.x * valid.y) - ends.x - ends.y) * 3 <= minority;
		// On a discrete palette the less common endpoint is the candidate ink.
		// Treating both as ink marks narrow background gaps as strokes as well.
		const uint polarity = ends.y <= ends.x ? 0u : 1u;
		uint eligible = 1u << polarity;
		if (nativeSize) {
			// Original ink usually repeats across a stroke. On decoded video
			// extrema often come from ringing and vary even within a letter.
			uint bright = ends.w >= 4 && ends.w * 3 >= ends.y ? 1u : 0u;
			uint dark = ends.z >= 4 && ends.z * 3 >= ends.x ? 2u : 0u;
			uint stable = bright | dark;
			eligible = discrete ? eligible & stable : vertical ? 0 : stable;
		} else if (!discrete) {
			eligible = 0;
		}
		// Evidence for other endpoints would be discarded by the final mask.
		uint evidence = 0;
		[loop] for (uint ink = eligible; ink; ink &= ink - 1) {
			uint index = firstbitlow(ink);
			evidence |= StrokeEvidence(index, true) << index;
		}
		if (nativeSize && !discrete) {
			uint strong = evidence & 3u;
			evidence = strong | (strong << 2);
		}
		mask[cell] = evidence;
	}
}
