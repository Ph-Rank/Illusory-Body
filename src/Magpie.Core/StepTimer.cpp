#include "pch.h"
#include "StepTimer.h"

using namespace std::chrono;

namespace Magpie {

void StepTimer::Initialize(float minFrameRate, std::optional<float> maxFrameRate, bool sleepToDeadline) noexcept {
	_sleepToDeadline = sleepToDeadline;
	assert(minFrameRate >= 0);
	if (minFrameRate > 0) {
		_maxInterval = duration_cast<nanoseconds>(duration<float>(1 / minFrameRate));
	}

	if (maxFrameRate) {
		assert(*maxFrameRate > 0);
		_minInterval = duration_cast<nanoseconds>(duration<float>(1 / *maxFrameRate));
		assert(_minInterval <= _maxInterval);

		if (_HasMaxInterval()) {
			// 确保最大帧间隔是最小帧间隔的整数倍，这能使帧间隔保持稳定，代价是实际最小帧率可能比要求的稍高一点
			_maxInterval = _maxInterval / _minInterval * _minInterval;
		}
	}
}

// 渲染新帧时以该次循环开始捕获的时间点作为新帧的开始时间，只有这个时间点是我们可以控制的。
// 下图中的 wait 包括等待最大帧率限制和等待新帧，WaitForNextFrame 在此期间多次执行。
// PrepareForRender 在 render 开始前执行。
// 
// _thisFrameStartTime      _nextFrameStartTime
//         │                         │
// ────────▼─────────┬────────┬──────▼─────────
//    wait │ capture │ render │ wait │ capture
//
static StepTimerStatus FrameStatus(Graphics::FrameWake reason,
	StepTimerStatus fallback = StepTimerStatus::WaitingForNewFrame) noexcept {
	switch (reason) {
	case Graphics::FrameWake::Stop: return StepTimerStatus::Stop;
	case Graphics::FrameWake::Failure: return StepTimerStatus::WaitFailed;
	case Graphics::FrameWake::External: return StepTimerStatus::ExternalFrameRead;
	default: return fallback;
	}
}

StepTimerStatus StepTimer::WaitForNextFrame(bool waitMsgForNewFrame, bool& fpsUpdated,
	HANDLE stopEvent, HANDLE externalRead, DWORD firstWaitMs) noexcept {
	fpsUpdated = false;

	if (externalRead && WaitForSingleObject(externalRead, 0) == WAIT_OBJECT_0) {
		return StepTimerStatus::ExternalFrameRead;
	}
	// 不断更新 _nextFrameStartTime 直到新帧到达
	_nextFrameStartTime = steady_clock::now();

	if (_thisFrameStartTime == time_point<steady_clock>{}) {
		// 等待第一帧，无需更新 FPS
		if (waitMsgForNewFrame) {
			return FrameStatus(Graphics::WaitForFrame(stopEvent, externalRead, nullptr, firstWaitMs));
		}

		return StepTimerStatus::WaitingForNewFrame;
	}

	// 包括当前帧的捕获时间和渲染时间以及渲染完成后已经等待的时间
	const nanoseconds delta = _nextFrameStartTime - _thisFrameStartTime;

	if (delta >= _maxInterval) {
		return StepTimerStatus::ForceNewFrame;
	}

	// 没有新帧也应更新 FPS。作为性能优化，强制帧无需更新，因为 PrepareForRender 必定会执行
	fpsUpdated = _UpdateFPS(_nextFrameStartTime);

	if (delta < _minInterval) {
		return FrameStatus(_WaitForMsgAndTimer(_minInterval - delta, stopEvent, externalRead),
			StepTimerStatus::WaitingForFPSLimiter);
	}

	// Keep the existing FPS heartbeat even when the source is static.
	if (waitMsgForNewFrame) {
		if (_HasMaxInterval()) {
			return FrameStatus(_WaitForMsgAndTimer(_maxInterval - delta, stopEvent, externalRead));
		}
		return FrameStatus(Graphics::WaitForFrame(stopEvent, externalRead, nullptr, 500));
	}

	return StepTimerStatus::WaitingForNewFrame;
}

void StepTimer::PrepareForRender() noexcept {
	// 进入新一帧，计算此帧的开始时间
	if (_HasMinInterval()) {
		// 限制最大帧率时帧间隔必须是最小帧间隔的整数倍，_nextFrameStartTime 需要稍微向前修正。
		// 出于同样的原因，最大帧间隔应是最小帧间隔的整数倍。
		_thisFrameStartTime = _nextFrameStartTime -
			(_nextFrameStartTime - _thisFrameStartTime) % _minInterval;
	} else {
		_thisFrameStartTime = _nextFrameStartTime;
	}

	++_framesThisSecond;
	++_frameCount;

	_UpdateFPS(steady_clock::now());
}

Graphics::FrameWake StepTimer::_WaitForMsgAndTimer(
	std::chrono::nanoseconds time, HANDLE stopEvent, HANDLE externalRead) noexcept {
	if (_sleepToDeadline || time > 1ms) {
		if (!_hTimer) {
			_hTimer.reset(CreateWaitableTimerEx(nullptr, nullptr,
				CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS));
		}

		// Sleep 精度太低，我们使用 WaitableTimer 睡眠。负值表示相对时间
		// A reading session can block through the final millisecond. Messages
		// and stop requests still wake it immediately through the same wait.
		using TimerTick = duration<int64_t, std::ratio<1, 10000000>>;
		const auto delay = _sleepToDeadline ? time : time - 1ms;
		LARGE_INTEGER liDueTime{ .QuadPart = -std::max<int64_t>(1, ceil<TimerTick>(delay).count()) };
		if (_hTimer && SetWaitableTimerEx(_hTimer.get(), &liDueTime, 0, NULL, NULL, 0, 0)) {
			return Graphics::WaitForFrame(stopEvent, externalRead, _hTimer.get(), INFINITE);
		}

		const auto timeout = std::clamp<int64_t>(ceil<milliseconds>(time).count(), 1, INFINITE - 1);
		return Graphics::WaitForFrame(stopEvent, externalRead, nullptr, DWORD(timeout));
	}
	Sleep(0);
	return Graphics::FrameWake::Deadline;
}

// FPS 更新时返回 true
bool StepTimer::_UpdateFPS(time_point<steady_clock> now) noexcept {
	if (_lastSecondTime == time_point<steady_clock>{}) {
		// 第一帧
		_lastSecondTime = now;
	} else {
		const nanoseconds delta = now - _lastSecondTime;
		if (delta < 1s) {
			return false;
		}

		_lastSecondTime = now - delta % 1s;
	}

	const uint32_t oldFPS = _framesPerSecond.exchange(_framesThisSecond, std::memory_order_relaxed);
	const bool changed = oldFPS != _framesThisSecond;
	_framesThisSecond = 0;

	return changed;
}

bool StepTimer::_HasMinInterval() const noexcept {
	return _minInterval.count() != 0;
}

bool StepTimer::_HasMaxInterval() const noexcept {
	return _maxInterval.count() != std::numeric_limits<nanoseconds::rep>::max();
}

}
