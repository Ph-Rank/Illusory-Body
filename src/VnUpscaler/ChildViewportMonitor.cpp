// SPDX-License-Identifier: GPL-3.0-only
#include "ChildViewportMonitor.h"

#include <cmath>
#include <utility>

namespace Vn {
namespace {

std::optional<RECT> ProjectBounds(const std::array<float, 4>& bounds, const RECT& client) noexcept {
	const double width = double(client.right) - client.left;
	const double height = double(client.bottom) - client.top;
	const RECT physical{
		LONG(std::llround(client.left + bounds[0] * width)),
		LONG(std::llround(client.top + bounds[1] * height)),
		LONG(std::llround(client.left + bounds[2] * width)),
		LONG(std::llround(client.top + bounds[3] * height))
	};
	return NormalizeChildViewport(client, physical) ? std::optional<RECT>(physical) : std::nullopt;
}

bool VisibleOwnedPopup(HWND popup, HWND root, DWORD process) noexcept {
	DWORD popupProcess = 0;
	if (!popup || popup == root || !IsWindowVisible(popup) ||
		!GetWindowThreadProcessId(popup, &popupProcess) || popupProcess != process) {
		return false;
	}
	for (HWND owner = GetWindow(popup, GW_OWNER); owner; owner = GetWindow(owner, GW_OWNER)) {
		if (owner == root) {
			return true;
		}
	}
	return false;
}

}

ChildViewportMonitor::ChildViewportMonitor(ChildViewportSelector selector) : _selector(std::move(selector)) {}

ChildViewportObservation ChildViewportMonitor::Observe(Clock::time_point now,
	const ChildViewportEnumeration& windows, bool ownedModal) noexcept {
	const auto resolved = ResolveChildViewport(windows, _selector);
	if (resolved.status == ChildViewportStatus::InvalidSelector) {
		_lastBounds.reset();
		_lastDpi = 0;
		_unresolvedSince.reset();
		return { ChildViewportMonitorState::Fallback, resolved.status, std::nullopt };
	}
	if (!windows.rootClient) {
		_unresolvedSince.reset();
		return { ChildViewportMonitorState::Paused, resolved.status, _lastBounds, _lastDpi };
	}
	if (resolved.bounds) {
		_lastBounds = NormalizeChildViewport(*windows.rootClient, *resolved.bounds);
		_lastDpi = resolved.dpi;
		_unresolvedSince.reset();
		return { ChildViewportMonitorState::Live, resolved.status, _lastBounds, _lastDpi, resolved.bounds, resolved.window };
	}
	if (_lastBounds) {
		const auto holding = [&] {
			return ChildViewportObservation{
				ChildViewportMonitorState::Holding, resolved.status, _lastBounds, _lastDpi,
				ProjectBounds(*_lastBounds, *windows.rootClient)
			};
		};
		if (ownedModal) {
			_unresolvedSince.reset();
			return holding();
		}
		if (!_unresolvedSince) {
			_unresolvedSince = now;
		}
		if (now - *_unresolvedSince < SettleDelay) {
			return holding();
		}
	}
	_lastBounds.reset();
	_lastDpi = 0;
	return { ChildViewportMonitorState::Fallback, resolved.status, std::nullopt };
}

bool HasOwnedViewportModal(HWND root) noexcept {
	if (!root || !IsWindow(root) || IsWindowEnabled(root)) {
		return false;
	}
	DWORD rootProcess = 0;
	if (!GetWindowThreadProcessId(root, &rootProcess)) {
		return false;
	}
	return VisibleOwnedPopup(GetForegroundWindow(), root, rootProcess) ||
		VisibleOwnedPopup(GetLastActivePopup(root), root, rootProcess) ||
		VisibleOwnedPopup(GetWindow(root, GW_ENABLEDPOPUP), root, rootProcess);
}

}
