// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "VnProjection.h"
#include "VnMouseButtons.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <windows.h>

namespace Magpie {

int RunVnPointerSupervisor() noexcept;
int RunVnDesktopCursorRefresh(const wchar_t* arguments) noexcept;
int RunVnSourceAppearanceRestore(const wchar_t* arguments) noexcept;
void SetVnPointerRelayClient(DWORD client) noexcept;

enum class SourceAppearanceRequest : uint8_t { Release, Prepare, Conceal };
enum class SourceAppearanceState : uint8_t { Idle, Preparing, Ready, Concealed, Unavailable };

// The player confirms game coordinates. The desktop helper delivers input
// only to the active game and uses the real mouse state for relayed buttons.
class VnPointerRelay {
public:
	enum class DeliveryResult : uint8_t { Pending, Delivered, Outside, Rejected, Withdrawn };
	static constexpr ULONGLONG MaxPressAge = 90;
	static constexpr ULONGLONG LocalMaxPressAge = 180;
	// Extra time is only for buffering a complete, stationary local tap.
	// Neither the hit-test lease nor an open drag can borrow this budget.
	static constexpr ULONGLONG LocalTapBudget = 440;
	static constexpr ULONGLONG LocalAckGrace = 32;

	struct DeliveryRequest {
		POINT position{};
		HWND hit{};
		DWORD physicalSequence = 0, layout = 0;
		ULONGLONG deadline = 0;
		UINT message = WM_MOUSEMOVE;
		WORD buttonData = 0;
		bool originalRelease = false;
		POINT visual{};
		DWORD hardwareSequence = 0;
		std::optional<DWORD> unroutedHardwareSequence;
		// Present only for a native move from a masked, already owned position.
		// The button still requires the exact final position in the hook.
		std::optional<POINT> moveFrom;
		// A withdrawal retires only the exact release verified at admission.
		// A zero ordinal is valid after wraparound.
		std::optional<uint32_t> pairedRelease;

		// The Win32 transition is the only source of direction. A motion,
		// leave or malformed button cannot acquire a release obligation.
		bool Press() const noexcept {
			const auto* button = InputCore::FindButtonTransition(message, buttonData);
			return button && message == button->down;
		}
		bool Release() const noexcept {
			const auto* button = InputCore::FindButtonTransition(message, buttonData);
			return button && message == button->up;
		}
		bool Valid() const noexcept {
			if (moveFrom && (!unroutedHardwareSequence || originalRelease)) return false;
			if (message == WM_MOUSEMOVE || message == WM_MOUSELEAVE)
				return !buttonData && !originalRelease && !pairedRelease &&
					(message != WM_MOUSELEAVE || !unroutedHardwareSequence);
			const auto* button = InputCore::FindButtonTransition(message, buttonData);
			if (!button) return false;
			if (message == button->down) return !originalRelease && (!pairedRelease || unroutedHardwareSequence);
			return !pairedRelease;
		}

		// A local packet can expire while the broker is reporting its
		// outcome. Keep that slot until acknowledgement or its watchdog.
		// Neither the sender nor the hook may submit past deadline.
		ULONGLONG AcknowledgeBy() const noexcept {
			return deadline + (unroutedHardwareSequence ? LocalAckGrace : 0);
		}
	};

	struct PointerReturn {
		POINT target{}, observed{};
		DWORD hardwareSequence = 0, layout = 0;
		ULONGLONG deadline = 0;
		bool stationary = false;
		HWND cursorSampleWindow{};
		HWND localPositionTarget{};
		DWORD physicalSequence = 0;
		bool restoreDisplayedCursor = false;
		// A correction after touch teardown is valid only before this
		// MonotonicMillis deadline. Zero is an ordinary return/refresh.
		uint64_t correctionUntil = 0;
	};

	struct ParkedPosition {
		POINT native{}, visual{};
		bool dragging = false;
		uint64_t nativeEdgeTicket = 0;
		// The first physical press after a hover must still hit the window
		// that received both the native move and the quiet cursor sample.
		HWND sampledHit{};
	};

	struct CommittedMove {
		POINT point{};
		DWORD hardwareSequence = 0;
	};

	struct Report {
		POINT position{};
		UINT message{};
		DWORD data{};
		DWORD physicalSequence{}, layout{};
		bool originalButton = false;
		uint32_t ordinal = 0; // producer order, including rejected attempts
		ULONGLONG enqueuedAt = 0;
		bool localMouse = false;
		DWORD unroutedHardwareSequence = 0;
	};

	static std::unique_ptr<VnPointerRelay> Start(HWND picture, HWND game, DWORD gamePid, bool receiverLeaveOnly = false) noexcept;
	static bool IsPointerReturn(ULONG_PTR extraInfo) noexcept;
	~VnPointerRelay();
	VnPointerRelay(const VnPointerRelay&) = delete;
	VnPointerRelay& operator=(const VnPointerRelay&) = delete;

	uint64_t ReadTicket() const noexcept;
	void Publish(const VnProjection& projection, const RECT& revealArea,
		HWND guard, HWND toolbar, bool active, std::optional<ParkedPosition> parked) noexcept;
	bool MatchesProjection(const Report& report, const VnProjection& projection) const noexcept;
	void SetSourceAppearance(SourceAppearanceRequest request) noexcept;
	SourceAppearanceState GetSourceAppearance() const noexcept;
	void RecordLocalCursorPlacement(POINT target) noexcept;
	void ExpectInjected(UINT message, POINT position, uint16_t mouseData) noexcept;
	bool Read(Report& report) noexcept;
	void DisarmButtonRelease() noexcept;
	bool OwnsButtonPress() const noexcept;
	bool RelayedButtonIsDown() const noexcept;
	bool QueueDelivery(const DeliveryRequest& request) noexcept;
	DeliveryResult CheckDelivery() const noexcept;
	bool QueuePointerReturn(const PointerReturn& request) noexcept;
	DeliveryResult CheckPointerReturn() const noexcept;
	DWORD HardwareSequence() const noexcept;
	ULONGLONG LastHardwareTime() const noexcept;
	bool LocalGameCursorMasked() const noexcept;
	void HoldLocalCursorMask(ULONGLONG deadline) noexcept;
	DWORD Layout() const noexcept;
	bool Ready() const noexcept;
	DWORD PhysicalSequence() const noexcept;
	UINT PhysicalEvent() const noexcept;
	DWORD DeferredPhysicalMove() const noexcept;
	bool ExitsLocalPicture(DWORD sequence) const noexcept;
	bool PhysicalMovePrepared(DWORD sequence) const noexcept;
	void PreparePhysicalMove(DWORD sequence) noexcept;
	void PresentDesktopPointer(DWORD sequence) noexcept;
	std::optional<CommittedMove> CommittedPhysicalMove(DWORD sequence) const noexcept;
	DWORD QueueOverflow() const noexcept;
	HANDLE Event() const noexcept;

private:
	struct State;
	VnPointerRelay() noexcept;
	std::unique_ptr<State> _state;
};
}
