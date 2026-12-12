#pragma once
#include "CaptureSnapshot.h"
#include "Event.h"
#include "ScalingThreadLink.h"

namespace Magpie {

enum class ScalingState {
	Idle,
	Scaling,
	Waiting
};

enum class ComparisonView { Unavailable, Enhanced, Bilinear };
using ComparisonViewCallback = std::function<void(ComparisonView)>;

class ScalingRuntime {
public:
	ScalingRuntime();
	~ScalingRuntime();

	bool Start(HWND hwndSrc, struct ScalingOptions&& options, bool force);

	void ToggleScaling(bool isWindowedMode);

	void SwitchToolbarState();
	void SetPlayerAppearance(struct VnPlayerAppearance appearance);

	void TakeScreenshot();
	void CaptureSourceSnapshot(CaptureSnapshotCallback callback);
	void ToggleComparison(ComparisonViewCallback callback);

	void Stop();

	ScalingState State() const noexcept {
		return _state.load(std::memory_order_relaxed);
	}

	// 调用者应处理线程同步
	MultithreadEvent<ScalingState> StateChanged;

private:
	void _ScalingThreadProc() noexcept;

	bool _TryEnqueue(const winrt::DispatcherQueueHandler& handler) noexcept;

	void _State(ScalingState value);

	winrt::DispatcherQueue _dispatcher{ nullptr };
	ScalingThreadLink _link;
	std::atomic<ScalingState> _state = ScalingState::Idle;

	// Start the worker last. It publishes the dispatcher and initial state
	// as soon as the new thread can run.
	std::thread _scalingThread;
};

}
