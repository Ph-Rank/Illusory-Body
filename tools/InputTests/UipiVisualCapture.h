#pragma once

#include <Windows.h>
#include <array>

namespace UipiFixture {

inline constexpr LONG Width = 256;
inline constexpr LONG Height = 192;
inline constexpr std::array Colors = { RGB(83, 47, 129), RGB(36, 122, 91), RGB(148, 83, 39) };

enum class CaptureStage : DWORD { Apartment, Item, Device, FramePool, Session, Readback, Count };

HRESULT ReadMarkerWithWgc(HWND verifiedTarget, CaptureStage& stage) noexcept;
const char* CaptureStageName(CaptureStage stage) noexcept;

}
