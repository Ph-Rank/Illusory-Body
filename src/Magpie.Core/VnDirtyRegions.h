#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace Magpie {

// Coordinates are on the cropped source texture. Right/bottom are exclusive.
struct VnDirtyRect {
	int32_t left;
	int32_t top;
	int32_t right;
	int32_t bottom;

	bool operator==(const VnDirtyRect&) const noexcept = default;
};

struct VnDirtySize {
	int32_t width;
	int32_t height;

	bool operator==(const VnDirtySize&) const noexcept = default;
};

// Change generation when capture source, crop, effect settings, device, or
// any effect texture is recreated. A token is valid after a completed render.
struct VnDirtyFrameToken {
	uint64_t generation = 0;
	uint64_t sequence = 0;

	bool operator==(const VnDirtyFrameToken&) const noexcept = default;
};

enum class VnDirtyDamageStatus { Pending, Ready, Error };

struct VnDirtyDamage {
	VnDirtyDamageStatus status = VnDirtyDamageStatus::Pending;
	VnDirtyFrameToken from;
	VnDirtyFrameToken to;
	std::span<const VnDirtyRect> rects;
};

struct VnDirtyGraph {
	static constexpr uint32_t DispatchOriginABI = 1;
	static constexpr uint32_t IndirectDispatchABI = 3;
	// One header and four rectangles per pass. Keep in sync with
	// VnGroupLookup.hlsli and VnPlanArtworkCS.hlsl.
	static constexpr uint32_t OriginWords = 4u + 4u * 4u;
	static constexpr uint32_t MaxNetworkPasses = 8;
	static constexpr uint32_t MaxFitPasses = 2;
	static constexpr std::string_view OutputFitName = "VisualNovel\\VnOutputFit";
	static constexpr std::string_view OutputFitSourceSha256 =
		"79d86f3b5a5d79108d650d21433aaefe3eb2170343ca1d4cc43fd7e22210b2a6";
	static constexpr std::string_view CuNNySourceSha256 =
		"052d4b2e5f5b341decd28279a4c7f35e1906142520b0094d1217860587292625";
	static constexpr std::string_view StockCuNNySourceSha256 =
		"df0f8c5d233777997d32d6dc064b88e6181c26dbf4987fd1471cf569d700fd81";
	static constexpr std::string_view BicubicSourceSha256 =
		"fa22650a790347c067de76cf15fcc28a4d0685b106c9996006b32da6b400e574";

	// Digests must come from the exact source bytes already verified by the
	// effect compiler, with CRLF normalized to LF before SHA-256.
	std::string_view cunnySourceSha256;
	std::string_view bicubicSourceSha256;
	uint32_t magpieFxVersion = 0;
	uint32_t dispatchOriginABI = 0;
	VnDirtySize source{};
	VnDirtySize cunnyOutput{};
	VnDirtySize finalOutput{};
	uint32_t indirectDispatchABI = 0;
};

enum class VnDirtyPlanKind { Full, Empty, Partial };

struct VnDirtyDispatch {
	uint32_t originX;
	uint32_t originY;
	uint32_t groupsX;
	uint32_t groupsY;
};

struct VnDirtyPatch {
	std::array<VnDirtyDispatch, 6> cunny;
	VnDirtyDispatch bicubic{};
	VnDirtyRect changedOutput{};
};

struct VnDirtyPlan {
	static constexpr size_t MaxPatches = 12;

	VnDirtyPlanKind kind = VnDirtyPlanKind::Full;
	std::array<VnDirtyPatch, MaxPatches> patches{};
	size_t patchCount = 0;
	bool hasBicubic = false;
	uint64_t scheduledGroups = 0;
	uint64_t fullGroups = 0;
};

bool IsCanonicalVnDirtyGraph(const VnDirtyGraph& graph) noexcept;
bool IsCanonicalVnIndirectGraph(const VnDirtyGraph& graph) noexcept;

// Ready means a complete comparison between the two exact image snapshots.
// Any doubt about identity, readiness, or the plan's size returns Full.
VnDirtyPlan PlanVnDirtyRegions(
	const VnDirtyGraph& graph,
	VnDirtyFrameToken rendered,
	VnDirtyFrameToken captured,
	const VnDirtyDamage& damage,
	uint32_t maxDispatchPercent = 60
) noexcept;

}
