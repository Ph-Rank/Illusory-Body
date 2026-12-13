// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <algorithm>
#include <cstdint>

namespace Magpie::InputCore {

// A single display thread owns one hide operation. Crossing between local
// and remote inside the picture transfers ownership without a show/hide pair.
// The platform adapter owns OS handles. No adapter call blocks on input.
template<class Platform>
class CursorMask {
	enum class Phase : uint8_t {
		Desktop, Local, Remote, AwaitHook, Restore, RefreshLocal, RefreshRemote
	};
public:
	explicit CursorMask(Platform& platform) noexcept : _platform(platform) {}
	CursorMask(const CursorMask&) = delete;
	CursorMask& operator=(const CursorMask&) = delete;
	~CursorMask() noexcept { Close(); }

	bool Local() const noexcept { return _phase == Phase::Local; }
	bool Remote() const noexcept {
		return _phase == Phase::Remote || _phase == Phase::AwaitHook || _phase == Phase::Restore;
	}
	bool MayRouteLocal() const noexcept { return !Remote() && _phase != Phase::RefreshRemote; }
	bool LocalExpired(uint64_t tick) const noexcept { return Local() && tick >= _deadline; }
	bool AwaitingHook() const noexcept { return _phase == Phase::AwaitHook; }

	void ClaimRemote() noexcept {
		_platform.CancelRefresh();
		if (!Remote()) {
			if (!Local() && !_platform.Hide()) {
				_phase = Phase::Desktop;
				_platform.Trace(2);
				return;
			}
			_platform.PublishLocal(false);
			_platform.Trace(1);
		}
		_phase = Phase::Remote;
	}

	bool ClaimLocal(uint64_t until) noexcept {
		return MayRouteLocal() && AdoptLocal(until);
	}
	// Only after verifying the native and displayed endpoints in this layout.
	bool AdoptLocal(uint64_t until) noexcept {
		const bool transfer = Remote();
		if (!transfer && !Local()) {
			_platform.CancelRefresh();
			_phase = Phase::Desktop;
			if (!_platform.Hide()) return false;
		}
		_phase = Phase::Local;
		_deadline = until;
		_platform.PublishLocal(true);
		if (transfer) _platform.Trace(4);
		return true;
	}

	// Raw input may precede the matching low-level hook. Only the first
	// raw report starts the clock. Any hook can end this wait immediately.
	bool RequestRestore(bool waitForHook, uint64_t steady) noexcept {
		if (_phase == Phase::AwaitHook && !waitForHook) {
			_phase = Phase::Restore;
			return true;
		}
		if (_phase != Phase::Remote) return false;
		_phase = waitForHook ? Phase::AwaitHook : Phase::Restore;
		_deadline = steady + 8;
		return true;
	}

	void FinishRemote(uint64_t tick, uint64_t steady, bool foreground) noexcept {
		if (_phase != Phase::Restore &&
			(_phase != Phase::AwaitHook || (foreground && steady < _deadline))) return;
		Show(Phase::RefreshRemote, tick);
		_platform.Trace(3);
	}
	void FinishLocal(uint64_t tick, bool outside) noexcept {
		if (Local()) Show(outside ? Phase::RefreshLocal : Phase::Desktop, tick);
	}
	bool TakeRefresh(uint64_t tick) noexcept {
		if (!Refreshing() || tick < _deadline) return false;
		_phase = Phase::Desktop;
		return true;
	}
	uint32_t LimitWait(uint64_t tick, uint32_t timeout) const noexcept {
		if (_phase == Phase::Restore) return 0;
		if (AwaitingHook()) return std::min(timeout, 2u);
		if (Refreshing() && tick >= _deadline) return 0;
		if ((Refreshing() || Local()) && tick < _deadline)
			return uint32_t(std::min<uint64_t>(_deadline - tick, timeout));
		return timeout;
	}
	void Close() noexcept {
		_platform.CancelRefresh();
		if (Local() || Remote()) Show(Phase::Desktop, 0);
		_phase = Phase::Desktop;
	}
private:
	void Show(Phase next, uint64_t now) noexcept {
		_platform.Show();
		_platform.PublishLocal(false);
		_phase = next;
		_deadline = now + 20;
	}
	bool Refreshing() const noexcept {
		return _phase == Phase::RefreshLocal || _phase == Phase::RefreshRemote;
	}
	Platform& _platform;
	Phase _phase = Phase::Desktop;
	// The raw deadline is steady-clock only. Local expiry and the delayed
	// refresh use the view's tick clock and cannot coexist with that wait.
	uint64_t _deadline = 0;
};

} // namespace Magpie::InputCore
