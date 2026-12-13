// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <windows.h>

namespace Magpie::InputCore {

// A gesture always starts with one known pixel. Its path is a value, not
// a pointer into an allocation owned by an in-progress window callback.
class ContactPath;
extern "C" void ib_contact_append(ContactPath&, POINT) noexcept;
class ContactPath {
public:
	static constexpr size_t Capacity = 32;
	ContactPath(POINT first) noexcept : _samples{ first } {}

	size_t size() const noexcept { return _count; }
	POINT front() const noexcept { return _samples[0]; }
	POINT AtOrLast(size_t index) const noexcept {
		return _samples[index < _count ? index : _count - 1];
	}
	void Append(POINT at) noexcept { ib_contact_append(*this, at); }

private:
	POINT _samples[Capacity];
	uint32_t _count = 1;
};
static_assert(sizeof(ContactPath) == 260 && alignof(ContactPath) == 4);
static_assert(std::is_trivially_copyable_v<ContactPath> && std::is_standard_layout_v<ContactPath>);

} // namespace Magpie::InputCore
