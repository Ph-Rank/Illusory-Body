// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstddef>
#include <windows.h>

namespace Magpie::InputCore {

// Millisecond intervals used by the deterministic input states. The
// hardware tick in Stamp::time can wrap and multiple reports can share it.
// Never subtract a device or GetTickCount64 timestamp from this clock.
inline uint64_t MonotonicMillis() noexcept {
    using namespace std::chrono;
    return uint64_t(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

struct Epoch {
    DWORD layout, physical, unrouted;
    bool operator==(const Epoch&) const noexcept = default;
};
struct Stamp {
    ULONGLONG now;
    DWORD time;
    Epoch epoch;
};
struct Edge {
    UINT message{};
    DWORD data{};
    POINT physical{};
};
// A relative report gives device counts, whereas our hook and every
// candidate origin use physical desktop pixels. Estimate the comparable
// displacement only at default linear speed. A hint can confirm an
// origin, never generate another move. Absolute reports bypass this.
inline POINT RelativeHint(POINT counts, UINT dpi, bool (*isLinear)() noexcept) noexcept {
    constexpr int64_t base = USER_DEFAULT_SCREEN_DPI;
    if (dpi <= base || dpi > 8 * base || !isLinear()) return counts;
    const auto axis = [dpi](LONG value) noexcept {
        const int64_t product = int64_t(value) * dpi;
        const int64_t rounded = (product + (value < 0 ? -base / 2 : base / 2)) / base;
        return LONG(std::clamp<int64_t>(rounded, LONG_MIN, LONG_MAX));
    };
    return {axis(counts.x), axis(counts.y)};
}

struct Sample {
    POINT proposed{}, before{}, placements[3]{};
    uint32_t valid = 0;
    POINT opening{};
    // The local slot normally names the most recent destination. While
    // crossing it, one endpoint is already 'before'. Keep only the other.
    void SetConcurrentOrigin(POINT other, bool linear) noexcept {
        if (other.x != placements[2].x || other.y != placements[2].y) valid &= ~(1u << 2);
        placements[2] = other;
        // The accelerated slot is restricted to a fresh reversal.
        valid |= linear ? (1u << 3) : (1u << 4);
    }
    // Device proof only. Never let this point influence the fallback
    // estimate when there is no relative hardware report.
    void SetOpeningOrigin(POINT point) noexcept {
        opening = point;
        valid |= 1u << 5;
    }
    template<size_t Index>
    void SetOrigin(POINT point) noexcept {
        static_assert(Index < 3);
        placements[Index] = point;
        valid |= 1u << Index;
    }
    POINT RelativeDelta() const noexcept;
    POINT RelativeDelta(POINT raw) const noexcept;
};

enum class Route : uint32_t { Continue, Consumed, ReleaseFirst };
enum class ButtonOrder : uint32_t { Other, HeldUp, Press };
enum class Movement : uint32_t { None, Relative, Absolute };
struct Commands {
    ULONGLONG deadline;
    Route route;
    Movement movement;
    POINT position, before;
    DWORD time;
    Edge priorEdge;
};

static_assert(sizeof(Stamp) == 24 && sizeof(Sample) == 52 && sizeof(Commands) == 56 && sizeof(Edge) == 16);
static_assert(sizeof(POINT) == 8 && sizeof(Epoch) == 12);
static_assert(offsetof(Epoch, physical) == 4 && offsetof(Epoch, unrouted) == 8);
static_assert(offsetof(Stamp, time) == 8 && offsetof(Stamp, epoch) == 12);
static_assert(offsetof(Sample, before) == 8 && offsetof(Sample, placements) == 16 && offsetof(Sample, valid) == 40);
static_assert(offsetof(Sample, opening) == 44);
static_assert(offsetof(Edge, data) == 4 && offsetof(Edge, physical) == 8);
static_assert(offsetof(Commands, route) == 8 && offsetof(Commands, movement) == 12);
static_assert(offsetof(Commands, position) == 16 && offsetof(Commands, before) == 24);
static_assert(offsetof(Commands, time) == 32 && offsetof(Commands, priorEdge) == 36);

namespace Detail {
struct alignas(8) Storage { std::byte data[176]; };
extern "C" {
    void ib_mouse_init(Storage&) noexcept;
    Commands ib_mouse_motion(Storage&, Stamp, const Sample&) noexcept;
    Commands ib_mouse_button(Storage&, Stamp, Edge, ButtonOrder) noexcept;
    Commands ib_mouse_raw(Storage&, Stamp, POINT, uint32_t, Edge) noexcept;
    Commands ib_mouse_advance(Storage&, Stamp) noexcept;
    uint64_t ib_mouse_device(Storage&, Epoch, uint32_t) noexcept;
    POINT ib_mouse_delta(const Sample&, POINT, uint32_t) noexcept;
}
}

inline POINT Sample::RelativeDelta() const noexcept { return Detail::ib_mouse_delta(*this, {}, 0); }
inline POINT Sample::RelativeDelta(POINT raw) const noexcept { return Detail::ib_mouse_delta(*this, raw, 1); }

// The native thread owns this state. No Rust reference survives a call.
// Set the deadline before performing a Windows action that can re-enter us.
class PointerStream {
public:
    PointerStream() noexcept { Reset(); }
    PointerStream(const PointerStream&) = delete;
    PointerStream& operator=(const PointerStream&) = delete;

    void Reset() noexcept {
        Detail::ib_mouse_init(_storage);
        _deadline = 0;
    }
    ULONGLONG Deadline() const noexcept { return _deadline; }
    Commands Motion(Stamp stamp, const Sample& sample) noexcept {
        return Accept(Detail::ib_mouse_motion(_storage, stamp, sample));
    }
    Commands Button(Stamp stamp, Edge edge, ButtonOrder order) noexcept {
        return Accept(Detail::ib_mouse_button(_storage, stamp, edge, order));
    }
    Commands Raw(Stamp stamp, POINT value, bool absolute, Edge up) noexcept {
        return Accept(Detail::ib_mouse_raw(_storage, stamp, value, absolute, up));
    }
    Commands Advance(Stamp stamp) noexcept {
        return Accept(Detail::ib_mouse_advance(_storage, stamp));
    }
    void RememberDevice(Epoch epoch, bool absolute) noexcept {
        _deadline = Detail::ib_mouse_device(_storage, epoch, absolute);
    }
private:
    Commands Accept(Commands commands) noexcept {
        _deadline = commands.deadline;
        return commands;
    }
    Detail::Storage _storage;
    ULONGLONG _deadline = 0;
};

} // namespace Magpie::InputCore
