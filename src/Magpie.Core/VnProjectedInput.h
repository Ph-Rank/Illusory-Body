// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include <windows.h>

namespace Magpie {

enum class SourceAppearanceRequest : uint8_t;
enum class SourceAppearanceState : uint8_t;

// Translates a physical action on our picture to its selected foreground
// game. The capture, rendered picture, and original game window stay put.
class VnProjectedInput {
public:
	static constexpr UINT_PTR TimerId = 0x638;
	static constexpr UINT_PTR HoverTimerId = 0x639;
	static constexpr UINT WakeMessage = WM_APP + 0x63a;
	VnProjectedInput() noexcept;
	~VnProjectedInput();
	void Attach(HWND picture) noexcept;
	void Detach() noexcept;
	void Cancel(bool preserveCursor = false) noexcept;
	bool Available() const noexcept { return bool(_session); }
	void SetSourceAppearance(SourceAppearanceRequest request) noexcept;
	SourceAppearanceState GetSourceAppearance() const noexcept;
	bool Tracking() const noexcept;
	bool BlocksToolbarHover() const noexcept;
	std::optional<POINT> DisplayPosition() const noexcept;
	bool UpdateGamePointerLock() noexcept;
	void DiscardPress(UINT32 pointerId) noexcept;
	bool ApplyGameCursor(HWND receiver) const noexcept;
	bool Handle(HWND receiver, UINT message, WPARAM wParam, LPARAM lParam) noexcept;
	void TouchStarted(HWND receiver) noexcept;
	bool ContactTap(HWND receiver, UINT32 id) noexcept;
	HANDLE InputTimer() const noexcept;
	HANDLE RelayEvent() const noexcept;
	void UpdateRelay() noexcept;
	void ReadRelay() noexcept;
	void ServiceReleaseReply() noexcept;
	void Tick() noexcept;
	void Wake() noexcept;
	void WindowTimer() noexcept;
	void Hover() noexcept;

private:
	struct Session;
	std::shared_ptr<Session> _session;
};

}
