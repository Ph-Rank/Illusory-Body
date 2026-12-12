#include "pch.h"
#include "ScalingRuntime.h"
#include "CommonSharedConstants.h"
#include "Logger.h"
#include "ScalingWindow.h"
#include "Win32Helper.h"
#include <dispatcherqueue.h>

namespace Magpie {

ScalingRuntime::ScalingRuntime() : _scalingThread(&ScalingRuntime::_ScalingThreadProc, this) {
}

ScalingRuntime::~ScalingRuntime() {
	_closing.store(true, std::memory_order_release);
	if (_scalingThread.joinable()) {
		const HANDLE hScalingThread = _scalingThread.native_handle();

		if (!wil::handle_wait(hScalingThread, 0)) {
			const DWORD threadId = GetThreadId(hScalingThread);
			// 持续尝试直到 _scalingThread 创建了消息队列
			while (!PostThreadMessage(threadId, WM_QUIT, 0, 0)) {
				if (wil::handle_wait(hScalingThread, 1)) {
					break;
				}
			}

			// 等待缩放线程退出，在此期间必须处理消息队列，否则缩放线程调用
			// SetWindowLongPtr 会导致死锁
			while (true) {
				MSG msg;
				while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
					TranslateMessage(&msg);
					DispatchMessage(&msg);
				}

				if (MsgWaitForMultipleObjectsEx(1, &hScalingThread,
					INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_OBJECT_0) {
					// WAIT_OBJECT_0 表示缩放线程已退出
					// WAIT_OBJECT_0 + 1 表示有新消息
					break;
				}
			}
		}
		
		_scalingThread.join();
	}
}

bool ScalingRuntime::Start(HWND hwndSrc, ScalingOptions&& options, bool force) {
	return _TryEnqueue([this, hwndSrc, options(std::move(options)), force]() mutable {
		const auto& feedback = options.feedback;
		ScalingWindow& scalingWindow = ScalingWindow::Get();
		// A cancelled start must not tear down its replacement. The player
		// also needs a terminal reply if admission failed after enqueueing.
		if (feedback && feedback->Cancelled()) return;
		if ((scalingWindow && !force) || (feedback && !feedback->MatchesSource(hwndSrc))) {
			if (feedback) feedback->Failed(ScalingError::InvalidSourceWindow);
			return;
		}

		scalingWindow.Stop();
		if (feedback && feedback->Cancelled()) return;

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

bool ScalingRuntime::_InitializeDispatcher() noexcept {
	// Every failure must release callers waiting for initialization. A null
	// queue denotes a failed startup and is never used to dispatch commands.
	const auto publish = wil::scope_exit([this] {
		_dispatcherInitialized.store(true, std::memory_order_release);
		_dispatcherInitialized.notify_all();
	});
	try {
		winrt::init_apartment(winrt::apartment_type::single_threaded);
		winrt::DispatcherQueueController dqc{ nullptr };
		winrt::check_hresult(CreateDispatcherQueueController(
			DispatcherQueueOptions{
				.dwSize = sizeof(DispatcherQueueOptions),
				.threadType = DQTYPE_THREAD_CURRENT
			},
			(PDISPATCHERQUEUECONTROLLER*)winrt::put_abi(dqc)
		));
		_dispatcher = dqc.DispatcherQueue();
		return bool(_dispatcher);
	} catch (const winrt::hresult_error& e) {
		Logger::Get().ComError("Initialize scaling dispatcher", e.code());
		return false;
	}
}

void ScalingRuntime::_ScalingThreadProc() noexcept {
	using namespace std::chrono;

#ifdef _DEBUG
	SetThreadDescription(GetCurrentThread(), L"Magpie-缩放线程");
#endif

	if (!_InitializeDispatcher()) return;

	ScalingWindow& scalingWindow = ScalingWindow::Get();
	ScalingWindow::Dispatcher(_dispatcher);

	// Give ready input a turn before either kind of frame. An animated source
	// can post render messages often enough to bypass the periodic render path.
	const auto serviceProjectedInput = [&scalingWindow] {
		auto& input = scalingWindow._projectedInput;
		if (const HANDLE event = input.RelayEvent(); event && WaitForSingleObject(event, 0) == WAIT_OBJECT_0)
			input.ReadRelay();
		if (const HANDLE timer = input.InputTimer(); timer && WaitForSingleObject(timer, 0) == WAIT_OBJECT_0)
			input.Tick();
	};

	time_point<steady_clock> lastRenderTime;

	MSG msg;
	while (true) {
		unsigned dispatchedMessages = 0;
		while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
			if (msg.message == WM_QUIT) {
				scalingWindow.Stop();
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
			const HANDLE inputTimer = scalingWindow._projectedInput.InputTimer();
			scalingWindow._projectedInput.UpdateRelay();
			const HANDLE relayEvent = scalingWindow._projectedInput.RelayEvent();
			HANDLE waits[2]{};
			DWORD count = 0;
			if (inputTimer) waits[count++] = inputTimer;
			if (relayEvent) waits[count++] = relayEvent;
			const DWORD woke = MsgWaitForMultipleObjectsEx(count, waits, restMs, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
			if (inputTimer && woke == WAIT_OBJECT_0) scalingWindow._projectedInput.Tick();
			if (relayEvent && woke == WAIT_OBJECT_0 + (inputTimer ? 1 : 0)) scalingWindow._projectedInput.ReadRelay();
		} else if (scalingWindow.IsSrcRepositioning()) {
			std::optional<bool> repositioning =
				IsSrcRepositioning(scalingWindow.SrcTracker(), scalingWindow.Options().sourceStartupTimeoutMs);
			if (repositioning.has_value()) {
				if (*repositioning) {
					// 等待调整完成
					_State(ScalingState::Waiting);
					MsgWaitForMultipleObjectsEx(0, nullptr, 10, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
				} else {
					// 重新缩放。初始化时视为处于缩放状态
					_State(ScalingState::Scaling);
					ScalingWindow::Get().RestartAfterSrcRepositioned();
				}
			} else {
				// 取消缩放
				ScalingWindow::Get().CleanAfterSrcRepositioned();
				_State(ScalingState::Idle);
			}
		} else {
			_State(ScalingState::Idle);
			lastRenderTime = {};
			WaitMessage();
		}
	}
}

bool ScalingRuntime::_TryEnqueue(const winrt::DispatcherQueueHandler& handler) noexcept {
	if (_closing.load(std::memory_order_acquire)) return false;
	const auto& dispatcher = _Dispatcher();
	if (!dispatcher) return false;
	try {
		return dispatcher.TryEnqueue(handler);
	} catch (const winrt::hresult_error& e) {
		Logger::Get().ComError("Queue scaling command", e.code());
		return false;
	}
}

const winrt::DispatcherQueue& ScalingRuntime::_Dispatcher() noexcept {
	_dispatcherInitialized.wait(false, std::memory_order_acquire);
	return _dispatcher;
}

void ScalingRuntime::_State(ScalingState value) {
	if (_state.exchange(value, std::memory_order_relaxed) != value) {
		StateChanged.Invoke(value);
	}
}

}
