// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <Windows.h>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace Vn {

struct ChildViewportSegment {
	std::wstring className;
	uint32_t controlId = 0;
};

// The persisted value contains no live window handles or screen coordinates.
struct ChildViewportSelector {
	static constexpr uint32_t CurrentVersion = 1;
	uint32_t version = CurrentVersion;
	std::vector<ChildViewportSegment> path;
};

struct ChildViewportCandidate {
	ChildViewportSelector selector;
	std::optional<RECT> bounds;
	UINT dpi = 0;
	HWND window = nullptr;
};

struct ChildViewportEnumeration {
	std::optional<RECT> rootClient;
	std::vector<ChildViewportCandidate> candidates;
};

enum class ChildViewportStatus {
	Resolved,
	InvalidSelector,
	RootUnavailable,
	Missing,
	Ambiguous,
	UnusableGeometry
};

struct ChildViewportResolution {
	ChildViewportStatus status;
	std::optional<RECT> bounds;
	UINT dpi = 0;
	HWND window = nullptr;
};

bool ValidChildViewportSelector(const ChildViewportSelector& selector) noexcept;
bool SameChildViewportSelector(const ChildViewportSelector& first, const ChildViewportSelector& second) noexcept;
ChildViewportEnumeration EnumerateChildViewports(HWND root);
ChildViewportResolution ResolveChildViewport(
	const ChildViewportEnumeration& windows, const ChildViewportSelector& selector) noexcept;
ChildViewportResolution ResolveChildViewport(HWND root, const ChildViewportSelector& selector);
bool CoversPlayerClient(const RECT& root, const RECT& content, UINT dpi) noexcept;
ChildViewportResolution FindPlayerRenderArea(const ChildViewportEnumeration& windows) noexcept;
ChildViewportResolution ReadPlayerRenderArea(HWND root);

// Ranks unique usable choices by size for display. Selection never uses ranking to break a tie.
std::vector<size_t> RankChildViewports(const ChildViewportEnumeration& windows);

std::optional<std::array<float, 4>> NormalizeChildViewport(const RECT& client, const RECT& child) noexcept;

}
