// SPDX-License-Identifier: GPL-3.0-only
#include "ChildViewport.h"

#include <algorithm>
#include <exception>
#include <limits>
#include <string_view>
#include <utility>

namespace Vn {
namespace {

constexpr size_t MaxClassLength = 256;
// The scaler requires at least a 64 by 64 source region.
constexpr int64_t MinViewportExtent = 64;

class PhysicalCoordinates {
public:
	PhysicalCoordinates() noexcept
		: _previous(SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {}
	~PhysicalCoordinates() {
		if (_previous) {
			SetThreadDpiAwarenessContext(_previous);
		}
	}
	explicit operator bool() const noexcept { return _previous != nullptr; }

	PhysicalCoordinates(const PhysicalCoordinates&) = delete;
	PhysicalCoordinates& operator=(const PhysicalCoordinates&) = delete;

private:
	DPI_AWARENESS_CONTEXT _previous;
};

bool IsLargeEnough(const RECT& bounds) noexcept {
	return int64_t(bounds.right) - bounds.left >= MinViewportExtent &&
		int64_t(bounds.bottom) - bounds.top >= MinViewportExtent;
}

uint64_t Area(const RECT& bounds) noexcept {
	return uint64_t(int64_t(bounds.right) - bounds.left) * uint64_t(int64_t(bounds.bottom) - bounds.top);
}

std::optional<RECT> ScreenClient(HWND window) noexcept {
	RECT client{};
	if (!GetClientRect(window, &client)) {
		return std::nullopt;
	}
	POINT first{ client.left, client.top };
	POINT last{ client.right, client.bottom };
	if (!ClientToScreen(window, &first) || !ClientToScreen(window, &last)) {
		return std::nullopt;
	}
	return RECT{
		(std::min)(first.x, last.x), (std::min)(first.y, last.y),
		(std::max)(first.x, last.x), (std::max)(first.y, last.y)
	};
}

bool BelongsToProcess(HWND window, DWORD process) noexcept {
	DWORD actual = 0;
	return GetWindowThreadProcessId(window, &actual) != 0 && actual == process;
}

std::optional<ChildViewportCandidate> DescribeChild(HWND child, HWND root, DWORD process, bool drawingOnly) {
	DWORD drawingProcess = 0;
	const DWORD drawingThread = GetWindowThreadProcessId(child,&drawingProcess);
	if (!IsWindowVisible(child) || !drawingThread || (drawingProcess != process && !drawingOnly)) {
		return std::nullopt;
	}

	ChildViewportCandidate result;
	result.window = child;
	const auto initialClient = ScreenClient(child);
	result.bounds = initialClient;
	result.dpi = GetDpiForWindow(child);
	HWND window = child;
	while (window != root) {
		DWORD owner = 0;
		if (!window || !GetWindowThreadProcessId(window,&owner) || (owner != process && owner != drawingProcess) ||
			!(GetWindowLongPtrW(window, GWL_STYLE) & WS_CHILD) || !IsWindowVisible(window)) {
			return std::nullopt;
		}

		wchar_t className[MaxClassLength + 1]{};
		const int size = GetClassNameW(window, className, int(MaxClassLength + 1));
		if (!size) {
			return std::nullopt;
		}
		const int id = GetDlgCtrlID(window);
		result.selector.path.push_back({ std::wstring(className, size_t(size)), id > 0 ? uint32_t(id) : 0 });

		window = GetAncestor(window, GA_PARENT);
		if (result.bounds) {
			const auto parent = ScreenClient(window);
			RECT clipped{};
			result.bounds = parent && IntersectRect(&clipped, &*result.bounds, &*parent) ?
				std::optional<RECT>(clipped) : std::nullopt;
		}
	}
	std::reverse(result.selector.path.begin(), result.selector.path.end());
	DWORD owner = 0;
	if (!IsWindowVisible(child) || GetAncestor(child, GA_ROOT) != root ||
		GetWindowThreadProcessId(child,&owner) != drawingThread || owner != drawingProcess) {
		return std::nullopt;
	}
	if (result.bounds) {
		const auto currentClient = ScreenClient(child);
		if (!currentClient || !EqualRect(&*initialClient, &*currentClient) || !IsLargeEnough(*result.bounds) ||
			!result.dpi || GetDpiForWindow(child) != result.dpi) {
			result.bounds.reset();
		}
	}
	return result;
}

struct EnumerationContext {
	HWND root;
	DWORD process;
	std::vector<ChildViewportCandidate>& children;
	std::exception_ptr error;
	bool renderChildrenOnly = false;
};

bool IsDrawingSurface(std::wstring_view windowClass) noexcept {
	return windowClass == L"Chrome_RenderWidgetHostHWND" || windowClass == L"AppRender";
}

BOOL CALLBACK VisitChild(HWND window, LPARAM param) noexcept {
	auto& context = *reinterpret_cast<EnumerationContext*>(param);
	try {
		if (context.renderChildrenOnly) {
			wchar_t name[MaxClassLength]{};
			const int length = GetClassNameW(window, name, int(std::size(name)));
			if (!length || !IsDrawingSurface(std::wstring_view(name, size_t(length)))) return TRUE;
		}
		// An embedded WebView2 renderer runs in its browser process. Only the
		// automatically recognized drawing surface can cross that process boundary.
		if (auto entry = DescribeChild(window, context.root, context.process, context.renderChildrenOnly)) {
			context.children.push_back(std::move(*entry));
		}
		return TRUE;
	} catch (...) {
		context.error = std::current_exception();
		return FALSE;
	}
}

bool RootAvailable(HWND root, DWORD process) noexcept {
	return root && GetAncestor(root, GA_ROOT) == root && IsWindowVisible(root) &&
		!IsIconic(root) && BelongsToProcess(root, process);
}

}

bool ValidChildViewportSelector(const ChildViewportSelector& selector) noexcept {
	return selector.version == ChildViewportSelector::CurrentVersion && !selector.path.empty() &&
		std::ranges::all_of(selector.path, [](const ChildViewportSegment& segment) {
			return !segment.className.empty() && segment.className.size() <= MaxClassLength &&
				segment.className.find(L'\0') == std::wstring::npos &&
				segment.controlId <= uint32_t((std::numeric_limits<int>::max)());
		});
}

bool SameChildViewportSelector(const ChildViewportSelector& first, const ChildViewportSelector& second) noexcept {
	if (first.version != second.version || first.path.size() != second.path.size()) {
		return false;
	}
	return std::ranges::equal(first.path, second.path, [](const ChildViewportSegment& left, const ChildViewportSegment& right) {
		return left.controlId == right.controlId &&
			left.className.size() <= MaxClassLength && right.className.size() <= MaxClassLength &&
			CompareStringOrdinal(left.className.data(), int(left.className.size()),
				right.className.data(), int(right.className.size()), TRUE) == CSTR_EQUAL;
	});
}

static ChildViewportEnumeration EnumerateViewports(HWND root, bool renderChildrenOnly) {
	const PhysicalCoordinates physical;
	DWORD process = 0;
	if (!physical || !GetWindowThreadProcessId(root, &process) || !RootAvailable(root, process)) {
		return {};
	}

	ChildViewportEnumeration result{ ScreenClient(root), {} };
	if (!result.rootClient || !IsLargeEnough(*result.rootClient)) {
		return {};
	}
	EnumerationContext context{ root, process, result.candidates, {}, renderChildrenOnly };
	EnumChildWindows(root, VisitChild, reinterpret_cast<LPARAM>(&context));
	if (context.error) {
		std::rethrow_exception(context.error);
	}
	const auto currentClient = ScreenClient(root);
	if (!RootAvailable(root, process) || !currentClient || !EqualRect(&*result.rootClient, &*currentClient)) {
		return {};
	}
	return result;
}

ChildViewportEnumeration EnumerateChildViewports(HWND root) {
	return EnumerateViewports(root, false);
}

bool CoversPlayerClient(const RECT& root, const RECT& content, UINT dpi) noexcept {
	if (!dpi || IsRectEmpty(&root) || IsRectEmpty(&content)) return false;
	const LONG inset = (std::max)(2L, LONG(MulDiv(2, int(dpi), USER_DEFAULT_SCREEN_DPI)));
	const int64_t top = int64_t(content.top) - root.top;
	return content.left >= root.left && int64_t(content.left) - root.left <= inset &&
		content.right <= root.right && int64_t(root.right) - content.right <= inset &&
		content.bottom <= root.bottom && int64_t(root.bottom) - content.bottom <= inset &&
		top >= 0 && top <= MulDiv(80, int(dpi), USER_DEFAULT_SCREEN_DPI) &&
		4 * (int64_t(content.bottom) - content.top) >= 3 * (int64_t(root.bottom) - root.top);
}

ChildViewportResolution FindPlayerRenderArea(const ChildViewportEnumeration& windows) noexcept {
	if (!windows.rootClient) return { ChildViewportStatus::RootUnavailable, std::nullopt };
	const ChildViewportCandidate* match = nullptr;
	for (const auto& candidate : windows.candidates) {
		if (!candidate.bounds || candidate.selector.path.empty()) continue;
		const auto& role = candidate.selector.path.back().className;
		if (!IsDrawingSurface(role)) continue;
		if (!CoversPlayerClient(*windows.rootClient, *candidate.bounds, candidate.dpi)) continue;
		if (match) return { ChildViewportStatus::Ambiguous, std::nullopt };
		match = &candidate;
	}
	if (!match) return { ChildViewportStatus::Missing, std::nullopt };
	return ResolveChildViewport(windows, match->selector);
}

ChildViewportResolution ReadPlayerRenderArea(HWND root) {
	if (!GetWindow(root, GW_CHILD)) return { ChildViewportStatus::Missing, std::nullopt };
	return FindPlayerRenderArea(EnumerateViewports(root, true));
}

ChildViewportResolution ResolveChildViewport(
	const ChildViewportEnumeration& windows, const ChildViewportSelector& selector) noexcept {
	if (!ValidChildViewportSelector(selector)) {
		return { ChildViewportStatus::InvalidSelector, std::nullopt };
	}
	if (!windows.rootClient) {
		return { ChildViewportStatus::RootUnavailable, std::nullopt };
	}

	const ChildViewportCandidate* match = nullptr;
	for (const auto& candidate : windows.candidates) {
		if (!SameChildViewportSelector(candidate.selector, selector)) {
			continue;
		}
		if (match) {
			return { ChildViewportStatus::Ambiguous, std::nullopt };
		}
		match = &candidate;
	}
	if (!match) {
		return { ChildViewportStatus::Missing, std::nullopt };
	}
	if (!match->bounds || !NormalizeChildViewport(*windows.rootClient, *match->bounds)) {
		return { ChildViewportStatus::UnusableGeometry, std::nullopt };
	}
	return { ChildViewportStatus::Resolved, match->bounds, match->dpi, match->window };
}

ChildViewportResolution ResolveChildViewport(HWND root, const ChildViewportSelector& selector) {
	return ResolveChildViewport(EnumerateChildViewports(root), selector);
}

std::vector<size_t> RankChildViewports(const ChildViewportEnumeration& windows) {
	std::vector<size_t> ranked;
	for (size_t index = 0; index < windows.candidates.size(); ++index) {
		if (ResolveChildViewport(windows, windows.candidates[index].selector).status == ChildViewportStatus::Resolved) {
			ranked.push_back(index);
		}
	}
	std::stable_sort(ranked.begin(), ranked.end(), [&](size_t left, size_t right) {
		return Area(*windows.candidates[left].bounds) > Area(*windows.candidates[right].bounds);
	});
	return ranked;
}

std::optional<std::array<float, 4>> NormalizeChildViewport(const RECT& client, const RECT& child) noexcept {
	if (!IsLargeEnough(client) || !IsLargeEnough(child) ||
		child.left < client.left || child.top < client.top || child.right > client.right || child.bottom > client.bottom) {
		return std::nullopt;
	}
	const double width = double(client.right) - client.left;
	const double height = double(client.bottom) - client.top;
	const std::array<float, 4> normalized{
		float((double(child.left) - client.left) / width), float((double(child.top) - client.top) / height),
		float((double(child.right) - client.left) / width), float((double(child.bottom) - client.top) / height)
	};
	if (normalized[0] >= normalized[2] || normalized[1] >= normalized[3]) {
		return std::nullopt;
	}
	return normalized;
}

}
