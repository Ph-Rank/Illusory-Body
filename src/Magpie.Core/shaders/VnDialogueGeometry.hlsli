// SPDX-License-Identifier: GPL-3.0-only
cbuffer Geometry : register(b0) {
	uint2 sourceSize;
	uint2 outputSize;
	uint2 tiles;
	uint stride;
	uint flags;
};

ByteAddressBuffer dispatchOrigins : register(t4);

#include "VnGroupLookup.hlsli"

uint3 DialogueGroup(uint passIndex, uint3 group) {
	// CuNNy and Bicubic occupy the first seven entries.
	[branch] if (flags & 4u) group = VnResolveGroup(dispatchOrigins, 7u + passIndex, group);
	return group;
}
