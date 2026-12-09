#include "VnDirtyRegions.h"

#include <algorithm>

namespace Magpie {
namespace {

constexpr int32_t MAX_D3D11_TEXTURE_SIZE = 16384;
constexpr int32_t HIDDEN_TILE = 8;
constexpr int32_t FINAL_CUNNY_TILE = 16;
constexpr int32_t BICUBIC_TILE = 16;
constexpr int32_t LAYERS = 6;
constexpr size_t MAX_DAMAGE_INPUT = 128;

bool IsSizeValid(VnDirtySize size) noexcept {
	return size.width > 0 && size.height > 0
		&& size.width <= MAX_D3D11_TEXTURE_SIZE && size.height <= MAX_D3D11_TEXTURE_SIZE;
}

int32_t CeilDiv(int64_t value, int64_t divisor) noexcept {
	// C++ division truncates towards zero, which is ceil for negatives.
	return static_cast<int32_t>(value / divisor + (value % divisor > 0));
}

bool IsEmpty(VnDirtyRect rect) noexcept {
	return rect.left >= rect.right || rect.top >= rect.bottom;
}

VnDirtyRect Clip(VnDirtyRect rect, VnDirtySize size) noexcept {
	return {
		std::clamp(rect.left, 0, size.width), std::clamp(rect.top, 0, size.height),
		std::clamp(rect.right, 0, size.width), std::clamp(rect.bottom, 0, size.height)
	};
}

VnDirtyRect Expand(VnDirtyRect rect, int32_t halo, VnDirtySize size) noexcept {
	return Clip({rect.left - halo, rect.top - halo, rect.right + halo, rect.bottom + halo}, size);
}

VnDirtyRect Align(VnDirtyRect rect, int32_t tile, VnDirtySize size) noexcept {
	return Clip({
		rect.left / tile * tile, rect.top / tile * tile,
		CeilDiv(rect.right, tile) * tile, CeilDiv(rect.bottom, tile) * tile
	}, size);
}

VnDirtyRect Bounds(VnDirtySize size) noexcept {
	return {0, 0, size.width, size.height};
}

VnDirtyRect Union(VnDirtyRect a, VnDirtyRect b) noexcept {
	return {
		std::min(a.left, b.left), std::min(a.top, b.top),
		std::max(a.right, b.right), std::max(a.bottom, b.bottom)
	};
}

bool CanMerge(VnDirtyRect a, VnDirtyRect b) noexcept {
	const bool xOverlaps = a.left < b.right && b.left < a.right;
	const bool yOverlaps = a.top < b.bottom && b.top < a.bottom;
	return (xOverlaps && yOverlaps)
		|| (xOverlaps && (a.bottom == b.top || b.bottom == a.top))
		|| (yOverlaps && (a.right == b.left || b.right == a.left));
}

VnDirtyDispatch ToDispatch(VnDirtyRect rect, int32_t tile) noexcept {
	if (IsEmpty(rect)) {
		return {};
	}
	return {
		static_cast<uint32_t>(rect.left / tile), static_cast<uint32_t>(rect.top / tile),
		static_cast<uint32_t>(CeilDiv(rect.right - rect.left, tile)),
		static_cast<uint32_t>(CeilDiv(rect.bottom - rect.top, tile))
	};
}

uint64_t Groups(VnDirtyDispatch dispatch) noexcept {
	return uint64_t(dispatch.groupsX) * dispatch.groupsY;
}

int32_t BicubicStart(int32_t texel, int32_t inputSize, int32_t outputSize) noexcept {
	return CeilDiv(2 * int64_t(outputSize) * texel + outputSize - inputSize, 2 * inputSize);
}

VnDirtyRect FitFootprint(VnDirtyRect changed, VnDirtySize source, VnDirtySize output) noexcept {
	VnDirtyRect rect = Clip({
		BicubicStart(changed.left - 2, source.width, output.width),
		BicubicStart(changed.top - 2, source.height, output.height),
		BicubicStart(changed.right + 1, source.width, output.width),
		BicubicStart(changed.bottom + 1, source.height, output.height)
	}, output);
	// Include a one-pixel guard around exact rational geometry for shader
	// float rounding at texture sample boundaries.
	return Expand(rect, 1, output);
}

bool HasCanonicalGeometry(const VnDirtyGraph& graph) noexcept {
	if (graph.magpieFxVersion != 4
		|| !IsSizeValid(graph.source)
		|| !IsSizeValid(graph.cunnyOutput)
		|| !IsSizeValid(graph.finalOutput)
		|| graph.cunnyOutput != VnDirtySize{graph.source.width * 2, graph.source.height * 2}) {
		return false;
	}
	if (graph.bicubicSourceSha256.empty()) {
		return graph.finalOutput == graph.cunnyOutput;
	}
	const int64_t difference = int64_t(graph.cunnyOutput.height) * graph.finalOutput.width
		- int64_t(graph.cunnyOutput.width) * graph.finalOutput.height;
	const int32_t tolerance = std::max(graph.cunnyOutput.width, graph.cunnyOutput.height);
	return graph.bicubicSourceSha256 == VnDirtyGraph::BicubicSourceSha256
		&& difference >= -tolerance && difference <= tolerance;
}

}

bool IsCanonicalVnDirtyGraph(const VnDirtyGraph& graph) noexcept {
	return graph.dispatchOriginABI == VnDirtyGraph::DispatchOriginABI
		&& graph.cunnySourceSha256 == VnDirtyGraph::CuNNySourceSha256
		&& HasCanonicalGeometry(graph);
}

bool IsCanonicalVnIndirectGraph(const VnDirtyGraph& graph) noexcept {
	return graph.indirectDispatchABI == VnDirtyGraph::IndirectDispatchABI
		&& (graph.cunnySourceSha256 == VnDirtyGraph::CuNNySourceSha256
			|| graph.cunnySourceSha256 == VnDirtyGraph::StockCuNNySourceSha256)
		&& HasCanonicalGeometry(graph);
}

VnDirtyPlan PlanVnDirtyRegions(
	const VnDirtyGraph& graph,
	VnDirtyFrameToken rendered,
	VnDirtyFrameToken captured,
	const VnDirtyDamage& damage,
	uint32_t maxDispatchPercent
) noexcept {
	VnDirtyPlan result;
	if (!IsCanonicalVnDirtyGraph(graph)
		|| !rendered.generation || rendered.generation != captured.generation
		|| !rendered.sequence || captured.sequence <= rendered.sequence
		|| damage.status != VnDirtyDamageStatus::Ready
		|| damage.from != rendered || damage.to != captured
		|| damage.rects.size() > MAX_DAMAGE_INPUT
		|| !maxDispatchPercent || maxDispatchPercent > 100) {
		return result;
	}

	result.hasBicubic = !graph.bicubicSourceSha256.empty();
	result.fullGroups = Groups(ToDispatch(Bounds(graph.source), HIDDEN_TILE)) * LAYERS;
	if (result.hasBicubic) {
		result.fullGroups += Groups(ToDispatch(Bounds(graph.finalOutput), BICUBIC_TILE));
	}

	std::array<VnDirtyRect, VnDirtyPlan::MaxPatches> rects{};
	for (VnDirtyRect rect : damage.rects) {
		if (rect.left > rect.right || rect.top > rect.bottom) {
			return {};
		}
		rect = Clip(rect, graph.source);
		if (IsEmpty(rect)) {
			continue;
		}
		// Removing a matched rectangle can expose a different intersection.
		for (size_t index = 0; index < result.patchCount;) {
			if (CanMerge(rect, rects[index])) {
				rect = Union(rect, rects[index]);
				rects[index] = rects[--result.patchCount];
				index = 0;
			} else {
				++index;
			}
		}
		if (result.patchCount == rects.size()) {
			return {};
		}
		rects[result.patchCount++] = rect;
	}
	if (result.patchCount == 0) {
		result.kind = VnDirtyPlanKind::Empty;
		return result;
	}

	for (size_t index = 0; index < result.patchCount; ++index) {
		VnDirtyPatch& patch = result.patches[index];
		const VnDirtyRect affected = Expand(rects[index], LAYERS, graph.source);
		const VnDirtyRect out = Align({
			affected.left * 2, affected.top * 2, affected.right * 2, affected.bottom * 2
		}, FINAL_CUNNY_TILE, graph.cunnyOutput);
		patch.changedOutput = out;
		patch.cunny.back() = ToDispatch(out, FINAL_CUNNY_TILE);
		result.scheduledGroups += Groups(patch.cunny.back());

		VnDirtyRect needed{out.left / 2, out.top / 2, out.right / 2, out.bottom / 2};
		for (int32_t pass = LAYERS - 2; pass >= 0; --pass) {
			needed = Align(Expand(needed, 1, graph.source), HIDDEN_TILE, graph.source);
			patch.cunny[pass] = ToDispatch(needed, HIDDEN_TILE);
			result.scheduledGroups += Groups(patch.cunny[pass]);
		}
		if (result.hasBicubic) {
			patch.changedOutput = Align(
				FitFootprint(out, graph.cunnyOutput, graph.finalOutput), BICUBIC_TILE, graph.finalOutput);
			patch.bicubic = ToDispatch(patch.changedOutput, BICUBIC_TILE);
			result.scheduledGroups += Groups(patch.bicubic);
		}
		if (result.scheduledGroups * 100 >= result.fullGroups * maxDispatchPercent) {
			return {};
		}
	}
	result.kind = VnDirtyPlanKind::Partial;
	return result;
}

}
