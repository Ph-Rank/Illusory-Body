// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>

namespace Magpie::InputCore {

struct InteractionCanceled {};

// Single UI thread. Calling Windows while handling the head gesture may
// dispatch another message that cancels it or replaces the entire queue.
// Keep the in-progress value alive until the outer call returns, even if
// all slots have been reused. Only the original turn can retire that head.
template<class Gesture, size_t Capacity>
class GestureQueue {
	static_assert(Capacity > 0 && std::is_trivially_copyable_v<Gesture>);
public:
	GestureQueue() noexcept = default;
	GestureQueue(const GestureQueue&) = delete;
	GestureQueue& operator=(const GestureQueue&) = delete;

	class Turn {
	public:
		Turn(const Turn&) = delete;
		Turn& operator=(const Turn&) = delete;
		~Turn() noexcept {
			if (Current()) {
				_queue._active = nullptr;
				_queue.front() = _value;
			}
		}

		bool Current() const noexcept { return _queue._active == &_value; }
		void Check() const {
			if (!Current()) throw InteractionCanceled{};
		}
		Gesture& Get() {
			Check();
			return _value;
		}
		Gesture* operator->() { return &Get(); }
		void Consume() {
			Check();
			_queue.pop_front();
		}

	private:
		friend class GestureQueue;
		explicit Turn(GestureQueue& queue) noexcept : _queue(queue), _value(queue.front()) {
			_queue._active = &_value;
		}
		GestureQueue& _queue;
		Gesture _value;
	};

	[[nodiscard]] Turn Begin() {
		if (empty() || _active) throw InteractionCanceled{};
		return Turn(*this);
	}

	// Handoffs watch the head without acquiring a dispatch turn. Reusing
	// its slot after cancellation must not revive an old observation.
	uint64_t HeadVersion() const noexcept { return _version; }
	void CheckHead(uint64_t version) const {
		if (_version != version) throw InteractionCanceled{};
	}

	size_t size() const noexcept { return _size; }
	bool empty() const noexcept { return !_size; }
	Gesture& front() noexcept { return _active ? *_active : *_data[_head]; }
	Gesture& back() noexcept { return _size == 1 ? front() : *_data[(_head + _size - 1) % Capacity]; }

	[[nodiscard]] bool Push(const Gesture& gesture) noexcept {
		if (_size == Capacity) return false;
		_data[(_head + _size) % Capacity].emplace(gesture);
		if (!_size) ++_version;
		++_size;
		return true;
	}
	void pop_front() noexcept {
		if (empty()) return;
		_active = nullptr;
		_data[_head].reset();
		_head = (_head + 1) % Capacity;
		++_version;
		--_size;
	}
	void clear() noexcept {
		while (!empty()) pop_front();
	}

private:
	std::array<std::optional<Gesture>, Capacity> _data;
	uint64_t _version = 0;
	size_t _head = 0;
	size_t _size = 0;
	Gesture* _active = nullptr;
};

} // namespace Magpie::InputCore
