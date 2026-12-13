#include "pch.h"
#include "ScalingRuntime.h"
#include "CommonSharedConstants.h"
#include "Logger.h"
#include "ScalingWindow.h"
#include "Win32Helper.h"
#include "StaDispatcher.h"

namespace Magpie {

ScalingRuntime::ScalingRuntime() {
	if (!_link.Initialize()) {
		_link.Close();
		Logger::Get().Win32Error("Create scaling thread events");
		return;
	}
	_scalingThread = std::thread(&ScalingRuntime::_ScalingThreadProc, this);
}

ScalingRuntime::~ScalingRuntime() {
	_link.Close();
	if (!_scalingThread.joinable()) return;
	if (!WaitForScalingThread(_scalingThread.native_handle())) {
		Logger::Get().Win32Error("Wait for scaling thread");
	}
	_scalingThread.join();
}

bool ScalingRuntime::Start(HWND hwndSrc, ScalingOptions&& options, bool force) {
	return _TryEnqueue([this, hwndSrc, options(std::move(options)), force]() mutable {
		const auto& feedback = options.feedback;
		ScalingWindow& scalingWindow = ScalingWindow::Get();
		// A cancelled start must not tear down its replacement. The player
		// also needs a terminal reply if admission failed after enqueueing.
		const auto abandoned = [&] {
			if (_link.Closing()) {
				if (feedback) feedback->Finished();
				return true;
			}
			return feedback && feedback->Cancelled();
		};
		if (abandoned()) return;
		if ((scalingWindow && !force) || (feedback && !feedback->MatchesSource(hwndSrc))) {
			if (feedback) feedback->Failed(ScalingError::InvalidSourceWindow);
			return;
		}

		scalingWindow.Stop();
		if (abandoned()) return;

		// 初始化时视为处于缩放状态
		_State(ScalingState::Scaling);
		scalingWindow.Start(hwndSrc, std::move(options));
	});
}

void ScalingRuntime::ToggleScaling(bool isWindowedMode) {
	_TryEnqueue([isWindowedMode]() {
		if (ScalingWindow& scalingWindow = ScalingWindow::Get()) {
			scalingWindow.ToggleScaling(isWindowedMode);
		};
	});
}

void ScalingRuntime::SwitchToolbarState() {
	_TryEnqueue([]() {
		if (ScalingWindow& scalingWindow = ScalingWindow::Get()) {
			scalingWindow.SwitchToolbarState();
		};
	});
}

void ScalingRuntime::SetPlayerAppearance(VnPlayerAppearance appearance) {
	_TryEnqueue([appearance]() { ScalingWindow::Get().SetPlayerAppearance(appearance); });
}

void ScalingRuntime::TakeScreenshot() {
	_TryEnqueue([]() {
		if (ScalingWindow& scalingWindow = ScalingWindow::Get()) {
			scalingWindow.TakeScreenshot();
		};
	});
}

void ScalingRuntime::CaptureSourceSnapshot(CaptureSnapshotCallback callback) {
	if (!_TryEnqueue([callback]() {
		if (ScalingWindow& window = ScalingWindow::Get()) {
			window.CaptureSourceSnapshot(callback);
		} else {
			callback(nullptr);
		}
	})) {
		callback(nullptr);
	}
}

void ScalingRuntime::ToggleComparison(ComparisonViewCallback callback) {
	if (!_TryEnqueue([callback]() {
		if (ScalingWindow& window = ScalingWindow::Get()) {
			window.ToggleComparison(callback);
		} else {
			callback(ComparisonView::Unavailable);
		}
	})) {
		callback(ComparisonView::Unavailable);
	}
}

void ScalingRuntime::Stop() {
	_TryEnqueue([]() {
		ScalingWindow::Get().Stop();
	});
}

static std::optional<bool> IsSrcRepositioning(const SrcTracker& source, UINT timeoutMs) noexcept {
	if (!source.MatchesWindowThread()) {
		Logger::Get().Info("源窗口已销毁");
		return std::nullopt;
	}
	const HWND hwndSrc = source.Handle();

	// 窗口不可见或最小化则继续等待。注意 showCmd 不能准确判断窗口可见性，
	// 应使用 IsWindowVisible。
	if (!IsWindowVisible(hwndSrc)) {
		return true;
	}

	if (Win32Helper::IsWindowHung(hwndSrc, timeoutMs)) {
		Logger::Get().Info("源窗口已挂起");
		return std::nullopt;
	}

	const UINT showCmd = Win32Helper::GetWindowShowCmd(hwndSrc);
	if (showCmd == SW_SHOWMAXIMIZED) {
		// 窗口最大化则尝试缩放，失败会显示错误消息
		return false;
	} else if (showCmd == SW_SHOWMINIMIZED) {
		return true;
	}

	// 检查源窗口是否正在调整大小或移动
	GUITHREADINFO guiThreadInfo{ .cbSize = sizeof(GUITHREADINFO) };
	if (!GetGUIThreadInfo(GetWindowThreadProcessId(hwndSrc, nullptr), &guiThreadInfo)) {
		Logger::Get().Win32Error("GetGUIThreadInfo 失败");
		return std::nullopt;
	}

	return bool(guiThreadInfo.flags & GUI_INMOVESIZE);
}

void ScalingRuntime::_ScalingThreadProc() noexcept {
	using namespace std::chrono;

#ifdef _DEBUG
	SetThreadDescription(GetCurrentThread(), L"Magpie-缩放线程");
#endif

	if (_link.Closing()) return;
	StaDispatcher dispatcher;
	if (const HRESULT hr = dispatcher.Start(_dispatcher); FAILED(hr)) {
		_link.Close();
		Logger::Get().ComError("Initialize scaling dispatcher", hr);
		return;
	}
	ScalingWindow& scalingWindow = ScalingWindow::Get();
	ScalingWindow::Dispatcher(_dispatcher);
	const auto retire = wil::scope_exit([&] {
		_link.Close();
		scalingWindow.Stop();
		if (const HRESULT hr = dispatcher.Shutdown(); FAILED(hr)) {
			Logger::Get().ComError("Shut down scaling dispatcher", hr);
		}
		ScalingWindow::Dispatcher(nullptr);
	});
	if (!_link.Publish()) return;

	// Give ready input a turn before either kind of frame. An animated source
	// can post render messages often enough to bypass the periodic render path.
	const auto serviceProjectedInput = [&scalingWindow] {
		auto& input = scalingWindow._projectedInput;
		if (const HANDLE event = input.RelayEvent(); event && WaitForSingleObject(event, 0) == WAIT_OBJECT_0)
			input.ReadRelay();
		input.ServiceReleaseReply();
		if (const HANDLE timer = input.InputTimer(); timer && WaitForSingleObject(timer, 0) == WAIT_OBJECT_0)
			input.Tick();
	};

	time_point<steady_clock> lastRenderTime;

	MSG msg{};
	while (!_link.Closing()) {
		unsigned dispatchedMessages = 0;
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
			if (msg.message == WM_QUIT || _link.Closing()) {
				return;
			} else if (msg.message == CommonSharedConstants::WM_FRONTEND_RENDER &&
				msg.hwnd == scalingWindow.Handle()) {
				serviceProjectedInput();
				if (msg.hwnd != scalingWindow.Handle()) continue;
				lastRenderTime = steady_clock::now();
			}

			DispatchMessage(&msg);
			// Toolbar, input and compositor notifications can keep this queue
			// busy even when no render message reaches the front of it.
			if (++dispatchedMessages == 16) {
				serviceProjectedInput();
				dispatchedMessages = 0;
			}
		}

		if (_link.Closing()) return;
		// PeekMessage may complete an asynchronous native release probe
		// without returning a posted message.
		scalingWindow._projectedInput.ServiceReleaseReply();
		ScalingWake wake;
		if (scalingWindow) {
			_State(ScalingState::Scaling);

			const auto now = steady_clock::now();
			const auto& options = scalingWindow.Options();
			// WGC and toolbar events immediately wake the protected player. A
			// static page only needs periodic source visibility and geometry checks.
			const milliseconds timeout(options.detachedOutput
				? 50
				: options.playerView != VnPlayerView::None || options.IsStreamingInput() || options.IsAlignedInput()
					? 16 : options.Is3DGameMode() ? 8 : 2);
			nanoseconds rest = timeout - (now - lastRenderTime);
			if (rest.count() <= 0) {
				serviceProjectedInput();
				if (!scalingWindow) continue;
				lastRenderTime = steady_clock::now();
				rest = timeout;
				scalingWindow.Render();
			}
			
			// 值为 1000000
			constexpr auto ratio = std::ratio_divide<std::milli, std::nano>().num;
			// 向上取整
			const DWORD restMs = DWORD((rest.count() + ratio - 1) / ratio);
			// Meet input deadlines on this STA without enabling a process-wide
			// timer period or changing the renderer's wake cadence.
			auto& input = scalingWindow._projectedInput;
			input.UpdateRelay();
			wake = _link.Wait(restMs, input.InputTimer(), input.RelayEvent());
			if (wake == ScalingWake::Timer) input.Tick();
			else if (wake == ScalingWake::Relay) input.ReadRelay();
		} else if (scalingWindow.IsSrcRepositioning()) {
			std::optional<bool> repositioning =
				IsSrcRepositioning(scalingWindow.SrcTracker(), scalingWindow.Options().sourceStartupTimeoutMs);
			if (repositioning.has_value()) {
				if (*repositioning) {
					// 等待调整完成
					_State(ScalingState::Waiting);
					wake = _link.Wait(10);
				} else {
					// 重新缩放。初始化时视为处于缩放状态
					_State(ScalingState::Scaling);
					if (!_link.Closing()) scalingWindow.RestartAfterSrcRepositioned();
					continue;
				}
			} else {
				// 取消缩放
				scalingWindow.CleanAfterSrcRepositioned();
				_State(ScalingState::Idle);
				continue;
			}
		} else {
			_State(ScalingState::Idle);
			lastRenderTime = {};
			wake = _link.Wait(INFINITE);
		}
		if (wake == ScalingWake::Stop) return;
		if (wake == ScalingWake::Failure) {
			Logger::Get().Win32Error("Wait for scaling events");
			return;
		}
	}
}

bool ScalingRuntime::_TryEnqueue(const winrt::DispatcherQueueHandler& handler) noexcept {
	constexpr DWORD startupTimeoutMs = 15'000;
	if (!_scalingThread.joinable() || !_link.Ready(_scalingThread.native_handle(), startupTimeoutMs)) return false;
	try {
		return _dispatcher.TryEnqueue(handler);
	} catch (const winrt::hresult_error& e) {
		Logger::Get().ComError("Queue scaling command", e.code());
		return false;
	}
}

void ScalingRuntime::_State(ScalingState value) {
	if (_state.exchange(value, std::memory_order_relaxed) != value) {
		StateChanged.Invoke(value);
	}
}

}
