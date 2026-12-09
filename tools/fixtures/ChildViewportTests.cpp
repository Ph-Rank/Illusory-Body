// SPDX-License-Identifier: GPL-3.0-only
#include "../../src/VnUpscaler/ChildViewport.h"
#include "../../src/VnUpscaler/ChildViewportMonitor.h"

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string_view>

using namespace Vn;

namespace {

void Require(bool condition, const char* message) {
	if (!condition) {
		throw std::runtime_error(message);
	}
}

void Passed(const char* test) {
	std::printf("{\"case\":\"%s\",\"status\":\"pass\"}\n", test);
}

ChildViewportSelector Select(std::initializer_list<ChildViewportSegment> path) {
	return { ChildViewportSelector::CurrentVersion, path };
}

void BoundsEqual(const std::optional<RECT>& actual, const RECT& wanted, const char* message) {
	Require(actual && EqualRect(&*actual, &wanted), message);
}

void Status(const ChildViewportEnumeration& windows, const ChildViewportSelector& selector,
	ChildViewportStatus expected, const char* message) {
	const auto result = ResolveChildViewport(windows, selector);
	Require(result.status == expected && bool(result.bounds) == (expected == ChildViewportStatus::Resolved), message);
}

void PureCases() {
	const RECT root{ -900, -650, -28, 34 };
	const auto browser = Select({{L"Chrome_RenderWidgetHostHWND", 1008}});
	ChildViewportEnumeration browserWindows{root, {{browser, RECT{-900, -592, -28, 34}, 192}}};
	BoundsEqual(FindPlayerRenderArea(browserWindows).bounds, *browserWindows.candidates[0].bounds,
		"browser drawing surface below a custom caption");
	browserWindows.candidates.push_back({Select({{L"AppRender", 2}}), RECT{-900, -592, -28, 34}, 192});
	Require(FindPlayerRenderArea(browserWindows).status == ChildViewportStatus::Ambiguous, "two drawing surfaces keep the whole client");
	browserWindows.candidates.back() = {browser, std::nullopt, 192};
	Require(FindPlayerRenderArea(browserWindows).status == ChildViewportStatus::Ambiguous, "duplicate drawing child identity kept during recreation");
	browserWindows.candidates.resize(1);
	browserWindows.candidates[0].bounds = RECT{-900, -592, -228, 34};
	Require(!FindPlayerRenderArea(browserWindows).bounds, "a split view keeps the game's side controls");
	browserWindows.candidates[0].bounds = RECT{-900, -592, -28, -60};
	Require(!FindPlayerRenderArea(browserWindows).bounds, "bottom HUD outside the drawing child stays visible");
	const RECT child{ -852, -590, -52, 10 };
	const auto target = Select({ { L"GameHost", 40 }, { L"RenderView", 101 } });
	const auto alias = Select({ { L"gameHOST", 40 }, { L"renderview", 101 } });
	const auto smaller = Select({ { L"RenderView", 101 } });
	const auto known = Select({ { L"GameHost", 40 }, { L"RenderView", 102 } });
	ChildViewportEnumeration state{ root, {
		{ smaller, RECT{ -800, -500, -520, -200 } },
		{ target, child },
		{ known, std::nullopt }
	} };
	Require(ValidChildViewportSelector(target) && SameChildViewportSelector(target, alias),
		"Win32 class case should preserve the selector identity");
	Require(!SameChildViewportSelector(target, smaller), "full parent path defines the identity");
	Require(!SameChildViewportSelector(target, known), "positive control IDs distinguish exact choices");
	auto invalid = target;
	invalid.version = 2;
	Status(state, invalid, ChildViewportStatus::InvalidSelector, "unsupported selector version accepted");
	invalid = target;
	invalid.path.back().className = std::wstring(301, L'x');
	Require(!ValidChildViewportSelector(invalid), "impossible Win32 class length accepted");
	Status({}, target, ChildViewportStatus::RootUnavailable, "unavailable root did not trigger fallback");
	Status(state, known, ChildViewportStatus::UnusableGeometry, "missing viewport geometry did not trigger fallback");
	BoundsEqual(ResolveChildViewport(state, alias).bounds, child, "exact child bounds did not survive matching");
	Require(RankChildViewports(state) == std::vector<size_t>{ 1, 0 }, "valid choices were not ranked by area");
	state.candidates.push_back({ alias, std::nullopt });
	Status(state, target, ChildViewportStatus::Ambiguous, "invalid geometry must not break an identity tie");
	Require(RankChildViewports(state) == std::vector<size_t>{ 0 }, "ambiguous viewport still ranked as available");
	state.candidates.erase(state.candidates.begin() + 1);
	state.candidates.pop_back();
	Status(state, target, ChildViewportStatus::Missing, "a different class path or ID matched a missing viewport");
	Passed("versioned-path-identity-and-fallback");

	const auto normalized = NormalizeChildViewport(root, child);
	Require(normalized && std::abs((*normalized)[0] - 48.0 / 872) < 0.000001 &&
		std::abs((*normalized)[1] - 60.0 / 684) < 0.000001 &&
		std::abs((*normalized)[2] - 848.0 / 872) < 0.000001 &&
		std::abs((*normalized)[3] - 660.0 / 684) < 0.000001, "asymmetric negative-screen crop was wrong");
	Require(!NormalizeChildViewport(root, RECT{ -1000, -590, -52, 10 }), "out-of-root viewport accepted");
	Require(!NormalizeChildViewport(root, RECT{ -852, -590, -844, -580 }), "undersized viewport accepted");
	constexpr LONG minimum = (std::numeric_limits<LONG>::min)();
	constexpr LONG maximum = (std::numeric_limits<LONG>::max)();
	Require(!NormalizeChildViewport({ minimum, minimum, maximum, maximum },
		{ maximum - 64, maximum - 64, maximum, maximum }), "unrepresentable fractional crop accepted");
	Passed("asymmetric-physical-crop-normalization");
}

void Register(HINSTANCE instance, const wchar_t* name) {
	WNDCLASSW description{};
	description.hInstance = instance;
	description.lpszClassName = name;
	description.lpfnWndProc = DefWindowProcW;
	Require(RegisterClassW(&description) != 0, "registering test window class failed");
}

class Window {
public:
	explicit Window(HWND hwnd) : handle(hwnd) { Require(handle != nullptr, "creating test window failed"); }
	~Window() {
		if (handle) DestroyWindow(handle);
	}
	Window(const Window&) = delete;
	Window& operator=(const Window&) = delete;

	HWND handle;
};

HWND Child(HINSTANCE instance, HWND parent, const wchar_t* className, int id,
	int x, int y, int width, int height) {
	return CreateWindowExW(0, className, L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, x, y, width, height, parent,
		reinterpret_cast<HMENU>(INT_PTR(id)), instance, nullptr);
}

RECT ExpectedPhysicalClient(HWND window) {
	RECT client{};
	Require(GetClientRect(window, &client) != FALSE, "querying logical client failed");
	POINT logicalStart{ client.left, client.top };
	POINT logicalEnd{ client.right, client.bottom };
	Require(ClientToScreen(window, &logicalStart) && ClientToScreen(window, &logicalEnd), "mapping logical client failed");
	Require(LogicalToPhysicalPointForPerMonitorDPI(window, &logicalStart) &&
		LogicalToPhysicalPointForPerMonitorDPI(window, &logicalEnd), "mapping physical client failed");
	return { logicalStart.x, logicalStart.y, logicalEnd.x, logicalEnd.y };
}

void LiveCases(bool legacyDpi) {
	const DPI_AWARENESS_CONTEXT target = legacyDpi ?
		DPI_AWARENESS_CONTEXT_UNAWARE : DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2;
	Require(SetProcessDpiAwarenessContext(target) != FALSE, "configuring fixture DPI awareness failed");
	const auto threadDpi = GetThreadDpiAwarenessContext();
	const HINSTANCE instance = GetModuleHandleW(nullptr);
	constexpr wchar_t Root[] = L"VN Child Viewport Test Host";
	constexpr wchar_t Pane[] = L"VN Child Viewport Test Pane";
	constexpr wchar_t Canvas[] = L"VN Child Viewport Test Canvas";
	Register(instance, Root);
	Register(instance, Pane);
	Register(instance, Canvas);
	const DWORD noActivate = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
	// These passive Win32 test windows stay outside the visible desktop.
	const Window root(CreateWindowExW(noActivate, Root, L"", WS_POPUP, -16000, -16000, 900, 700,
		nullptr, nullptr, instance, nullptr));
	ShowWindow(root.handle, SW_SHOWNOACTIVATE);
	const Window pane(Child(instance, root.handle, Pane, 10, 20, 30, 660, 520));
	const auto selected = Select({ { Pane, 10 }, { Canvas, 101 } });
	{
		Window child(Child(instance, pane.handle, Canvas, 101, 50, 60, 410, 310));
		const auto initial = EnumerateChildViewports(root.handle);
		BoundsEqual(initial.rootClient, ExpectedPhysicalClient(root.handle), "physical root geometry was wrong");
		BoundsEqual(ResolveChildViewport(initial, selected).bounds, ExpectedPhysicalClient(child.handle),
			"nested child viewport geometry was wrong");
		Require(ResolveChildViewport(initial, selected).window == child.handle, "the live nested input window was lost");
		Require(AreDpiAwarenessContextsEqual(threadDpi, GetThreadDpiAwarenessContext()),
			"enumeration changed the caller's thread DPI context");
		Require(!EnumerateChildViewports(pane.handle).rootClient, "child was accepted as capture root");
		Passed("top-level-identity-and-nested-physical-dpi");

		constexpr UINT passive = SWP_NOACTIVATE | SWP_NOZORDER;
		Require(SetWindowPos(child.handle, nullptr, 570, 410, 330, 280, passive), "moving child fixture failed");
		const RECT childBounds = ExpectedPhysicalClient(child.handle);
		const RECT paneBounds = ExpectedPhysicalClient(pane.handle);
		RECT clipped{};
		Require(IntersectRect(&clipped, &childBounds, &paneBounds), "test child did not intersect its parent");
		BoundsEqual(ResolveChildViewport(root.handle, selected).bounds, clipped,
			"child viewport did not keep its new clipped geometry");
		Require(SetWindowPos(root.handle, nullptr, -15000, -15000, 1100, 800, passive), "resizing root fixture failed");
		BoundsEqual(EnumerateChildViewports(root.handle).rootClient, ExpectedPhysicalClient(root.handle),
			"moving or resizing the owner left stale bounds");
		Require(SetWindowPos(child.handle, nullptr, 850, 900, 330, 280, passive), "clipping child fixture failed");
		Status(EnumerateChildViewports(root.handle), selected, ChildViewportStatus::UnusableGeometry,
			"child outside its parent became a usable viewport");
		Passed("source-resize-move-and-ancestor-clipping");
	}
	Status(EnumerateChildViewports(root.handle), selected, ChildViewportStatus::Missing, "destroyed child was retained");
	const Window changed(Child(instance, pane.handle, Canvas, 102, 60, 20, 360, 300));
	Status(EnumerateChildViewports(root.handle), selected, ChildViewportStatus::Missing, "different control ID took over");
	const Window replacement(Child(instance, pane.handle, Canvas, 101, 30, 40, 300, 290));
	SetWindowTextW(replacement.handle, L"The caption and HWND may change");
	BoundsEqual(ResolveChildViewport(root.handle, selected).bounds, ExpectedPhysicalClient(replacement.handle),
		"recreated window with exact unique path failed to resolve");
	Require(ResolveChildViewport(root.handle, selected).window == replacement.handle, "input still referred to the old child");
	Passed("destroy-change-and-exact-recreation");

	const Window duplicate(Child(instance, pane.handle, Canvas, 101, 80, 50, 420, 350));
	Status(EnumerateChildViewports(root.handle), selected, ChildViewportStatus::Ambiguous, "visible duplicates were ranked");
	ShowWindow(duplicate.handle, SW_HIDE);
	BoundsEqual(ResolveChildViewport(root.handle, selected).bounds, ExpectedPhysicalClient(replacement.handle),
		"hidden duplicate prevented unique resolution");
	const Window owned(CreateWindowExW(noActivate, Canvas, L"Owned dialog surrogate", WS_POPUP | WS_VISIBLE,
		-15500, -15500, 200, 180, root.handle, nullptr, instance, nullptr));
	EnableWindow(root.handle, FALSE);
	BoundsEqual(ResolveChildViewport(root.handle, selected).bounds, ExpectedPhysicalClient(replacement.handle),
		"owned top-level window or disabled owner changed child identity");
	EnableWindow(root.handle, TRUE);
	ShowWindow(root.handle, SW_HIDE);
	Status(EnumerateChildViewports(root.handle), selected, ChildViewportStatus::RootUnavailable, "hidden parent accepted");
	Passed("hidden-ambiguity-and-owned-window-boundary");
}

struct WindowEvent {
	DWORD event = 0;
	HWND window = nullptr;
	DWORD queuedMs = 0;
	bool stillExists = false;
};

class EventProbe {
public:
	EventProbe() {
		_active = this;
		_hook = SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_LOCATIONCHANGE, nullptr,
			Record, GetCurrentProcessId(), 0, WINEVENT_OUTOFCONTEXT);
		Require(_hook != nullptr, "creating process-scoped WinEvent hook failed");
	}
	~EventProbe() {
		UnhookWinEvent(_hook);
		_active = nullptr;
	}
	EventProbe(const EventProbe&) = delete;
	EventProbe& operator=(const EventProbe&) = delete;

	static void Pump() {
		const auto deadline = ChildViewportMonitor::Clock::now() + std::chrono::milliseconds(80);
		do {
			MsgWaitForMultipleObjects(0, nullptr, FALSE, 10, QS_ALLINPUT);
			MSG message{};
			while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
				DispatchMessageW(&message);
			}
		} while (ChildViewportMonitor::Clock::now() < deadline);
	}

	size_t Count() const noexcept { return _count; }
	const WindowEvent* Find(DWORD event, HWND target, size_t from) const noexcept {
		for (size_t index = from; index < _count; ++index) {
			if (_events[index].event == event && _events[index].window == target) {
				return &_events[index];
			}
		}
		return nullptr;
	}

private:
	static void CALLBACK Record(HWINEVENTHOOK, DWORD event, HWND window, LONG object, LONG child,
		DWORD, DWORD queuedAt) noexcept {
		if (!_active || object != OBJID_WINDOW || child != CHILDID_SELF || _active->_count == _active->_events.size()) {
			return;
		}
		_active->_events[_active->_count++] = { event, window, GetTickCount() - queuedAt, IsWindow(window) != FALSE };
	}

	static inline thread_local EventProbe* _active = nullptr;
	HWINEVENTHOOK _hook = nullptr;
	std::array<WindowEvent, 256> _events{};
	size_t _count = 0;
};

void MonitorCases() {
	using State = ChildViewportMonitorState;
	using namespace std::chrono_literals;
	{
		const auto key = Select({ { L"Physical Projection", 101 } });
		ChildViewportMonitor projection(key);
		const auto referenceTime = ChildViewportMonitor::Clock::now();
		const RECT original{ -200, 100, 600, 700 };
		const RECT originalChild{ 0, 160, 400, 580 };
		const RECT movedAndResized{ -500, 200, 700, 1000 };
		const RECT expectedProjection{ -200, 280, 400, 840 };
		const auto live = projection.Observe(referenceTime, { original, { { key, originalChild, 192 } } }, false);
		BoundsEqual(live.physicalBounds, originalChild, "live crop lost its exact physical edges");
		const auto moved = projection.Observe(referenceTime + 100ms, { movedAndResized, {} }, true);
		Require(moved.state == State::Holding, "invalid sample did not hold last crop in the modal");
		BoundsEqual(moved.physicalBounds, expectedProjection, "held crop was not reprojected onto current root");
		const auto tiny = projection.Observe(referenceTime + 200ms, { RECT{ 0, 0, 20, 20 }, {} }, true);
		Require(tiny.state == State::Holding && !tiny.physicalBounds, "held crop reported unusable physical bounds");
		Passed("physical-projection-during-root-resize");
	}

	Require(SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2),
		"setting passive monitor probe DPI failed");
	const HINSTANCE instance = GetModuleHandleW(nullptr);
	constexpr wchar_t Host[] = L"VN Viewport Monitor Test Host";
	constexpr wchar_t Canvas[] = L"VN Viewport Monitor Test Canvas";
	Register(instance, Host);
	Register(instance, Canvas);
	const auto previousHosting = SetThreadDpiHostingBehavior(DPI_HOSTING_BEHAVIOR_MIXED);
	Require(previousHosting != DPI_HOSTING_BEHAVIOR_INVALID, "setting mixed hosting mode failed");
	const DWORD passive = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
	const Window root(CreateWindowExW(passive, Host, L"", WS_POPUP, -16000, -16000, 900, 700,
		nullptr, nullptr, instance, nullptr));
	SetThreadDpiHostingBehavior(previousHosting);
	Require(GetWindowDpiHostingBehavior(root.handle) == DPI_HOSTING_BEHAVIOR_MIXED, "root is missing mixed hosting mode");
	ShowWindow(root.handle, SW_SHOWNOACTIVATE);
	const EventProbe events;
	Window child(Child(instance, root.handle, Canvas, 101, 40, 70, 280, 220));
	const auto selector = Select({ { Canvas, 101 } });
	ChildViewportMonitor monitor(selector);
	const auto start = ChildViewportMonitor::Clock::now();
	const auto firstWindows = EnumerateChildViewports(root.handle);
	Require(firstWindows.rootClient.has_value(), "root is missing its client");
	const auto initial = monitor.Observe(start, firstWindows, false);
	Require(initial.state == State::Live && initial.bounds && initial.dpi, "monitor did not record live viewport");
	EventProbe::Pump();

	const size_t resizeStart = events.Count();
	Require(SetWindowPos(child.handle, nullptr, 83, 71, 325, 247, SWP_NOACTIVATE | SWP_NOZORDER),
		"child-only resize failed");
	const auto resizedWindows = EnumerateChildViewports(root.handle);
	BoundsEqual(resizedWindows.rootClient, *firstWindows.rootClient, "root moved during child-only resize");
	const auto resizeAt = start + ChildViewportMonitor::PollInterval;
	const auto resized = monitor.Observe(resizeAt, resizedWindows, false);
	Require(resized.state == State::Live && resized.bounds != initial.bounds && resized.dpi == initial.dpi,
		"poll missed changed child geometry under unchanged root");
	const bool resizeHookBeforePump = events.Find(EVENT_OBJECT_LOCATIONCHANGE, child.handle, resizeStart) != nullptr;
	EventProbe::Pump();
	const auto* resizeEvent = events.Find(EVENT_OBJECT_LOCATIONCHANGE, child.handle, resizeStart);
	std::printf("{\"case\":\"child-only-resize\",\"root_unchanged\":true,\"poll_changed\":true,"
		"\"location_before_pump\":%s,\"location_after_pump\":%s,\"queued_ms\":%lu}\n",
		resizeHookBeforePump ? "true" : "false", resizeEvent ? "true" : "false", resizeEvent ? resizeEvent->queuedMs : 0);

	const auto hiddenAt = resizeAt + ChildViewportMonitor::PollInterval;
	{
		const Window dialog(CreateWindowExW(passive, Host, L"Owned modal", WS_POPUP | WS_VISIBLE,
			-15500, -15500, 200, 180, root.handle, nullptr, instance, nullptr));
		EnableWindow(root.handle, FALSE);
		ShowWindow(child.handle, SW_HIDE);
		Require(GetWindow(dialog.handle, GW_OWNER) == root.handle && !IsWindowEnabled(root.handle),
			"owned modal fixture association failed");
		const bool modal = HasOwnedViewportModal(root.handle);
		Require(modal, "monitor did not identify the disabled root's owned popup");
		const auto hidden = EnumerateChildViewports(root.handle);
		const auto held = monitor.Observe(hiddenAt, hidden, modal);
		const auto stillHeld = monitor.Observe(hiddenAt + 2s, hidden, modal);
		Require(held.state == State::Holding && stillHeld.state == State::Holding &&
			held.bounds == resized.bounds && stillHeld.bounds == resized.bounds, "owned modal lost the last valid crop");
		BoundsEqual(held.physicalBounds, *resized.physicalBounds, "holding an unchanged root moved physical edges");
		EnableWindow(root.handle, TRUE);
	}
	const auto absentAt = hiddenAt + 2s + ChildViewportMonitor::PollInterval;
	Require(monitor.Observe(absentAt, EnumerateChildViewports(root.handle), false).state == State::Holding,
		"first post-modal sample published a fallback");
	Require(monitor.Observe(absentAt + ChildViewportMonitor::SettleDelay - 1ms,
		EnumerateChildViewports(root.handle), false).state == State::Holding, "settle grace ended too soon");
	const auto fallback = monitor.Observe(absentAt + ChildViewportMonitor::SettleDelay,
		EnumerateChildViewports(root.handle), false);
	Require(fallback.state == State::Fallback && !fallback.bounds && fallback.reason == ChildViewportStatus::Missing,
		"durable child disappearance did not trigger explicit fallback");
	ShowWindow(child.handle, SW_SHOWNA);
	const auto restoredAt = absentAt + ChildViewportMonitor::SettleDelay + ChildViewportMonitor::PollInterval;
	const auto restored = monitor.Observe(restoredAt, EnumerateChildViewports(root.handle), false);
	Require(restored.state == State::Live && restored.bounds == resized.bounds, "returning child failed to restore crop");
	Passed("modal-held-for-two-seconds-with-post-modal-grace");

	EventProbe::Pump();
	const HWND destroyed = child.handle;
	const size_t replacementStart = events.Count();
	Require(DestroyWindow(destroyed), "destroying original mixed-DPI viewport failed");
	child.handle = nullptr;
	const auto replaceAt = restoredAt + ChildViewportMonitor::PollInterval;
	const auto gap = monitor.Observe(replaceAt, EnumerateChildViewports(root.handle), false);
	Require(gap.state == State::Holding && gap.bounds == restored.bounds, "one missing sample published a fallback");

	const auto previousDpi = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_UNAWARE);
	Require(previousDpi != nullptr, "setting legacy child awareness failed");
	const Window replacement(Child(instance, root.handle, Canvas, 101, 83, 71, 325, 247));
	SetThreadDpiAwarenessContext(previousDpi);
	const auto replacementWindows = EnumerateChildViewports(root.handle);
	BoundsEqual(replacementWindows.rootClient, *firstWindows.rootClient, "owner changed during mixed child creation");
	const auto replaced = monitor.Observe(replaceAt + ChildViewportMonitor::PollInterval, replacementWindows, false);
	Require(replaced.state == State::Live && replaced.dpi == 96 &&
		AreDpiAwarenessContextsEqual(GetWindowDpiAwarenessContext(replacement.handle), DPI_AWARENESS_CONTEXT_UNAWARE),
		"monitor did not report the newer legacy DPI viewport");
	const bool destroyBeforePump = events.Find(EVENT_OBJECT_DESTROY, destroyed, replacementStart) != nullptr;
	EventProbe::Pump();
	const auto* destroyEvent = events.Find(EVENT_OBJECT_DESTROY, destroyed, replacementStart);
	const auto* createEvent = events.Find(EVENT_OBJECT_CREATE, replacement.handle, replacementStart);
	std::printf("{\"case\":\"destroy-recreate-mixed-dpi\",\"root_unchanged\":true,"
		"\"dpi_before\":%u,\"dpi_after\":%u,\"bounds_changed\":%s,\"destroy_before_pump\":%s,"
		"\"destroy_after_pump\":%s,\"destroyed_handle_valid_when_callback_ran\":%s,\"create_after_pump\":%s,"
		"\"destroy_queued_ms\":%lu}\n", restored.dpi, replaced.dpi, restored.bounds != replaced.bounds ? "true" : "false",
		destroyBeforePump ? "true" : "false", destroyEvent ? "true" : "false",
		destroyEvent && destroyEvent->stillExists ? "true" : "false", createEvent ? "true" : "false",
		destroyEvent ? destroyEvent->queuedMs : 0);
	ShowWindow(root.handle, SW_HIDE);
	const auto paused = monitor.Observe(replaceAt + 2 * ChildViewportMonitor::PollInterval,
		EnumerateChildViewports(root.handle), false);
	Require(paused.state == State::Paused && paused.bounds == replaced.bounds && !paused.physicalBounds,
		"unavailable root lost the explicit pause state");
	Passed("pause-preserves-last-confirmed-crop");
}

}

int main(int argc, char** argv) {
	const std::string_view mode = argc == 2 ? argv[1] : "";
	if (argc > 2 || (!mode.empty() && mode != "--legacy-dpi" && mode != "--monitor")) {
		std::fputs("Usage: ChildViewportTests.exe [--legacy-dpi | --monitor]\n", stderr);
		return 2;
	}
	try {
		if (mode == "--monitor") {
			MonitorCases();
			Passed("monitor");
		} else {
			PureCases();
			LiveCases(mode == "--legacy-dpi");
			std::printf("{\"case\":\"all\",\"status\":\"pass\",\"dpi_mode\":\"%s\"}\n",
				mode == "--legacy-dpi" ? "unaware" : "per-monitor-v2");
		}
		return 0;
	} catch (const std::exception& error) {
		std::fprintf(stderr, "FAIL: %s\n", error.what());
		return 1;
	}
}
