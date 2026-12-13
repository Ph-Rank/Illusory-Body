// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "VnProjectedInput.h"
#include "VnPointerImage.h"
#include "VnGameCursor.h"
#include "VnPointerRelay.h"
#include "VnInputCore.h"
#include "VnContactPath.h"
#include "VnGestureQueue.h"
#include "VnRelayIntent.h"
#include "VnRelaySession.h"
#include "VnReleaseProgress.h"
#include "VnPointerHandoff.h"
#include "VnPressHits.h"
#include "Win32Helper.h"
#include "Logger.h"
#include "ScalingWindow.h"
#include "StreamingInput.h"
#include <chrono>
#include <deque>
#include <initializer_list>
#include <winrt/Windows.UI.Input.Preview.Injection.h>

namespace Magpie {
namespace {
using namespace winrt::Windows::UI::Input::Preview::Injection;
using InputCore::HandoffDecision;
using Mouse = InjectedInputMouseOptions;
constexpr wchar_t SurfaceClass[] = L"VN_Upscaler_PointerSurface";
constexpr size_t MaxPending = 16;
constexpr ULONGLONG PositionTimeout = 100;
constexpr ULONGLONG RelayDeliveryTimeout = 35;
constexpr ULONGLONG PressHitLifetime = 2 * VnPointerRelay::MaxPressAge;
constexpr ULONGLONG LocalCursorQuietTime = 64;
constexpr ULONGLONG GameCursorQuietTime = 24;
constexpr DWORD SoftwareHoverGap = 150;
constexpr DWORD SoftwareTapDuration = 250;
constexpr auto PhysicalWheelQuiet = std::chrono::milliseconds(86);
constexpr auto FirstPhysicalWheelQuiet = std::chrono::milliseconds(42);
constexpr auto FirstPhysicalWheelWaitLimit = std::chrono::milliseconds(100);
constexpr auto InjectedWheelQuiet = std::chrono::milliseconds(48);
constexpr auto InjectedWheelWaitLimit = std::chrono::milliseconds(240);
constexpr auto PhysicalWheelWaitLimit = std::chrono::milliseconds(420);
constexpr auto PhysicalWheelTargetHold = std::chrono::milliseconds(20);
constexpr uint32_t FirstMouseSample = 16384;
constexpr uint32_t SecondMouseSample = 24576;
constexpr wchar_t RelayReadyProperty[] = L"VN.RemotePointerRelay";
using InputCore::InteractionCanceled;
struct Button {
	Mouse down, up;
	uint32_t data = 0;
};
Button NativeButton(const InputCore::TrackableButton& button) noexcept {
	static_assert(DWORD(Mouse::LeftDown) == MOUSEEVENTF_LEFTDOWN && DWORD(Mouse::LeftUp) == MOUSEEVENTF_LEFTUP);
	static_assert(DWORD(Mouse::RightDown) == MOUSEEVENTF_RIGHTDOWN && DWORD(Mouse::RightUp) == MOUSEEVENTF_RIGHTUP);
	static_assert(DWORD(Mouse::MiddleDown) == MOUSEEVENTF_MIDDLEDOWN && DWORD(Mouse::MiddleUp) == MOUSEEVENTF_MIDDLEUP);
	static_assert(DWORD(Mouse::XDown) == MOUSEEVENTF_XDOWN && DWORD(Mouse::XUp) == MOUSEEVENTF_XUP);
	return { Mouse(button.press), Mouse(button.release), button.data };
}
UINT ButtonMessage(Mouse action) noexcept {
	switch (action) {
	case Mouse::LeftDown: return WM_LBUTTONDOWN;
	case Mouse::LeftUp: return WM_LBUTTONUP;
	case Mouse::RightDown: return WM_RBUTTONDOWN;
	case Mouse::RightUp: return WM_RBUTTONUP;
	case Mouse::MiddleDown: return WM_MBUTTONDOWN;
	case Mouse::MiddleUp: return WM_MBUTTONUP;
	case Mouse::XDown: return WM_XBUTTONDOWN;
	case Mouse::XUp: return WM_XBUTTONUP;
	default: return 0;
	}
}
std::optional<Button> ChangedButton(POINTER_BUTTON_CHANGE_TYPE change) noexcept {
	switch (change) {
	case POINTER_CHANGE_FIRSTBUTTON_DOWN: case POINTER_CHANGE_FIRSTBUTTON_UP: return Button{Mouse::LeftDown, Mouse::LeftUp};
	case POINTER_CHANGE_SECONDBUTTON_DOWN: case POINTER_CHANGE_SECONDBUTTON_UP: return Button{Mouse::RightDown, Mouse::RightUp};
	case POINTER_CHANGE_THIRDBUTTON_DOWN: case POINTER_CHANGE_THIRDBUTTON_UP: return Button{Mouse::MiddleDown, Mouse::MiddleUp};
	case POINTER_CHANGE_FOURTHBUTTON_DOWN: case POINTER_CHANGE_FOURTHBUTTON_UP: return Button{Mouse::XDown, Mouse::XUp, XBUTTON1};
	case POINTER_CHANGE_FIFTHBUTTON_DOWN: case POINTER_CHANGE_FIFTHBUTTON_UP: return Button{Mouse::XDown, Mouse::XUp, XBUTTON2};
	default: return std::nullopt;
	}
}
bool IsDown(POINTER_BUTTON_CHANGE_TYPE change) noexcept {
	return change == POINTER_CHANGE_FIRSTBUTTON_DOWN || change == POINTER_CHANGE_SECONDBUTTON_DOWN ||
		change == POINTER_CHANGE_THIRDBUTTON_DOWN || change == POINTER_CHANGE_FOURTHBUTTON_DOWN || change == POINTER_CHANGE_FIFTHBUTTON_DOWN;
}
bool SamePoint(POINT a, POINT b) noexcept { return a.x == b.x && a.y == b.y; }
bool MouseButtonHeld() noexcept {
	constexpr int buttons[] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2};
	return std::any_of(std::begin(buttons), std::end(buttons), [](int key) { return GetAsyncKeyState(key) < 0; });
}
InjectedInputMouseInfo MouseAtCursor(Mouse action, uint32_t data = 0) {
	InjectedInputMouseInfo item;
	item.MouseOptions(action);
	item.MouseData(data);
	return item;
}
struct SdlMouseSample {
	POINT target, adjacent;
	ULONGLONG pollAfter, deadline;
	bool returningToTarget = false;
};
struct Gesture {
	RECT source{}, picture{};
	HWND viewport{};
	HWND initialControl{};
	Button button{};
	InputCore::ContactPath points;
	POINT release{};
	Mouse wheel = Mouse::None;
	int wheelDelta = 0;
	bool hover = false;
	bool drawPointerForTap = true;
	DWORD pressedAt = 0, contactTime = 0;
	std::chrono::steady_clock::time_point queuedWheelAt{}, wheelSuppressionStarted{}, wheelPositionDeadline{};
	bool hardwareWheel = false, wheelAwaitedDevice = false, wheelCursorRenewed = false;
	bool nativePositionRetried = false, sdlSampleAttempted = false;
	std::optional<SdlMouseSample> sdlMouseSample;
};

// Stay within the first half of the pixel so both truncation and nearest-pixel
// conversion produce the requested position on the virtual desktop.
InjectedInputMouseInfo Packet(POINT p, Mouse action, uint32_t data = 0, uint32_t pixelFraction = FirstMouseSample) {
	const auto axis = [pixelFraction](LONG pos, int origin, int extent) {
		return int32_t(std::clamp<int64_t>(((int64_t(pos)-origin)*65536 + pixelFraction) / extent, 0, 65535));
	};
	const int width = GetSystemMetrics(SM_CXVIRTUALSCREEN), height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
	if (width <= 0 || height <= 0) throw winrt::hresult_error(E_UNEXPECTED);
	InjectedInputMouseInfo item;
	item.MouseOptions(Mouse::Move | Mouse::VirtualDesk | Mouse::Absolute | Mouse::MoveNoCoalesce | action);
	item.DeltaX(axis(p.x, GetSystemMetrics(SM_XVIRTUALSCREEN), width));
	item.DeltaY(axis(p.y, GetSystemMetrics(SM_YVIRTUALSCREEN), height));
	item.MouseData(data);
	return item;
}
}

struct VnProjectedInput::Session : std::enable_shared_from_this<Session> {
	HWND window{}, source{};
	DWORD pid{}, thread{};
	InputInjector injector{nullptr};
	std::unique_ptr<VnPointerRelay> relay;
	InputCore::ReportInbox relayedInput;
	bool newRelayInput = false;
	std::optional<VnPointerRelay::DeliveryRequest> relayDelivery;
	ULONGLONG relayPressReady = 0;
	std::optional<VnPointerRelay::PointerReturn> relayPointerReturn;
	InputCore::PointerHandoff handoff;
	struct LocalCursorRestore {
		InputCore::CursorAnchor anchor;
		ULONGLONG readyAt;
	};
	std::optional<LocalCursorRestore> pendingLocalCursor;
	std::optional<POINT> localCursorAnchor;
	DWORD relayPhysical = 0, relayLayout = 0, relayOverflow = 0;
	ULONGLONG relayFinishDue = 0, gameCursorReadAt = 0;
	struct GameCursorHover {
		enum class Goal { VerifyMotion, ReadShape };
		InputCore::CursorStamp stamp;
		ULONGLONG readyAt;
		Goal goal = Goal::VerifyMotion;
	};
	std::optional<GameCursorHover> gameCursorHover;
	InputCore::CursorWatch cursorWatch;
	// Meaningful only for the current native move while awaiting its
	// stationary sample, or until the next edge revokes that sample.
	HWND deliveredHoverHit{};
	bool relayAdvertised = false;
	InputCore::RelaySession pointerSession;
	InputCore::ReleaseProgress releaseProgress;
	wil::unique_hwnd guard;
	struct GuardRegion {
		RECT picture;
		POINT point;
		HWND toolbar;
		LONG padding;
		bool split, cutout;
		InputCore::PressHits::Shape extraPixels;
	};
	std::optional<GuardRegion> guardRegion;
	InputCore::PressHits localPressHits;
	std::optional<Gesture> tracking;
	std::optional<Gesture> hover;
	std::optional<POINT> deliveredHover;
	HWND hoverViewport{};
	using Gestures = InputCore::GestureQueue<Gesture, MaxPending>;
	Gestures pending;
	wil::unique_handle inputTimer;
	bool kernelTimerArmed = false;
	UINT32 pointerId = 0;
	size_t next = 0;
	bool opened = false, returning = false;
	bool gamePointerLocked = false;
	DWORD pictureInputFlags = 0;
	std::optional<Button> nativeButton;
	bool releasingNativeButton = false;
	bool canceling = false, detached = false;
	uint64_t cancellation = 0;
	UINT positionSamples = 0;
	bool sdlMouse = false;
	bool sdl2OrLater = false;
	bool moonlightReceiver = false;
	bool nativeCursorFeedback = false;
	bool sawClickCapture = false;
	ULONGLONG sdlDownAt = 0, sdlUpAt = 0;
	ULONGLONG buttonReleaseDue = 0;
	std::chrono::steady_clock::time_point wheelDispatchDue{}, lastWheelArrival{}, lastHardwareWheelArrival{};
	struct WheelTarget {
		POINT point;
		std::chrono::steady_clock::time_point coverAt;
	};
	std::optional<WheelTarget> wheelTargetToCover;
	struct WheelReceipt {
		LPARAM location;
		Mouse axis;
		int delta;
		INPUT_MESSAGE_ORIGIN_ID origin;
		bool legacy;
	};
	DWORD wheelReceiptTick = 0;
	std::deque<WheelReceipt> wheelReceipts;
	bool exiting = false, exitAcknowledged = false, restoring = false, timerArmed = false;
	bool secondLeaveSample = false;
	bool attemptedReceiverLeave = false, awaitingReceiverLeave = false;
	ULONGLONG initialHoverUntil = 0;
	ULONGLONG hoverDue = 0, localTakeoverUntil = 0;
	bool advancing = false;
	bool wakePosted = false;
	ULONGLONG exitStarted = 0;
	POINT lastNative{}, lastVisual{};
	HWND outsideWindow{};
	DWORD outsideThread{};
	std::chrono::steady_clock::time_point outsideMoved;
	InputCore::GameCursor gameCursor;
	wil::unique_any<HCURSOR, decltype(&DestroyCursor), DestroyCursor> transparentCursor;
	VnPointerImage displayedPointer;
	struct LocalCursorRecovery {
		VnPointerRelay::PointerReturn request;
		bool submitted = false;
	};
	std::optional<LocalCursorRecovery> localCursorRecovery;
	struct UnroutedLocalMotion { POINT native, actual; DWORD hardwareSequence; };
	std::optional<UnroutedLocalMotion> unroutedLocalMotion;
	bool touchAvailable = false, touchInRange = false, parkedTouch = false;
	bool rawMouse = false;
	std::optional<POINT> relativeAt;
	std::optional<POINT> absoluteAt;
	struct UnmarkedMove { POINT physical; std::chrono::steady_clock::time_point until; };
	std::optional<UnmarkedMove> unmarkedMove;
	std::optional<MOUSEMOVEPOINT> previousMouseSample;
	struct NativeTap { POINT game, display; MOUSEMOVEPOINT sample; DWORD started; };
	std::optional<NativeTap> nativeTap;
	struct ReturningStroke { POINT physical; std::optional<MOUSEMOVEPOINT> sample; DWORD time; };
	std::optional<ReturningStroke> returningStroke;
	bool hoverTransfer = false;
	ULONGLONG returnStarted = 0, positionStarted = 0, suppressionStarted = 0;
	struct TouchPosition {
		POINT point;
		ULONGLONG since;
		bool retried = false;
		unsigned guardedMouseRetries = 0;
		struct OutsideEntry {
			POINT point;
			HWND window;
			DWORD thread, hardwareSequence, physicalSequence, layout;
			bool localMouse;
		};
		std::optional<OutsideEntry> outsideEntry;
	};
	std::optional<TouchPosition> touchPosition;
	ULONGLONG cursorHandoffStarted = 0;
	bool usedMouseFallback = false;
	bool hasDisplayPointer = false;
	bool touchCursorHidden = false;
	bool keepSoftwareCursorAtGame = false;
	bool nativeHoverParked = false;
	bool restoringSoftwareMouse = false;
	struct SoftwareHover {
		POINT point;
		DWORD time;
		bool continuous;
	};
	std::optional<SoftwareHover> softwareHover;
	bool awaitingSystemPointer = false;
	std::optional<POINT> issuedReturn;
	std::optional<MOUSEMOVEPOINT> beforeReturn;
	POINT touchPoint{};
	using TouchFlags = InjectedInputPointerOptions;

	~Session() {
		if (relayAdvertised) RemovePropW(window, RelayReadyProperty);
		guard.reset();
		if (touchAvailable) {
			try { injector.UninitializeTouchInjection(); }
			catch (const winrt::hresult_error&) {}
		}
	}

	void CheckCancellation(uint64_t before) const {
		if (before != cancellation) throw InteractionCanceled{};
	}

	void MarkMouseEchoes(std::initializer_list<InjectedInputMouseInfo> packets) {
		if (relay && relay->Ready()) {
			constexpr std::pair<Mouse, UINT> actions[] = {
				{Mouse::Move, WM_MOUSEMOVE}, {Mouse::LeftDown, WM_LBUTTONDOWN}, {Mouse::LeftUp, WM_LBUTTONUP},
				{Mouse::RightDown, WM_RBUTTONDOWN}, {Mouse::RightUp, WM_RBUTTONUP},
				{Mouse::MiddleDown, WM_MBUTTONDOWN}, {Mouse::MiddleUp, WM_MBUTTONUP},
				{Mouse::XDown, WM_XBUTTONDOWN}, {Mouse::XUp, WM_XBUTTONUP},
				{Mouse::Wheel, WM_MOUSEWHEEL}, {Mouse::HWheel, WM_MOUSEHWHEEL}
			};
			POINT at{};
			if (!GetPhysicalCursorPos(&at)) return;
			for (const auto& packet : packets) {
				const auto flags = packet.MouseOptions();
				if ((flags & Mouse::Move) != Mouse::None) {
					if ((flags & Mouse::Absolute) != Mouse::None) {
						const bool desktop = (flags & Mouse::VirtualDesk) != Mouse::None;
						const auto x = desktop ? GetSystemMetrics(SM_XVIRTUALSCREEN) : 0;
						const auto y = desktop ? GetSystemMetrics(SM_YVIRTUALSCREEN) : 0;
						const auto w = GetSystemMetrics(desktop ? SM_CXVIRTUALSCREEN : SM_CXSCREEN);
						const auto h = GetSystemMetrics(desktop ? SM_CYVIRTUALSCREEN : SM_CYSCREEN);
						at = {x + LONG(int64_t(packet.DeltaX()) * w / 65536), y + LONG(int64_t(packet.DeltaY()) * h / 65536)};
					} else {
						at.x += packet.DeltaX();
						at.y += packet.DeltaY();
					}
				}
				for (auto [bit, message] : actions) {
					if ((flags & bit) == Mouse::None) continue;
					const bool hasData = bit == Mouse::Wheel || bit == Mouse::HWheel || bit == Mouse::XDown || bit == Mouse::XUp;
					relay->ExpectInjected(message, at, hasData ? LOWORD(packet.MouseData()) : 0);
				}
			}
		}
	}

	void InjectMouse(std::initializer_list<InjectedInputMouseInfo> packets) {
		// The scaling thread is an STA. The Windows broker can dispatch window
		// messages before returning, including cancellation for this gesture.
		const auto before = cancellation;
		MarkMouseEchoes(packets);
		injector.InjectMouseInput(packets);
		CheckCancellation(before);
	}

	static int MouseHistory(POINT at, MOUSEMOVEPOINT* points, int count) noexcept {
		MOUSEMOVEPOINT query{at.x & 0xffff,at.y & 0xffff,0,0};
		return GetMouseMovePointsEx(sizeof(query),&query,points,count,GMMP_USE_DISPLAY_POINTS);
	}
	static POINT DesktopPoint(const MOUSEMOVEPOINT& sample) noexcept {
		// Mouse history encodes negative virtual-desktop positions as unsigned words.
		const auto axis=[](int value,int first,int extent) -> LONG {
			return value>=32768 && first<0 && value>=first+extent ? value-65536 : value;
		};
		return {axis(sample.x,GetSystemMetrics(SM_XVIRTUALSCREEN),GetSystemMetrics(SM_CXVIRTUALSCREEN)),
			axis(sample.y,GetSystemMetrics(SM_YVIRTUALSCREEN),GetSystemMetrics(SM_CYVIRTUALSCREEN))};
	}
	template<typename Visit>
	static void VisitMouseHistory(POINT at, MOUSEMOVEPOINT& previous, Visit visit) noexcept {
		std::array<MOUSEMOVEPOINT,32> history{};
		const int count=MouseHistory(at,history.data(),int(history.size()));
		if (count<=0) return;
		const auto same=[&](const MOUSEMOVEPOINT& p) {
			return p.time==previous.time && p.x==previous.x && p.y==previous.y && p.dwExtraInfo==previous.dwExtraInfo;
		};
		const auto end=history.begin()+count;
		auto match=std::find_if(history.begin(),end,same);
		previous=history[0];
		if (match==end) return;
		while (match!=history.begin()) {
			const auto& sample=*--match;
			// Repositioning and tablet promotion are generated as part of input
			// delivery. Neither belongs to the player's physical mouse stroke.
			if ((sample.dwExtraInfo & 0xffffff00u)!=0xff515700u && !VnPointerRelay::IsPointerReturn(sample.dwExtraInfo))
				visit(DesktopPoint(sample),sample.time);
		}
	}
	std::optional<POINT> NewDisplayInput(POINT at, POINT armed) const noexcept {
		if (!previousMouseSample) return std::nullopt;
		auto stamp=*previousMouseSample;
		std::optional<POINT> latest;
		VisitMouseHistory(at,stamp,[&](POINT p,DWORD time) {
			if (LONG(time-DWORD(suppressionStarted)) >= 0 && !SamePoint(p,armed) &&
				ScalingWindow::Get().InputProjection().Contains(p)) latest=p;
		});
		return latest;
	}
	void ObserveDisplayMovement() noexcept {
		// Input can arrive while Windows is positioning the hover. Looking only at
		// GetCursorPos would lose a real user's move if the tablet packet ran next.
		if (!previousMouseSample || !hoverTransfer || !touchInRange || restoring) return;
		POINT now{};
		if (!GetCursorPos(&now)) return;
		const auto& picture=ScalingWindow::Get().InputProjection().picture;
		VisitMouseHistory(now,*previousMouseSample,[&](POINT physical,DWORD time) {
			if (LONG(time-DWORD(suppressionStarted)) < 0 || !PtInRect(&picture,physical) ||
				SamePoint(physical,lastNative) || SamePoint(physical,lastVisual)) return;
			const LONG nearDisplay=std::max(std::abs(physical.x-lastVisual.x),std::abs(physical.y-lastVisual.y));
			const LONG nearGame=std::max(std::abs(physical.x-lastNative.x),std::abs(physical.y-lastNative.y));
			if (nearDisplay<nearGame) {
				lastVisual=physical;
				if (hasDisplayPointer) displayedPointer.Move(physical);
			}
		});
	}
	bool ContinueReturningStroke(POINT p,DWORD time) noexcept {
		if (!returningStroke || !issuedReturn || LONG(time-returningStroke->time)<0 || SamePoint(p,*issuedReturn) ||
			SamePoint(p,lastNative) || SamePoint(p,lastVisual)) return false;
		const LONG dx=p.x-returningStroke->physical.x, dy=p.y-returningStroke->physical.y;
		const LONG fromNative=std::max(std::abs(dx),std::abs(dy));
		const LONG fromDisplay=std::max(std::abs(p.x-lastVisual.x),std::abs(p.y-lastVisual.y));
		if (!fromNative || fromNative>=fromDisplay || fromNative>32) return false;
		const POINT nextDisplay{lastVisual.x+dx,lastVisual.y+dy};
		if (!ScalingWindow::Get().InputProjection().Contains(nextDisplay)) return false;
		returningStroke->physical=p;
		returningStroke->time=time;
		lastVisual=nextDisplay;
		unmarkedMove.reset();
		if (hasDisplayPointer) displayedPointer.Move(lastVisual);
		return true;
	}
	void ObserveReturningStroke() noexcept {
		if (!restoring || !returningStroke || !returningStroke->sample || !issuedReturn) return;
		POINT live{};
		if (!GetCursorPos(&live)) return;
		VisitMouseHistory(live,*returningStroke->sample,[&](POINT p,DWORD time){ContinueReturningStroke(p,time);});
	}

	void TouchHover(POINT at, TouchFlags flags) {
		InjectedInputTouchInfo item;
		item.PointerInfo({1,flags,{at.x,at.y},0,0});
		const auto before = cancellation;
		touchPoint = at;
		if (pointerSession.IsLocal() && relay) relay->RecordLocalCursorPlacement(at);
		injector.InjectTouchInput({item});
		CheckCancellation(before);
	}
	void EndTouchHover() noexcept {
		const bool wasInRange = std::exchange(touchInRange, false);
		parkedTouch = false;
		touchPosition.reset();
		if (!wasInRange) return;
		try { TouchHover(touchPoint,TouchFlags::Update); }
		catch (const winrt::hresult_error&) {}
		catch (const InteractionCanceled&) {}
	}
	void RetireTouchDevice() noexcept {
		if (!std::exchange(touchInRange, false)) return;
		parkedTouch = false;
		touchPosition.reset();
		// An out-of-range packet promotes one last move for a legacy window.
		// Disconnect the idle tablet when that move would reclaim the pointer.
		try {
			injector.UninitializeTouchInjection();
			touchAvailable = false;
			if (!detached) {
				injector.InitializeTouchInjection(InjectedInputVisualizationMode::None);
				touchAvailable = true;
			}
		} catch (const winrt::hresult_error&) {}
	}
	bool RememberOutsidePoint(POINT at, HWND hit) noexcept {
		if (!hit || ScalingWindow::Get().InputProjection().Contains(at)) return false;
		const DWORD threadAtPoint = GetWindowThreadProcessId(hit, nullptr);
		if (!threadAtPoint) return false;
		if (!SamePoint(at,lastVisual) || hit != outsideWindow || threadAtPoint != outsideThread)
			outsideMoved = std::chrono::steady_clock::now();
		lastVisual = at;
		outsideWindow = hit;
		outsideThread = threadAtPoint;
		hover.reset();
		return true;
	}
	bool IsKnownOutsidePoint(POINT at) const noexcept {
		return outsideWindow && outsideThread && SamePoint(at,lastVisual) && WindowFromPoint(at) == outsideWindow &&
			GetWindowThreadProcessId(outsideWindow,nullptr) == outsideThread;
	}
	bool OwnsParkedLocalCursor() const noexcept {
		return pointerSession.IsLocal() && nativeHoverParked && relay && relay->Ready();
	}
	bool IsNewPicturePoint(POINT at) const noexcept {
		// The native input aperture can sit inside the picture. Its moves
		// do not become picture coordinates until the local relay maps them.
		if (!restoring && OwnsParkedLocalCursor()) return false;
		if (SamePoint(at,lastNative) || SamePoint(at,touchPoint) || (issuedReturn && SamePoint(at,*issuedReturn)) ||
			(relativeAt && SamePoint(at,*relativeAt))) return false;
		const auto& picture = ScalingWindow::Get().InputProjection().picture;
		const HWND surface = WindowFromPoint(at);
		return surface && PtInRect(&picture,at) && (surface == guard.get() || surface == window);
	}
	void ReturnPointer(POINT at) {
		POINT current{};
		MOUSEMOVEPOINT stamp{};
		const bool positionKnown = GetPhysicalCursorPos(&current) != FALSE;
		if (positionKnown) {
			if (returning && !returningStroke && !tracking && !nativeButton && IsNewPicturePoint(current)) at = lastVisual = current;
			beforeReturn = MouseHistory(current,&stamp,1)==1 ? std::optional{stamp} : std::nullopt;
		} else beforeReturn.reset();
		returnStarted = GetTickCount64();
		issuedReturn = at;
		if (outsideWindow && SamePoint(at,lastVisual) && !ScalingWindow::Get().InputProjection().Contains(at)) {
			const auto before = cancellation;
			RetireTouchDevice();
			CheckCancellation(before);
			POINT live{};
			// Only a previously observed mouse move owns this external pixel.
			// If the player moves again while the broker finishes, leave it there.
			if (!positionKnown || !GetPhysicalCursorPos(&live) || !SamePoint(live,current) || SamePoint(live,at) ||
				!Current() || !IsKnownOutsidePoint(at) || MouseButtonHeld()) return;
		} else if (touchInRange) {
			const auto before = cancellation;
			if (restoring && hoverTransfer && hasDisplayPointer && !nativeHoverParked && !keepSoftwareCursorAtGame) {
				// The local display image already owns this hover. A final promoted
				// touch message can take the cursor back to the game after the return.
				RetireTouchDevice();
			} else {
				// Let the last promoted input end over the displayed point.
				TouchHover(at,TouchFlags::Update|TouchFlags::InRange);
				EndTouchHover();
			}
			CheckCancellation(before);
		}
		if (relay && relay->Ready() && RelayAllowed() && !relayPointerReturn &&
			ScalingWindow::Get().InputProjection().Contains(at)) {
			VnPointerRelay::PointerReturn request{.target=at, .hardwareSequence=relay->HardwareSequence(),
				.layout=relay->Layout(), .deadline=GetTickCount64()+RelayDeliveryTimeout};
			if (GetPhysicalCursorPos(&request.observed) && relay->QueuePointerReturn(request)) {
				relayPointerReturn = request;
				return;
			}
		}
		InjectMouse({Packet(at,Mouse::None)});
	}
	void ObserveReturnMovement() noexcept {
		if (!restoring || !beforeReturn || returningStroke || tracking || nativeButton) return;
		POINT current{};
		if (!GetPhysicalCursorPos(&current)) return;
		VisitMouseHistory(current,*beforeReturn,[&](POINT at,DWORD time) {
			if (LONG(time-DWORD(returnStarted)) >= 0 && IsNewPicturePoint(at)) lastVisual = at;
		});
		if (IsNewPicturePoint(current)) lastVisual = current;
		if (hasDisplayPointer) displayedPointer.Move(lastVisual);
	}
	void HideDisplayPointer() noexcept {
		if (std::exchange(localCursorRecovery, std::nullopt) && relay) relay->HoldLocalCursorMask(0);
		pendingLocalCursor.reset();
		localCursorAnchor.reset();
		displayedPointer.Hide();
		hasDisplayPointer = false;
		awaitingSystemPointer = false;
	}
	void HideTouchCursor() noexcept {
		touchCursorHidden = true;
		softwareHover.reset();
		HideDisplayPointer();
		POINT at{};
		if (GetCursorPos(&at) && (WindowFromPoint(at) == window || WindowFromPoint(at) == guard.get()))
			SetCursor(nullptr);
	}
	void TouchStarted(HWND receiver) noexcept {
		INPUT_MESSAGE_SOURCE origin{};
		if (canceling || detached || (receiver != window && receiver != guard.get()) || !Current() ||
			!GetCurrentInputMessageSource(&origin) || origin.deviceType != IMDT_TOUCH) return;
		HideTouchCursor();
	}
	void ResumeMouseCursor(HWND receiver, POINT at) noexcept {
		if (!std::exchange(touchCursorHidden, false)) return;
		if (!returning && !touchInRange && WindowFromPoint(at) == receiver)
			SetCursor(gameCursor.OrArrow());
	}
	bool PrepareDisplayPointer(POINT expected, bool drawPointer) {
		CURSORINFO state{sizeof(state)};
		if (!GetCursorInfo(&state) || !SamePoint(state.ptScreenPos,expected)) return false;
		// The captured picture must not acquire an arrow when Windows has
		// hidden the cursor, or when a software tap owns its own cursor display.
		const bool visible = drawPointer && !touchCursorHidden && (state.flags & CURSOR_SHOWING) &&
			!(state.flags & CURSOR_SUPPRESSED) && state.hCursor && state.hCursor != transparentCursor.get();
		const HCURSOR shape = visible ? gameCursor.Or(state.hCursor) : nullptr;
		const bool visibleLocally = displayedPointer.Show(window,shape,expected) && shape;
		POINT live{};
		if (!GetCursorPos(&live) || !SamePoint(live,expected) || WindowFromPoint(live)!=window) {
			HideDisplayPointer();
			return false;
		}
		// The optional local image must not decide whether native input is delivered.
		awaitingSystemPointer = false;
		hasDisplayPointer = visibleLocally;
		if (transparentCursor) SetCursor(transparentCursor.get());
		return true;
	}
	void StartTouchHover(POINT physical, POINT target) {
		MOUSEMOVEPOINT last{};
		previousMouseSample = MouseHistory(physical,&last,1)==1 ? std::optional{last} : std::nullopt;
		// In-range, out-of-contact touch has no tap, press, or release. Windows
		// suppresses its desktop cursor while the real game receives ordinary mouse input.
		const bool newContact = !touchInRange;
		touchInRange = true;
		parkedTouch = false;
		suppressionStarted = GetTickCount64();
		TouchHover(target,TouchFlags::Update|TouchFlags::InRange|(newContact ? TouchFlags::New : TouchFlags::None));
	}
	void BeginPointerImage(POINT expected, bool drawPointer) {
		if (!touchAvailable || (touchInRange && !parkedTouch) || !PrepareDisplayPointer(expected,drawPointer)) return;
		StartTouchHover(expected,expected);
	}
	bool BeginDepartedAction(POINT physical, POINT native) {
		// The original action finished on the picture. The destination of the
		// newer move is for pointer restoration only and receives no contact.
		if (MouseButtonHeld() || !RememberOutsidePoint(physical,WindowFromPoint(physical))) return false;
		if (std::chrono::steady_clock::now()-outsideMoved < std::chrono::milliseconds(20)) {
			// Moving again before presentation resumes can re-enable Windows'
			// cursor while the tablet is still moving to the game's pixel.
			Schedule(6);
			return true;
		}
		if (!OpenAt(native,true) || WindowFromPoint(native)!=guard.get() || !Current()) return false;
		const auto before = cancellation;
		RetireTouchDevice();
		CheckCancellation(before);
		POINT current{};
		if (!touchAvailable || !GetPhysicalCursorPos(&current) || !Current() || MouseButtonHeld()) return false;
		if (!IsKnownOutsidePoint(current) && !RememberOutsidePoint(current,WindowFromPoint(current))) return false;
		displayedPointer.Hide();
		hasDisplayPointer = awaitingSystemPointer = false;
		lastNative = native;
		returning = true;
		touchPosition = TouchPosition{native,GetTickCount64(),true};
		StartTouchHover(current,native);
		Schedule(1);
		return true;
	}
	void PositionGamePointer(POINT at, uint32_t fraction=FirstMouseSample) {
		relativeAt.reset();
		if (touchInRange) TouchHover(at,TouchFlags::Update|TouchFlags::InRange);
		else {
			if (pointerSession.IsLocal() && relay) relay->RecordLocalCursorPlacement(at);
			InjectMouse({Packet(at,Mouse::None,0,fraction)});
		}
	}
	bool HideBeforePositioning(POINT from) {
		if (!hasDisplayPointer || !transparentCursor) return true;
		const HWND surface = WindowFromPoint(from);
		if (surface != window && surface != guard.get()) return true;

		// The game point can be hundreds of pixels away. Arm the blank cursor
		// on our own window before a promoted touch move can expose that jump.
		SetCursor(transparentCursor.get());
		CURSORINFO cursor{sizeof(cursor)};
		if (GetCursorInfo(&cursor) && SamePoint(cursor.ptScreenPos,from) &&
			(!(cursor.flags & CURSOR_SHOWING) || (cursor.flags & CURSOR_SUPPRESSED) ||
			 !cursor.hCursor || cursor.hCursor == transparentCursor.get())) {
			cursorHandoffStarted = 0;
			return true;
		}
		const auto now = GetTickCount64();
		if (!cursorHandoffStarted) cursorHandoffStarted = now;
		if (now-cursorHandoffStarted >= PositionTimeout) Cancel();
		else Schedule(6);
		return false;
	}
	enum class PointerPosition { Native, BehindGuard, GuardedWheel, RelayedHover };

	bool AwaitWheelDevice(Gesture& action) noexcept {
		const auto now = std::chrono::steady_clock::now();
		const auto quietUntil = action.hardwareWheel ? lastHardwareWheelArrival+PhysicalWheelQuiet :
			lastWheelArrival+InjectedWheelQuiet;
		const auto waitLimit = action.hardwareWheel ? PhysicalWheelWaitLimit : InjectedWheelWaitLimit;
		if (action.wheelAwaitedDevice || now >= quietUntil || now >= action.queuedWheelAt+waitLimit) return false;
		// Absolute devices and software senders can keep replacing the native
		// position until the current burst finishes. Keep their detents queued.
		action.wheelAwaitedDevice = true;
		action.wheelSuppressionStarted = {};
		touchPosition.reset();
		Schedule(1);
		return true;
	}

	bool OutsideEntryCurrent(const TouchPosition::OutsideEntry& entry) const noexcept {
		// Local reports withheld by the broker can advance the hardware counter
		// while Windows is still at the verified desktop origin.
		return relay->Layout() == entry.layout && (entry.localMouse ?
			relay->PhysicalSequence() == entry.physicalSequence : relay->HardwareSequence() == entry.hardwareSequence) &&
			!MouseButtonHeld();
	}

	bool ConfirmTouchPosition(POINT at, POINT display, PointerPosition mode = PointerPosition::Native) {
		const bool overGuard = mode != PointerPosition::Native;
		const bool wheel = mode == PointerPosition::GuardedWheel;
		POINT current{};
		if (!GetPhysicalCursorPos(&current)) { Cancel(); return false; }
		if (SamePoint(current,at)) {
			if (!overGuard) touchPosition.reset();
			else if (touchPosition) touchPosition->outsideEntry.reset();
			return true;
		}
		const HWND hit = WindowFromPoint(current);
		const bool onPlayer = hit == window || hit == guard.get();
		// Windows may still be at the preceding wheel or drag position while
		// the new point is entering the input queue.
		const bool previousGamePoint = returning && (SamePoint(current,lastNative) ||
			(deliveredHover && SamePoint(current,*deliveredHover))) && ScalingWindow::Get().SrcTracker().OwnsInputWindow(hit);
		const bool completedOnPicture = opened && returning && !tracking && !pending.empty() && !pending.front().hover;
		const bool departedAfterPress = !nativeButton && !onPlayer && !previousGamePoint && completedOnPicture && !MouseButtonHeld() &&
			RememberOutsidePoint(current,hit);
		if (!nativeButton && !onPlayer && !previousGamePoint && !departedAfterPress && !(SamePoint(current,display) && GameAt(current))) {
			const auto* entry = mode == PointerPosition::RelayedHover && touchPosition && touchPosition->outsideEntry ?
				&*touchPosition->outsideEntry : nullptr;
			const auto age = touchPosition ? GetTickCount64() - touchPosition->since : PositionTimeout;
			if (entry && age < PositionTimeout && SamePoint(at,touchPosition->point) &&
				SamePoint(current,entry->point) && hit == entry->window && GetWindowThreadProcessId(hit,nullptr) == entry->thread &&
				OutsideEntryCurrent(*entry)) {
				// The guarded hover can be queued while Windows still reports
				// the exterior pixel. A different input ends the transition.
				if (!touchPosition->retried && age >= 16) {
					touchPosition->retried = true;
					PositionGamePointer(at);
				}
				Schedule(2);
			} else {
				Cancel();
			}
			return false;
		}
		if (departedAfterPress && overGuard && (!touchPosition || !touchPosition->retried)) {
			// Real mouse movement can make Windows show the cursor again. A fresh
			// hover suppresses it before revisiting the known game point.
			if (!BeginDepartedAction(current,at)) Cancel();
			return false;
		}
		const auto now = GetTickCount64();
		// The previous hover opened only its own pixel. A different point may
		// already belong to the guard, so moving there needs no region change.
		const bool guardOwnsHover = mode == PointerPosition::RelayedHover && guard &&
			touchInRange && !parkedTouch && WindowFromPoint(at) == guard.get();
		if (!touchPosition || !SamePoint(touchPosition->point,at)) {
			if (overGuard && !guardOwnsHover && (!OpenAt(at,true) || WindowFromPoint(at)!=guard.get())) { Cancel(); return false; }
			if (overGuard && !HideBeforePositioning(current)) return false;
			touchPosition = TouchPosition{at,now};
			lastNative = at;
			returning = true;
			PositionGamePointer(at);
			if (GetPhysicalCursorPos(&current) && SamePoint(current,at)) {
				if (!overGuard) touchPosition.reset();
				return true;
			}
		} else if (wheel && now-touchPosition->since >= 28 && touchPosition->guardedMouseRetries < 3 && onPlayer) {
			if (pending.empty()) return false;
			if (AwaitWheelDevice(pending.front())) return false;
			// Fresh absolute reports can undo the tablet position while a wheel
			// is queued. Retry with native mouse while the guard still covers both
			// pixels. The wheel itself needs the later, brief opening.
			if (!OpenAt(at,true) || WindowFromPoint(at)!=guard.get() || !Current()) { Cancel(); return false; }
			if (!HideBeforePositioning(current)) return false;
			++touchPosition->guardedMouseRetries;
			touchPosition->since = now;
			InjectMouse({Packet(at,Mouse::None)});
		} else if (now-touchPosition->since >= PositionTimeout) {
			if (wheel) { Cancel(); return false; }
			// A window may consume WM_POINTER without promoting touch hover to
			// mouse movement. Switch the route before its first button. During
			// a drag keep the existing press and finish it with native mouse.
			const auto before = cancellation;
			EndTouchHover();
			CheckCancellation(before);
			if (!OpenAt(at) || !GameAt(at) || !Current()) { Cancel(); return false; }
			usedMouseFallback = true;
			lastNative = at;
			positionStarted = now;
			PositionGamePointer(at);
		} else if (overGuard && onPlayer && !touchPosition->retried) {
			// A newer physical move owns lastVisual. Complete the queued action
			// at its original point and let the cursor return to the newer one.
			if (!guardOwnsHover && (!OpenAt(at,true) || WindowFromPoint(at)!=guard.get())) { Cancel(); return false; }
			if (!HideBeforePositioning(current)) return false;
			touchPosition->retried = true;
			PositionGamePointer(at);
		}
		// Recheck relayed hover within a normal report interval. The result still
		// requires the exact cursor position and the guarded native opening.
		Schedule(mode == PointerPosition::RelayedHover ? 2 : 6);
		return false;
	}
	bool ConfirmWheelSuppression(Gesture& action, POINT at) {
		if (transparentCursor) SetCursor(transparentCursor.get());
		CURSORINFO state{sizeof(state)};
		const bool observed = GetCursorInfo(&state) && SamePoint(state.ptScreenPos,at);
		if (observed && (state.flags & CURSOR_SUPPRESSED)) return true;

		const auto now = std::chrono::steady_clock::now();
		if (action.wheelSuppressionStarted != std::chrono::steady_clock::time_point{}) {
			const auto elapsed = now - action.wheelSuppressionStarted;
			if (elapsed >= std::chrono::milliseconds(12) && AwaitWheelDevice(action)) return false;
			if (elapsed >= std::chrono::milliseconds(PositionTimeout)) {
				Cancel();
				return false;
			}
			if (observed && !action.wheelCursorRenewed && elapsed >= std::chrono::milliseconds(12)) {
				// The mouse can override an in-range update after a wheel. A
				// fresh tablet hover restores desktop-wide suppression while
				// our blank input surface still owns the native point.
				action.wheelCursorRenewed = true;
				const auto before = cancellation;
				EndTouchHover();
				CheckCancellation(before);
				POINT current{};
				if (!GetPhysicalCursorPos(&current) || WindowFromPoint(current)!=guard.get() || !Current()) {
					Cancel();
					return false;
				}
				StartTouchHover(current,at);
			}
		} else {
			// Renew the tablet hover while the guard still owns the point. An
			// invisible cursor shape can be replaced when the game gets its wheel.
			POINT current{};
			if (GetPhysicalCursorPos(&current) && SamePoint(current,at)) {
				TouchHover(at,TouchFlags::Update|TouchFlags::InRange);
				action.wheelSuppressionStarted = now;
			}
		}
		Schedule(6);
		return false;
	}
	bool CoverWheelTarget(POINT at) {
		if (!Current() || !OpenAt(at,true) || WindowFromPoint(at)!=guard.get()) return false;
		if (transparentCursor) SetCursor(transparentCursor.get());
		CURSORINFO state{sizeof(state)};
		if (GetCursorInfo(&state) && SamePoint(state.ptScreenPos,at) &&
			(state.flags & CURSOR_SHOWING) && state.hCursor && state.hCursor != transparentCursor.get()) {
			TouchHover(at,TouchFlags::Update|TouchFlags::InRange);
		}
		return true;
	}
	void GameAction(POINT at, Mouse action, uint32_t data, const Button* button = nullptr, bool updateTouch = true) {
		if (action == Mouse::None && touchInRange) { PositionGamePointer(at); return; }
		if (button && action == button->down) nativeButton = *button;
		const bool release = button && action == button->up;
		releasingNativeButton = release;
		try {
			if (!touchInRange) InjectMouse({Packet(at,action,data)});
			else InjectMouse({MouseAtCursor(action,data)});
		} catch (const winrt::hresult_error&) {
			releasingNativeButton = false;
			throw;
		}
		if (release) {
			nativeButton.reset();
			if (relay && !pointerSession.Pressed() && relay->OwnsButtonPress() && !relay->RelayedButtonIsDown())
				relay->DisarmButtonRelease();
		}
		releasingNativeButton = false;
		if (touchInRange && updateTouch) TouchHover(at,TouchFlags::Update|TouchFlags::InRange);
	}

	void Schedule(UINT delay) noexcept {
		if (timerArmed || wakePosted || canceling || detached) return;
		// Complete the physical pointer-up handler before driving the game.
		// Posting to our own window avoids a full desktop timer tick on each tap.
		if (delay == 1 && PostMessageW(window,WakeMessage,0,0)) {
			wakePosted = true;
			return;
		}
		const LARGE_INTEGER due{ .QuadPart = -10'000LL * delay };
		kernelTimerArmed = inputTimer && SetWaitableTimerEx(inputTimer.get(),&due,0,nullptr,nullptr,nullptr,0);
		timerArmed = kernelTimerArmed || SetTimer(window,TimerId,delay,nullptr) != 0;
	}
	void StopTimer() noexcept {
		if (std::exchange(kernelTimerArmed, false)) CancelWaitableTimer(inputTimer.get());
		else if (timerArmed) KillTimer(window,TimerId);
		timerArmed = false;
	}
	bool DeferWheelUntil(std::chrono::steady_clock::time_point deadline) noexcept {
		const auto delay = std::chrono::ceil<std::chrono::milliseconds>(deadline-std::chrono::steady_clock::now());
		if (delay.count() <= 0) return false;
		Schedule(UINT(std::max<int64_t>(2, delay.count())));
		return true;
	}
	void DiscardPress(UINT32 id) noexcept {
		if (!tracking || pointerId != id) return;
		tracking.reset();
		if (!pending.empty() || returning) Schedule(1);
	}

	void QueueHover(POINT visual, POINT native, const RECT& picture, const RECT& client, HWND viewport) {
		if (tracking || GetTickCount64() < localTakeoverUntil ||
			(hover && hover->viewport == viewport && SamePoint(hover->release,visual))) return;
		if (!nativeHoverParked && deliveredHover && viewport == hoverViewport && SamePoint(*deliveredHover,native)) {
			hover.reset();
			return;
		}
		hover = Gesture{.source=client,.picture=picture,.viewport=viewport,.points={native},.release=visual,.hover=true};
		hoverDue = GetTickCount64()+65;
		SetTimer(window,HoverTimerId,65,nullptr);
	}

	void CheckDisplayPointer() noexcept {
		if (!awaitingSystemPointer || returning || (touchInRange && !parkedTouch)) return;
		CURSORINFO state{sizeof(state)};
		POINT at{};
		if (!Current() || !GetCursorPos(&at) || WindowFromPoint(at)!=window ||
			!ScalingWindow::Get().InputProjection().Contains(at) ||
			(GetCursorInfo(&state) && (state.flags & CURSOR_SHOWING) && !(state.flags & CURSOR_SUPPRESSED) &&
			 state.hCursor && state.hCursor!=transparentCursor.get())) {
			awaitingSystemPointer = false;
			localCursorAnchor.reset();
			displayedPointer.Hide();
			return;
		}
		displayedPointer.Move(at);
		SetCursor(gameCursor.OrArrow());
		if (GetTickCount64()-returnStarted < PositionTimeout) Schedule(16);
	}

	// A real mouse can move between the game's hover and our return packet. Its
	// relative displacement belongs to the displayed point, never to the game pixel.
	bool ResumeHoverMovement(POINT physical, bool fromPointerMessage, bool fromParkedMouse = false) {
		const auto head = pending.HeadVersion();
		const auto beforeHandoff = cancellation;
		const bool ownsPendingHover = pending.size() == 1 && pending.front().hover;
		if ((nativeHoverParked && !fromParkedMouse) || !hoverTransfer || !touchInRange || !returning || restoring || nativeButton || tracking ||
			(!pending.empty() && !ownsPendingHover) ||
			(!unmarkedMove && (SamePoint(physical,lastNative) || SamePoint(physical,lastVisual)))) return false;
		if (fromPointerMessage && advancing) {
			// The input broker can dispatch this message inside Tick while it still
			// holds a reference to the pending hover. Retarget it on the next wake.
			Schedule(1);
			return true;
		}
		if (!fromParkedMouse) ObserveDisplayMovement();
		const auto& player = ScalingWindow::Get();
		const auto isNear = [](POINT a, POINT b) {
			return std::abs(a.x-b.x) <= GetSystemMetrics(SM_CXDOUBLECLK) * 3 &&
				std::abs(a.y-b.y) <= GetSystemMetrics(SM_CYDOUBLECLK) * 3;
		};
		const bool rawRelative = relativeAt && SamePoint(physical,*relativeAt);
		const bool rawAbsolute = absoluteAt && SamePoint(physical,*absoluteAt);
		POINT visual = physical;
		bool relative = rawRelative;
		const auto now = std::chrono::steady_clock::now();
		if (fromParkedMouse) {
			// The local stroke starts from the hidden game pixel. Windows may
			// coalesce several reports before this first notification arrives.
			// Apply the whole displacement to the last displayed pointer.
			relative = !rawAbsolute;
			if (relative && !rawRelative) {
				const RECT& picture = player.InputProjection().picture;
				const POINT anchor = relativeAt.value_or(lastNative);
				visual = {std::clamp(lastVisual.x+physical.x-anchor.x,picture.left,picture.right-1),
					std::clamp(lastVisual.y+physical.y-anchor.y,picture.top,picture.bottom-1)};
			}
			unmarkedMove.reset();
		} else if (unmarkedMove) {
			const POINT first = unmarkedMove->physical;
			if (!rawRelative && !rawAbsolute) {
				if (SamePoint(physical,first) || SamePoint(physical,lastNative)) {
					if (now < unmarkedMove->until) return true;
					visual = first;
				} else if (!SamePoint(physical,lastVisual) && isNear(physical,first)) {
					visual = {lastVisual.x+physical.x-lastNative.x,lastVisual.y+physical.y-lastNative.y};
					relative = true;
				}
			}
			unmarkedMove.reset();
		} else if (!rawRelative && !rawAbsolute && isNear(physical,lastNative)) {
			// Some sources send both absolute and relative motion without raw
			// device metadata. Keep the visible pointer steady until the next
			// sample distinguishes a stroke from a single absolute move.
			if (!OpenAt(physical,true) || WindowFromPoint(lastVisual)!=guard.get()) return false;
			unmarkedMove = UnmarkedMove{physical,now+std::chrono::milliseconds(22)};
			if (hasDisplayPointer && transparentCursor) SetCursor(transparentCursor.get());
			Schedule(6);
			return true;
		}
		if (rawRelative) {
			visual = lastVisual;
		}
		if (!player.InputProjection().Contains(visual) || !OpenAt(physical,true) ||
			WindowFromPoint(visual) != guard.get()) return false;
		CheckCancellation(beforeHandoff);
		pending.CheckHead(head);
		if (fromParkedMouse) {
			localTakeoverUntil = GetTickCount64() + 90;
			keepSoftwareCursorAtGame = nativeHoverParked = false;
			pointerSession.Leave();
			previousMouseSample.reset();
			ResumeMouseCursor(guard.get(),physical);
			if (transparentCursor) SetCursor(transparentCursor.get());
			restoringSoftwareMouse = true;
		}
		if (relative) {
			MOUSEMOVEPOINT stamp{};
			const bool recorded=MouseHistory(physical,&stamp,1)==1;
			returningStroke=ReturningStroke{physical,recorded ? std::optional{stamp} : std::nullopt,
				recorded ? stamp.time : DWORD(GetMessageTime())};
		}
		lastVisual = visual;
		if (hasDisplayPointer) displayedPointer.Move(visual);
		CheckCancellation(beforeHandoff);
		pending.CheckHead(head);
		if (ownsPendingHover) { pending.pop_front(); positionSamples = 0; }
		hover.reset();
		const auto projection = player.InputProjection();
		if (auto native = projection.ToGame(visual))
			QueueHover(visual,*native,projection.picture,projection.source,projection.viewport);
		restoring = true;
		ReturnPointer(visual);
		StopTimer();
		Schedule(1);
		return true;
	}

	void ObservePointerBetweenPackets() {
		if (!opened || !returning || restoring || OwnsParkedLocalCursor()) return;
		POINT now{};
		if (!GetCursorPos(&now) || ResumeHoverMovement(now, false) || SamePoint(now,lastNative) || SamePoint(now,lastVisual) ||
			(relativeAt && SamePoint(now,*relativeAt))) return;
		const HWND hit = WindowFromPoint(now);
		const auto& player = ScalingWindow::Get();
		const auto [picture, client, viewport] = player.InputProjection();
		if (hit != guard.get() && hit != window) {
			// A later real move may already be over the desktop or another app.
			// Remember only that exact observed pixel and window. The previous
			// game click must not pull the user's mouse back into the picture.
			RememberOutsidePoint(now,hit);
			return;
		}
		if (auto mapped = StreamingGeometry::MapPoint(now,picture,client)) {
			// An absolute remote pointer can move again between the positioning
			// and button packets. Its latest real movement owns the return point.
			lastVisual = now;
			outsideWindow = nullptr;
			if (!tracking) QueueHover(now,*mapped,picture,client,viewport);
		}
	}

	void ObserveNativeTap() {
		if (!nativeTap || !returning || restoring || tracking || !pending.empty()) return;
		POINT now{};
		if (!GetCursorPos(&now)) return;
		auto& player = ScalingWindow::Get();
		const auto [picture, client, viewport] = player.InputProjection();
		std::optional<POINT> latest;
		VisitMouseHistory(now,nativeTap->sample,[&](POINT p,DWORD time) {
			if (LONG(time-nativeTap->started) < 0 || SamePoint(p,nativeTap->display) || SamePoint(p,nativeTap->game) || SamePoint(p,lastVisual) ||
				!PtInRect(&picture,p)) return;
			const HWND hit = WindowFromPoint(p);
			if (hit == window || hit == guard.get()) latest = p;
		});
		if (!latest) return;
		if (auto mapped = StreamingGeometry::MapPoint(*latest,picture,client)) {
			lastVisual = *latest;
			if (hasDisplayPointer) displayedPointer.Move(lastVisual);
			QueueHover(lastVisual,*mapped,picture,client,viewport);
		}
	}

	bool ReadGameCapture(bool& held) const noexcept {
		const auto& tracker = ScalingWindow::Get().SrcTracker();
		const DWORD drawing = tracker.InputViewportThread();
		const DWORD queues[] = {thread,drawing == thread ? 0 : drawing};
		held = false;
		for (const DWORD queue : queues) {
			if (!queue) continue;
			GUITHREADINFO gui{sizeof(gui)};
			if (!GetGUIThreadInfo(queue,&gui) || (gui.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE |
				GUI_SYSTEMMENUMODE | GUI_INMOVESIZE))) return false;
			if (gui.hwndCapture) {
				if (!tracker.OwnsInputWindow(gui.hwndCapture)) return false;
				held = true;
			}
		}
		return true;
	}
	bool Current(bool* capture = nullptr) const noexcept {
		const auto& player = ScalingWindow::Get();
		DWORD actual = 0;
		bool held = false;
		return (!detached || canceling) && !player.IsMovingPlayerWindow() &&
			player.Handle() == window && player.SrcTracker().Handle() == source && GetForegroundWindow() == source && IsWindowVisible(window) &&
			GetWindowThreadProcessId(source, &actual) == thread && actual == pid && IsWindowEnabled(source) &&
			!IsIconic(source) && player.SrcTracker().AlignedClientGeometryMatches() &&
			player.SrcTracker().InputViewportMatches() && ReadGameCapture(capture ? *capture : held);
	}
	bool GameAt(POINT at) const noexcept {
		return ScalingWindow::Get().SrcTracker().OwnsInputWindow(WindowFromPoint(at));
	}
	bool CopyGameCursor(bool sampled, HWND expected = nullptr) noexcept {
		CURSORINFO cursor{sizeof(cursor)};
		if (!GetCursorInfo(&cursor) || !SamePoint(cursor.ptScreenPos, lastNative)) return false;
		const InputCore::GameCursorReading reading{touchInRange, sampled,
			pointerSession.IsNative() && relay->LocalGameCursorMasked(), transparentCursor.get()};
		const auto game = reading.Resolve(cursor);
		if (!game || (!gameCursor.Observing() && gameCursor.Matches(*game)) ||
			(expected && (!CanReadGameCursor() || !RelayAllowed()))) return false;
		const auto hit = WindowFromPoint(lastNative);
		if ((expected && hit != expected) || !ScalingWindow::Get().SrcTracker().OwnsInputWindow(hit)) return false;
		const auto arrow = LoadCursorW(nullptr, IDC_ARROW);
		if (!gameCursor.Accept(*game, arrow, hit, reading.nativeMasked, GetTickCount64())) return false;
		if (!touchInRange && *game != arrow) nativeCursorFeedback = true;
		return gameCursor.Update(*game);
	}
	void ReadGameCursor(bool sampled = false, HWND expected = nullptr) noexcept {
		if (!CopyGameCursor(sampled, expected)) return;
		if ((hasDisplayPointer && !touchInRange) || (pointerSession.IsLocal() && pointerSession.Hovering() && !restoring)) {
			hasDisplayPointer = displayedPointer.Show(window, gameCursor.Image(), lastVisual) && !gameCursor.Hidden();
		}
	}
	bool ApplyGameCursor(HWND receiver) noexcept {
		if (canceling || detached) return false;
		POINT at{};
		if (!restoring && ((touchInRange && !parkedTouch) || (returning && hasDisplayPointer)) && transparentCursor &&
			(receiver==window || receiver==guard.get()) &&
			GetCursorPos(&at) && WindowFromPoint(at)==receiver) {
			SetCursor(transparentCursor.get());
			return true;
		}
		if ((!gameCursor.Known() && !touchCursorHidden) || !Current() || !GetCursorPos(&at) || WindowFromPoint(at) != receiver ||
			!ScalingWindow::Get().InputProjection().Contains(at)) return false;
		if (receiver == window && localCursorAnchor && !SamePoint(at, *localCursorAnchor))
			HideDisplayPointer();
		SetCursor(touchCursorHidden ? nullptr : gameCursor.Image());
		return true;
	}
	void ObservePositionArrival(HWND receiver, WPARAM parameter) noexcept {
		if (!touchPosition || !touchInRange || !timerArmed || advancing || restoring || !Current()) return;
		POINTER_INFO info{};
		POINT world{};
		if (!GetPointerInfo(GET_POINTERID_WPARAM(parameter),&info) || info.pointerType != PT_TOUCH ||
			info.hwndTarget != receiver || (info.pointerFlags & (POINTER_FLAG_INCONTACT | POINTER_FLAG_CANCELED)) ||
			!SamePoint(info.ptPixelLocation,touchPosition->point) ||
			!GetPhysicalCursorPos(&world) || !SamePoint(world,info.ptPixelLocation)) return;
		// The guard reports that the mapped pointer reached the required pixel.
		// Continue on a new turn after Windows finishes delivering this event.
		StopTimer();
		Schedule(1);
	}
	static LRESULT CALLBACK GuardProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
		auto self = reinterpret_cast<Session*>(GetWindowLongPtrW(h,GWLP_USERDATA));
		if (msg == WM_NCCREATE) {
			self = static_cast<Session*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
			SetWindowLongPtrW(h,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(self));
		}
		if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
		const auto active = self ? self->weak_from_this().lock() : nullptr;
		if (!active) return DefWindowProcW(h,msg,wp,lp);
		const bool returningOutside = active->restoring && active->outsideWindow;
		const bool hidingForInput = active->restoringSoftwareMouse || (!active->restoring &&
			((active->touchInRange && !active->parkedTouch) || (active->returning && active->hasDisplayPointer)));
		if ((returningOutside || hidingForInput) && msg==WM_SETCURSOR && LOWORD(lp)==HTCLIENT) {
			if (active->transparentCursor) SetCursor(active->transparentCursor.get());
			return TRUE;
		}
		if (active->canceling || active->detached) return DefWindowProcW(h,msg,wp,lp);
		if (msg==WM_INPUT) active->RawMovement(reinterpret_cast<HRAWINPUT>(lp));
		if (msg == WM_POINTERUPDATE || msg == WM_POINTERENTER) active->ObservePositionArrival(h,wp);
		if (msg == WM_SETCURSOR && LOWORD(lp) == HTCLIENT) {
			if (!active->ApplyGameCursor(h)) SetCursor(LoadCursorW(nullptr,IDC_ARROW));
			return TRUE;
		}
		if (msg == WM_ERASEBKGND) return 1;
		const bool pointer = msg >= WM_POINTERUPDATE && msg <= WM_POINTERHWHEEL;
		if ((pointer || msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) && active->Handle(h,msg,wp,lp)) return 0;
		if (pointer || msg == WM_CANCELMODE) {
			if (auto result = ScalingWindow::Get().HandlePlayerPointer(h, msg, wp)) return *result;
		}
		return DefWindowProcW(h,msg,wp,lp);
	}
	static bool MatchesRelativeMotion(POINT delta, const RAWMOUSE& mouse) noexcept {
		const auto matches = [](LONG pixels, LONG counts) {
			return std::abs(int64_t(pixels)) <= 1 || (counts && (pixels > 0) == (counts > 0));
		};
		return matches(delta.x, mouse.lLastX) && matches(delta.y, mouse.lLastY);
	}
	void RawMovement(HRAWINPUT input) noexcept {
		if (!opened || !returning || restoring || !Current()) return;
		RAWINPUT raw{};
		UINT size=sizeof(raw);
		if (GetRawInputData(input,RID_INPUT,&raw,&size,sizeof(RAWINPUTHEADER))!=sizeof(raw) ||
			raw.header.dwType!=RIM_TYPEMOUSE) return;
		const auto& mouse = raw.data.mouse;
		if ((mouse.ulExtraInformation & 0xffffff00u) == 0xff515700u) return;
		if (raw.header.hDevice) {
			if (mouse.usButtonFlags & (RI_MOUSE_WHEEL | RI_MOUSE_HWHEEL))
				lastHardwareWheelArrival = std::chrono::steady_clock::now();
			// Keep the projected position under the broker's control. If
			// Windows applied a raw relative report while the native point
			// was parked, record it for a possible handoff at the guard.
			if (pointerSession.IsLocal() && relay && relay->Ready()) {
				if (!OwnsParkedLocalCursor() || (mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) return;
				const DWORD hardware = relay->HardwareSequence();
				if ((mouse.lLastX || mouse.lLastY) && GetTickCount64() - relay->LastHardwareTime() <= 40) {
					POINT actual{};
					if (GetPhysicalCursorPos(&actual) && !SamePoint(actual, lastNative) &&
						!SamePoint(actual, lastVisual) && hardware == relay->HardwareSequence()) {
						const POINT delta{ actual.x - lastNative.x, actual.y - lastNative.y };
						const POINT displayDelta{ actual.x - lastVisual.x, actual.y - lastVisual.y };
						const auto maximumDisplacement = [](POINT p) { return std::max(std::abs(int64_t(p.x)), std::abs(int64_t(p.y))); };
						if (maximumDisplacement(delta) <= 32 && maximumDisplacement(delta) < maximumDisplacement(displayDelta) && MatchesRelativeMotion(delta, mouse))
							unroutedLocalMotion = UnroutedLocalMotion{lastNative, actual, hardware};
					}
				}
				return;
			}
		}
		POINT at{};
		if (!GetCursorPos(&at) || SamePoint(at,lastVisual) || SamePoint(at,lastNative)) return;
		if (nativeHoverParked && !ScalingWindow::Get().InputProjection().Contains(at)) {
			if (pointerSession.Hovering() && !raw.header.hDevice && !mouse.ulExtraInformation &&
				!nativeButton && !tracking && !MouseButtonHeld()) {
				Cancel(true);
				return;
			}
			keepSoftwareCursorAtGame = nativeHoverParked = false;
			Schedule(1);
			return;
		}
		if (mouse.usFlags & MOUSE_MOVE_ABSOLUTE) {
			const POINT packet = Win32Helper::AbsoluteRawMousePoint(mouse);
			// A delayed raw packet can describe an earlier input, even when
			// GetCursorPos already sees the next device's move.
			if (std::abs(int64_t(packet.x)-at.x) <= 1 && std::abs(int64_t(packet.y)-at.y) <= 1) {
				relativeAt.reset();
				absoluteAt=at;
			}
			return;
		}
		if (!mouse.lLastX && !mouse.lLastY) return;
		const POINT prev=relativeAt.value_or(lastNative);
		if (SamePoint(at,prev)) return;
		const POINT delta{at.x-prev.x,at.y-prev.y};
		if (!MatchesRelativeMotion(delta,mouse)) return;
		const POINT logical{lastVisual.x+delta.x,lastVisual.y+delta.y};
		if (!ScalingWindow::Get().InputProjection().Contains(logical)) return;
		absoluteAt.reset();
		relativeAt=at;
		lastVisual=logical;
		if (touchInRange && hasDisplayPointer) displayedPointer.Move(lastVisual);
	}
	void TrackRawMouse(bool enable) noexcept {
		if (enable==rawMouse) return;
		RAWINPUTDEVICE device{1,2,DWORD(enable ? RIDEV_INPUTSINK : RIDEV_REMOVE),enable ? guard.get() : nullptr};
		if (RegisterRawInputDevices(&device,1,sizeof(device))) rawMouse=enable;
	}
	bool EnsureGuard() {
		if (guard) return true;
		const HINSTANCE module = wil::GetModuleInstanceHandle();
		static const ATOM atom = [module] {
			WNDCLASSW type{};
			type.lpfnWndProc = GuardProc;
			type.hInstance = module;
			type.lpszClassName = SurfaceClass;
			return RegisterClassW(&type);
		}();
		if (!atom) return false;
		// A no-redirection input surface has no backing image. The original
		// compositor picture, its native corners and every game pixel stay visible.
		guard.reset(CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
			SurfaceClass,nullptr,WS_POPUP,0,0,0,0,nullptr,nullptr,module,this));
		return bool(guard);
	}
	bool SetPicturePassThrough(bool enabled) noexcept {
		if (!IsWindow(window)) return false;
		const DWORD oldStyle = GetWindowExStyle(window);
		const DWORD newStyle = enabled ? oldStyle | WS_EX_LAYERED | WS_EX_TRANSPARENT : oldStyle & ~pictureInputFlags;
		if (newStyle != oldStyle) {
			SetLastError(ERROR_SUCCESS);
			if (!SetWindowLongPtrW(window,GWL_EXSTYLE,newStyle) && GetLastError()) return false;
		}
		const DWORD added = newStyle & ~oldStyle;
		if ((added & WS_EX_LAYERED) && !SetLayeredWindowAttributes(window,0,255,LWA_ALPHA)) {
			SetWindowLongPtrW(window,GWL_EXSTYLE,oldStyle);
			return false;
		}
		if (enabled) pictureInputFlags |= added;
		else pictureInputFlags = 0;
		return true;
	}
	bool GamePointerConfined(POINT& at) const noexcept {
		if (!Current()) return false;
		RECT clip{};
		if (!GetClipCursor(&clip) || IsRectEmpty(&clip) || clip.right-clip.left > 5 || clip.bottom-clip.top > 5 ||
			!GetPhysicalCursorPos(&at) || !PtInRect(&clip,at)) return false;
		const auto& sourceBounds = ScalingWindow::Get().InputProjection().source;
		return PtInRect(&sourceBounds,{clip.left,clip.top}) && PtInRect(&sourceBounds,{clip.right-1,clip.bottom-1});
	}
	bool UpdateGamePointerLock() noexcept {
		if (canceling || detached) return gamePointerLocked;
		POINT at{};
		if (!GamePointerConfined(at)) {
			if (gamePointerLocked && SetPicturePassThrough(false)) gamePointerLocked = false;
			return gamePointerLocked;
		}
		if (gamePointerLocked) return true;
		// A game has already confined the desktop pointer to a tiny area of its
		// own client. Let Windows deliver relative input straight to that game.
		Cancel();
		if (!GamePointerConfined(at) || !SetPicturePassThrough(true)) return false;
		if (GameAt(at) && GetForegroundWindow() == source) gamePointerLocked = true;
		else SetPicturePassThrough(false);
		return gamePointerLocked;
	}
	bool OpenAt(POINT at, bool guardEntireWindow = false, bool includeAdjacent = false,
		bool keepPressHits = false) {
		const auto before = cancellation;
		if (!EnsureGuard()) return false;
		RECT frame{};
		if (!GetWindowRect(window,&frame)) return false;
		const RECT picture = frame;
		const bool contains = PtInRect(&picture,at) != FALSE;
		const bool split = guardEntireWindow && !contains;
		// Native mouse packets carry an exact physical pixel. Only tablet
		// input needs an adjacent hit area to tolerate coordinate rounding.
		const bool exact = keepPressHits && !guardEntireWindow && contains;
		const bool cutout = !keepPressHits && !guardEntireWindow && contains;
		const LONG padding = cutout && (!touchInRange || includeAdjacent) ? 1 : 0;
		const HWND toolbar = ScalingWindow::Get().VisiblePlayerToolbar();
		const auto extraPixels = keepPressHits ?
			localPressHits.OpenPixels(picture, exact ? std::optional{at} : std::nullopt, GetTickCount64()) : InputCore::PressHits::Shape{};
		const GuardRegion region{picture, split || cutout ? at : POINT{}, toolbar, padding, split, cutout, extraPixels};
		if (opened && guardRegion && IsWindowVisible(guard.get()) && EqualRect(&guardRegion->picture,&picture) &&
			SamePoint(guardRegion->point,region.point) && guardRegion->padding == padding &&
			guardRegion->split == split && guardRegion->cutout == cutout && guardRegion->toolbar == toolbar &&
			guardRegion->extraPixels == region.extraPixels) return true;
		const RECT cursor{at.x-2,at.y-2,at.x+3,at.y+3};
		if (split) UnionRect(&frame,&picture,&cursor);
		const LONG w = frame.right-frame.left, h = frame.bottom-frame.top;
		wil::unique_hrgn area(CreateRectRgn(picture.left-frame.left,picture.top-frame.top,
			picture.right-frame.left,picture.bottom-frame.top));
		if (!area) return false;
		if (split) {
			wil::unique_hrgn cap(CreateRectRgn(cursor.left-frame.left,cursor.top-frame.top,
				cursor.right-frame.left,cursor.bottom-frame.top));
			if (!cap || CombineRgn(area.get(),area.get(),cap.get(),RGN_OR) == ERROR) return false;
		}
		const auto openPixel = [&](POINT point, LONG radius) {
			const LONG x = point.x - frame.left, y = point.y - frame.top;
			wil::unique_hrgn hole(CreateRectRgn(x - radius, y - radius, x + radius + 1, y + radius + 1));
			return hole && CombineRgn(area.get(), area.get(), hole.get(), RGN_DIFF) != ERROR;
		};
		if (cutout && !openPixel(at, padding)) return false;
		for (POINT point : region.extraPixels)
			if (!openPixel(point, 0)) return false;
		if (!SetWindowRgn(guard.get(),area.get(),FALSE)) return false;
		area.release();
		// Opening one input pixel does not require moving or raising the guard.
		// Keep its z-order unless the toolbar or the actual window bounds changed.
		RECT guardFrame{};
		const bool inPlace = opened && guardRegion && guardRegion->toolbar == toolbar &&
			IsWindowVisible(guard.get()) && GetWindowRect(guard.get(),&guardFrame) && EqualRect(&guardFrame,&frame);
		if (!inPlace && !SetWindowPos(guard.get(),toolbar ? toolbar : HWND_TOPMOST,frame.left,frame.top,w,h,
			SWP_NOACTIVATE|SWP_SHOWWINDOW|SWP_NOOWNERZORDER)) return false;
		if (before != cancellation) return false;
		if (!opened) {
			if (!SetPicturePassThrough(true)) return false;
			opened = true;
			TrackRawMouse(true);
		}
		guardRegion = region;
		return before == cancellation;
	}
	bool BeginSdlMouseSample(Gesture& action, POINT at) {
		// SDL can retain the old mouse position when the game regains hover.
		// A distinct pixel in the same window, followed by the exact target,
		// lets its mouse event queue update before the native button arrives.
		const LONG x = at.x < action.source.right-1 ? at.x+1 : at.x-1;
		const POINT adjacent{x,at.y};
		if (!PtInRect(&action.source,adjacent) || !OpenAt(at,false,true) || !Current() ||
			!GameAt(at) || WindowFromPoint(at) != WindowFromPoint(adjacent)) return false;
		const auto now = GetTickCount64();
		action.sdlMouseSample = SdlMouseSample{at,adjacent,0,now+85};
		lastNative = adjacent;
		returning = true;
		PositionGamePointer(adjacent);
		Schedule(6);
		return true;
	}
	bool AdvanceSdlMouseSample(Gesture& action) {
		auto& sample = *action.sdlMouseSample;
		const auto& player = ScalingWindow::Get();
		const auto projection = player.InputProjection();
		const POINT expected = sample.returningToTarget ? sample.target : sample.adjacent;
		const POINT previous = sample.returningToTarget ? sample.adjacent : sample.target;
		POINT physical{};
		if (!Current() || !projection.Matches({action.picture, action.source, action.viewport}) ||
			!GetPhysicalCursorPos(&physical) || !GameAt(expected)) {
			Cancel();
			return false;
		}
		const auto now = GetTickCount64();
		if (!SamePoint(physical,expected)) {
			if (SamePoint(physical,previous) && now < sample.deadline) {
				sample.pollAfter = 0;
				Schedule(6);
				return false;
			}
			action.sdlMouseSample.reset();
			positionSamples = 0;
			return true;
		}
		if (!sample.pollAfter) sample.pollAfter = now+18;
		if (now < sample.pollAfter) {
			Schedule(UINT(sample.pollAfter-now));
			return false;
		}
		if (sample.returningToTarget) {
			action.sdlMouseSample.reset();
			positionSamples = 2;
			return true;
		}
		sample.returningToTarget = true;
		sample.pollAfter = 0;
		sample.deadline = now+85;
		lastNative = sample.target;
		PositionGamePointer(sample.target);
		Schedule(6);
		return false;
	}
	bool OwnPressInProgress() noexcept {
		if (canceling || !opened || nativeButton) return false;
		if (tracking) return true;
		POINT at{};
		if (!GetPhysicalCursorPos(&at) || WindowFromPoint(at)!=guard.get()) return false;
		if (!MouseButtonHeld()) return false;
		Schedule(16);
		return true;
	}
	void PrepareLocalCursorRecovery() noexcept {
		if (localCursorRecovery || !pointerSession.IsLocal() || detached || !relay || !relay->Ready() ||
			GetForegroundWindow() != source || !IsWindowVisible(window)) return;
		const auto projection = ScalingWindow::Get().InputProjection();
		const auto displayed = displayedPointer.Position();
		if (!displayed) return;
		const auto mapped = projection.ToGame(*displayed);
		if (!mapped || SamePoint(*displayed, *mapped)) return;

		const DWORD hardware = relay->HardwareSequence();
		POINT actual{};
		if (!GetPhysicalCursorPos(&actual) || hardware != relay->HardwareSequence()) return;
		POINT target = *displayed;
		// Stopping between a mouse report and its game delivery may leave
		// the system at the last committed pixel. Require both endpoints
		// to match this very same projection before restoring the artwork.
		const auto latest = pointerSession.IsNative() && nativeHoverParked &&
			!unroutedLocalMotion && relay->LocalGameCursorMasked() ?
			LocalImagePoint(projection) : std::nullopt;
		const auto previous = projection.ToGame(lastVisual);
		const bool ahead = latest && SamePoint(*latest, *displayed) && previous &&
			SamePoint(*previous, lastNative) && SamePoint(actual, lastNative);
		if (!ahead && !SamePoint(actual, *mapped)) {
			if (!unroutedLocalMotion || unroutedLocalMotion->hardwareSequence != hardware ||
				!SamePoint(unroutedLocalMotion->native, *mapped) || !SamePoint(unroutedLocalMotion->actual, actual)) return;
			target.x += actual.x - mapped->x;
			target.y += actual.y - mapped->y;
			const HWND hit = WindowFromPoint(target);
			if (!projection.Contains(target) || (hit != window && hit != guard.get())) return;
			displayedPointer.Move(target);
		}

		// Restore the displayed cursor, including any verified relative
		// displacement that Windows applied at the native input point.
		const auto deadline = GetTickCount64() + 65;
		localCursorRecovery = LocalCursorRecovery{
			{.target=target, .observed=actual, .hardwareSequence=hardware, .layout=relay->Layout(),
				.deadline=deadline, .localPositionTarget=guard.get(), .physicalSequence=relay->PhysicalSequence(),
				.restoreDisplayedCursor=true}};
		relay->HoldLocalCursorMask(deadline);
	}
	bool AdvanceLocalCursorRecovery() noexcept {
		if (!localCursorRecovery) return false;
		auto& recovery = *localCursorRecovery;
		const auto& request = recovery.request;
		POINT actual{};
		const bool current = !detached && IsWindowVisible(window) && GetForegroundWindow() == source &&
			GetPhysicalCursorPos(&actual);
		if (current && GetTickCount64() < request.deadline && relay->HardwareSequence() == request.hardwareSequence) {
			const bool pendingAtDisplay = SamePoint(actual, request.target) && recovery.submitted &&
				relay->CheckPointerReturn() == VnPointerRelay::DeliveryResult::Pending;
			if (pendingAtDisplay || SamePoint(actual, request.observed)) {
				if (!recovery.submitted && !MouseButtonHeld())
					recovery.submitted = relay->QueuePointerReturn(request);
				Schedule(2);
				return true;
			}
		}
		if (current && SamePoint(actual, request.target) && WindowFromPoint(actual) == window)
			SetCursor(gameCursor.Image() ? gameCursor.Image() : LoadCursorW(nullptr, IDC_ARROW));
		HideDisplayPointer();
		return false;
	}
	bool CloseGuard(bool keepPointer = false) noexcept {
		const auto before = cancellation;
		// Hiding the target of a physical pointer-down cancels Windows capture.
		// If the broker delivers that down as we retire touch, keep the same
		// input window alive until it has received the corresponding release.
		if (OwnPressInProgress()) return false;
		if (touchInRange) {
			POINT at{};
			if (!GetPhysicalCursorPos(&at) || !Current() ||
				!SamePoint(at,touchPoint)) RetireTouchDevice();
			else EndTouchHover();
		}
		if (before != cancellation || OwnPressInProgress()) return false;
		TrackRawMouse(false);
		cursorHandoffStarted = 0;
		relativeAt.reset();
		absoluteAt.reset();
		if (!keepPointer) PrepareLocalCursorRecovery();
		unroutedLocalMotion.reset();
		if (!keepPointer && !localCursorRecovery) displayedPointer.Hide();
		if (pictureInputFlags) SetPicturePassThrough(false);
		gamePointerLocked = false;
		opened = false;
		guardRegion.reset();
		localPressHits.Clear();
		if (guard && IsWindowVisible(guard.get())) ShowWindow(guard.get(),SW_HIDE);
		CURSORINFO visible{sizeof(visible)};
		if (GetCursorInfo(&visible) && (touchCursorHidden || (transparentCursor && visible.hCursor == transparentCursor.get())) &&
			WindowFromPoint(visible.ptScreenPos)==window && GetForegroundWindow()==source)
			SetCursor(touchCursorHidden ? nullptr : gameCursor.OrArrow());
		return true;
	}
	void Finish() {
		const auto before = cancellation;
		POINT now{};
		if (pointerSession.Hovering() && nativeHoverParked && !restoring && !nativeButton && !tracking &&
			!MouseButtonHeld() && GetPhysicalCursorPos(&now) &&
			!ScalingWindow::Get().InputProjection().Contains(now) && !GameAt(now)) {
			// Windows already dispatched the move to the desktop. Retire the
			// game's hover without replaying any older cursor position.
			Cancel(true);
			return;
		}
		ObserveNativeTap();
		ObserveReturningStroke();
		ObserveReturnMovement();
		CURSORINFO parkedCursor{sizeof(parkedCursor)};
		// Magnification can mask the native image while Windows still reports
		// the shape as active. The established game hover remains usable.
		const bool keepGameHover = pointerSession.Hovering() && relay && relay->Ready() &&
			((pointerSession.IsLocal() && relay->LocalGameCursorMasked()) || (GetCursorInfo(&parkedCursor) &&
				((parkedCursor.flags & CURSOR_SUPPRESSED) || !(parkedCursor.flags & CURSOR_SHOWING) ||
					parkedCursor.hCursor == transparentCursor.get())));
		if (returning && !restoring && touchInRange && keepSoftwareCursorAtGame && pending.empty() &&
			!hover && !tracking && !nativeButton && !MouseButtonHeld() && Current() &&
			GetPhysicalCursorPos(&now) && SamePoint(now,lastNative) &&
			OpenAt(now,!keepGameHover) && (keepGameHover ? GameAt(now) : WindowFromPoint(now)==guard.get())) {
			// Keep the mapped point while the external pointer is at rest.
			// Closing its input opening would generate a false mouse leave.
			CheckCancellation(before);
			nativeHoverParked = true;
			hoverTransfer = true;
			SetCursor(nullptr);
			StopTimer();
			return;
		}
		if (restoring && issuedReturn && !SamePoint(*issuedReturn,lastVisual) && Current() &&
			GetCursorPos(&now) && SamePoint(now,*issuedReturn) && !tracking && !nativeButton) {
			const HWND target=WindowFromPoint(lastVisual);
			if (target==window || target==guard.get()) {
				ReturnPointer(lastVisual);
				Schedule(1);
				return;
			}
		}
		if (restoring && GetCursorPos(&now) && SamePoint(now,lastNative) && !SamePoint(now,lastVisual) &&
			GetTickCount64()-returnStarted < 100) { Schedule(6); return; }
		if (restoring && hasDisplayPointer && SamePoint(now,lastVisual) && GetTickCount64()-returnStarted < 100) {
			CURSORINFO state{sizeof(state)};
			if (opened && WindowFromPoint(now)==guard.get()) {
				if (!CloseGuard(true)) return;
				CheckCancellation(before);
				Schedule(6);
				return;
			}
			if (WindowFromPoint(now)==window && (!GetCursorInfo(&state) || !(state.flags & CURSOR_SHOWING) ||
				!state.hCursor || state.hCursor==transparentCursor.get())) {
				// Ending tablet hover and restoring the desktop cursor are separate
				// Windows notifications. Keep the displayed copy until both arrive.
				SetCursor(gameCursor.OrArrow());
				Schedule(6);
				return;
			}
		}
		if (returning && !restoring && touchInRange && !tracking && !nativeButton && Current() &&
			GetPhysicalCursorPos(&now) && IsNewPicturePoint(now)) {
			// A real move has already brought the cursor back onto the picture.
			// Ending touch at its previous game point would move it there again.
			lastVisual = now;
			if (hasDisplayPointer) displayedPointer.Move(now);
			restoring = true;
			ReturnPointer(now);
			Schedule(1);
			return;
		}
		if (returning && !exiting && !restoring && Current()) ReadGameCursor();
		if (!restoring && returning && Current() && GetCursorPos(&now) &&
			(SamePoint(now,lastNative) || (relativeAt && SamePoint(now,*relativeAt))) && !SamePoint(now,lastVisual)) {
			// SDL forwards GetMessagePos() for the game's WM_MOUSELEAVE to the
			// remote host. Make Windows generate that leave at the native game
			// pixel before moving the pointer back over the enlarged picture.
			if (!exiting && OpenAt(now,true) && WindowFromPoint(now) == guard.get()) {
				if (hasDisplayPointer && transparentCursor) SetCursor(transparentCursor.get());
				bool capture = false;
				if (!moonlightReceiver && ReadGameCapture(capture) && !capture &&
					WindowFromPoint(lastVisual) == guard.get()) {
					restoring = true;
					ReturnPointer(lastVisual);
					Schedule(1);
					return;
				}
				exiting = true;
				exitAcknowledged = attemptedReceiverLeave = awaitingReceiverLeave = false;
				exitStarted = GetTickCount64();
				secondLeaveSample = moonlightReceiver;
				if (moonlightReceiver) {
					TRACKMOUSEEVENT leave{sizeof(leave),TME_LEAVE,source,0};
					TrackMouseEvent(&leave);
				}
				// Distinct absolute device samples can occupy the same physical
				// desktop pixel. A video receiver must never see a neighboring pixel
				// as the last position of the old game window.
				if (!relativeAt) PositionGamePointer(now);
				Schedule(16);
				return;
			}
			bool held = false;
			const bool released = ReadGameCapture(held) && !held;
			const auto elapsed = GetTickCount64() - exitStarted;
			// A stationary hardware pointer does not have to issue a second
			// WM_POINTERUPDATE on entering a newly positioned input window.
			// Keep both coordinates covered for two desktop input ticks.
			const bool guardReady = elapsed >= 32 || (exitAcknowledged && elapsed >= 16);
			if (moonlightReceiver && relay && relay->Ready() && released && guardReady &&
				!attemptedReceiverLeave && !secondLeaveSample && WindowFromPoint(now) == guard.get()) {
				attemptedReceiverLeave = true;
				PublishRelay();
				const VnPointerRelay::DeliveryRequest leave{now, guard.get(), relay->PhysicalSequence(),
					relay->Layout(), GetTickCount64() + RelayDeliveryTimeout, WM_MOUSELEAVE};
				awaitingReceiverLeave = relay->QueueDelivery(leave);
			}
			if (awaitingReceiverLeave) {
				const auto outcome = relay->CheckDelivery();
				if (outcome == VnPointerRelay::DeliveryResult::Pending && elapsed < 235) {
					Schedule(4);
					return;
				}
				awaitingReceiverLeave = false;
			}
			// SDL can arm leave tracking while dequeuing the last native move.
			// Keep that pixel covered across the receiver's event pump as well.
			const bool settled = exiting && WindowFromPoint(now) == guard.get() && guardReady &&
				(!moonlightReceiver || (exitAcknowledged ? elapsed >= 160 : elapsed >= 192));
			if (exiting && (!settled || !released) && elapsed < (moonlightReceiver ? 240u : 160u)) {
				Schedule(12);
				return;
			}
			const HWND dest = WindowFromPoint(lastVisual);
			const bool sameOutside = IsKnownOutsidePoint(lastVisual);
			if (settled && released && (dest == guard.get() || dest == window || sameOutside)) {
				restoring = true;
				ReturnPointer(lastVisual);
				Schedule(10);
				return;
			}
		}
		CURSORINFO finalCursor{sizeof(finalCursor)};
		awaitingSystemPointer = restoring && hasDisplayPointer && GetCursorPos(&now) &&
			(WindowFromPoint(now)==guard.get() || WindowFromPoint(now)==window) &&
			(!GetCursorInfo(&finalCursor) || !(finalCursor.flags & CURSOR_SHOWING) || !finalCursor.hCursor ||
				finalCursor.hCursor==transparentCursor.get());
		const bool restoreNativeCursor = restoringSoftwareMouse && restoring && !hasDisplayPointer &&
			!touchCursorHidden && issuedReturn && SamePoint(*issuedReturn,lastVisual);
		if (!CloseGuard(awaitingSystemPointer)) return;
		CheckCancellation(before);
		// The pointer may already be stationary at the display point. Restore
		// its shape there without waiting for a later physical mouse message.
		if (restoreNativeCursor && Current() && GetPhysicalCursorPos(&now) && SamePoint(now,lastVisual) &&
			WindowFromPoint(now)==window)
			SetCursor(gameCursor.OrArrow());
		StopTimer();
		exiting = exitAcknowledged = restoring = false;
		nativeHoverParked = restoringSoftwareMouse = false;
		pointerSession.Leave();
		secondLeaveSample = false;
		returning = false;
		issuedReturn.reset();
		beforeReturn.reset();
		nativeTap.reset();
		returningStroke.reset();
		hoverTransfer = false;
		hasDisplayPointer = false;
		previousMouseSample.reset();
		outsideWindow = nullptr;
		if (localCursorRecovery) { Schedule(2); return; }
		CheckDisplayPointer();
		if (hover && pending.empty() && !tracking) SetTimer(window,HoverTimerId,1,nullptr);
	}
	void Cancel(bool preserveCursor = false) noexcept {
		if (canceling) return;
		canceling = true;
		localPressHits.Clear();
		PrepareLocalCursorRecovery();
		if (relay) relay->Publish({}, {}, nullptr, nullptr, false, std::nullopt);
		relayedInput.clear();
		relayDelivery.reset();
		relayPointerReturn.reset();
		gameCursorHover.reset();
		handoff.Reset();
		relayFinishDue = relayPressReady = localTakeoverUntil = 0;
		const bool heldByRelay = pointerSession.Pressed();
		pointerSession.Reset();
		++cancellation;
		const auto done = wil::scope_exit([this] { canceling = false; });
		StopTimer();
		wakePosted = false;
		KillTimer(window,HoverTimerId);
		try {
			POINT display{};
			if (!localCursorRecovery && !preserveCursor && returning && (touchInRange || hasDisplayPointer) && !nativeButton && !tracking &&
				Current() && GetCursorPos(&display)) {
				const HWND surface = WindowFromPoint(display);
				if (!SamePoint(display,lastNative) && (surface==window || surface==guard.get())) {
					// A new physical or streamed move already owns this pixel. Retiring
					// touch at its old game point would undo the user's movement.
					ReturnPointer(display);
				} else if (!restoring && (hasDisplayPointer || nativeHoverParked) && !relativeAt &&
					!returningStroke && SamePoint(display,lastNative)) {
					// Stop can run between the hidden native hover and its return.
					if (OpenAt(display,true) && WindowFromPoint(display)==guard.get() && WindowFromPoint(lastVisual)==guard.get()) {
						if (transparentCursor) SetCursor(transparentCursor.get());
						CURSORINFO state{sizeof(state)};
						if (GetCursorInfo(&state) && SamePoint(state.ptScreenPos,lastNative) &&
							((state.flags & CURSOR_SUPPRESSED) || state.hCursor == transparentCursor.get())) ReturnPointer(lastVisual);
					}
				}
			}
			if (!localCursorRecovery && !preserveCursor && !returning && touchInRange && Current() && GetCursorPos(&display) &&
				WindowFromPoint(display)==window) ReturnPointer(display);
			if (nativeButton && !releasingNativeButton && (!heldByRelay || (relay && relay->RelayedButtonIsDown()))) {
				POINT here{};
				GUITHREADINFO active{sizeof(active)};
				const bool known = GetGUIThreadInfo(0,&active) != FALSE;
				const bool ownedCapture = active.hwndCapture && (active.hwndCapture == guard.get() ||
					active.hwndCapture == source || IsChild(source,active.hwndCapture));
				// A drag started by the relay can retain its original capture
				// across a focus change. Release our button to that capture.
				if (known && (!active.hwndCapture || ownedCapture) && GetPhysicalCursorPos(&here) &&
					((heldByRelay && ownedCapture) || (Current() && GameAt(here)) ||
					(!active.hwndCapture && OpenAt(here,true) && WindowFromPoint(here)==guard.get()))) {
					InjectedInputMouseInfo release;
					release.MouseOptions(nativeButton->up);
					release.MouseData(nativeButton->data);
					InjectMouse({release});
					if (relay && relay->OwnsButtonPress() && !relay->RelayedButtonIsDown())
						relay->DisarmButtonRelease();
				}
			}
		} catch (const winrt::hresult_error&) {}
		catch (const InteractionCanceled&) {}
		nativeButton.reset();
		releasingNativeButton = false;
		returning = exiting = exitAcknowledged = restoring = false;
		keepSoftwareCursorAtGame = nativeHoverParked = restoringSoftwareMouse = false;
		secondLeaveSample = false;
		sdlDownAt = sdlUpAt = 0;
		buttonReleaseDue = 0;
		wheelDispatchDue = lastWheelArrival = lastHardwareWheelArrival = {};
		wheelTargetToCover.reset();
		wheelReceipts.clear();
		softwareHover.reset();
		sawClickCapture = false;
		positionSamples = 0;
		hoverTransfer = false;
		cursorWatch.Reset();
		gameCursor.Forget();
		usedMouseFallback = false;
		hasDisplayPointer = false;
		previousMouseSample.reset();
		awaitingSystemPointer = false;
		outsideWindow = nullptr;
		tracking.reset();
		issuedReturn.reset();
		beforeReturn.reset();
		nativeTap.reset();
		returningStroke.reset();
		hover.reset();
		unmarkedMove.reset();
		deliveredHover.reset();
		pending.clear();
		next = 0;
		CloseGuard();
		if (localCursorRecovery) Schedule(2);
	}
	bool Handle(HWND receiver, UINT msg, WPARAM wp, LPARAM lp) noexcept {
		if (canceling || detached || gamePointerLocked) return false;
		try { return Input(receiver,msg,wp,lp); }
		catch (const InteractionCanceled&) { return true; }
		catch (const winrt::hresult_error& e) {
			Logger::Get().ComError("Windows game pointer failed",e.code());
			Cancel();
			return true;
		}
	}
	bool Wheel(HWND receiver, UINT message, WPARAM wp, LPARAM lp) {
		INPUT_MESSAGE_SOURCE origin{};
		if (!GetCurrentInputMessageSource(&origin) || origin.deviceType != IMDT_MOUSE) return false;
		const DWORD messageTick = DWORD(GetMessageTime());
		POINT reported{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
		const bool legacy = message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL;
		if (!legacy) {
			POINTER_INFO info{};
			if (GetPointerInfo(GET_POINTERID_WPARAM(wp),&info) && info.pointerType == PT_MOUSE && info.hwndTarget == receiver) {
				if (info.pointerFlags & POINTER_FLAG_CANCELED) return true;
				reported = info.ptPixelLocation;
			}
		}
		if (!Current()) { Cancel(); return true; }
		CheckDisplayPointer();
		ObserveReturningStroke();
		unmarkedMove.reset();
		const bool stationary = returning && (SamePoint(reported,lastNative) ||
			(relativeAt && SamePoint(reported,*relativeAt)));
		const POINT at = stationary ? lastVisual : reported;
		auto& player = ScalingWindow::Get();
		const auto [picture, client, viewport] = player.InputProjection();
		const auto mapped = StreamingGeometry::MapPoint(at,picture,client,tracking.has_value());
		POINT current{};
		if (!stationary && mapped && (!returning || (GetCursorPos(&current) && SamePoint(current,at)))) {
			if (origin.originId == IMO_HARDWARE) ResumeMouseCursor(receiver,at);
			lastVisual = at;
			outsideWindow = nullptr;
			if (hasDisplayPointer) displayedPointer.Move(at);
		}
		const auto wheel = (message == WM_POINTERWHEEL || message == WM_MOUSEWHEEL) ? Mouse::Wheel : Mouse::HWheel;
		const int delta = GET_WHEEL_DELTA_WPARAM(wp);
		if (!mapped || delta == 0) return true;
		// The same native report can arrive as both pointer and legacy wheel.
		// Match the other representation once, preserving repeated real detents.
		if (wheelReceiptTick != messageTick) {
			wheelReceipts.clear();
			wheelReceiptTick = messageTick;
		}
		const auto duplicate = std::ranges::find_if(wheelReceipts, [&](const WheelReceipt& receipt) {
			return receipt.location == lp && receipt.axis == wheel && receipt.delta == delta &&
				receipt.origin == origin.originId && receipt.legacy != legacy;
		});
		if (duplicate != wheelReceipts.end()) {
			wheelReceipts.erase(duplicate);
			return true;
		}
		if (wheelReceipts.size() == MaxPending) wheelReceipts.pop_front();
		wheelReceipts.push_back({lp,wheel,delta,origin.originId,legacy});
		hover.reset();
		KillTimer(window,HoverTimerId);
		const auto arrival = std::chrono::steady_clock::now();
		if (!stationary) lastWheelArrival = arrival;
		const bool hardwareWheel = origin.originId == IMO_HARDWARE;
		if (hardwareWheel) lastHardwareWheelArrival = arrival;
		// Some games advance once per message, regardless of the delta. Keep
		// each report and reserve two slots for subsequent button actions.
		if (pending.size() < MaxPending-2) {
			Gesture action{.source=client,.picture=picture,.viewport=viewport,.points={*mapped},.release=at,
				.wheel=wheel,.wheelDelta=delta,.queuedWheelAt=arrival,.hardwareWheel=hardwareWheel};
			if (pending.Push(action)) Schedule(1);
		} else {
			// During backpressure, retain the delta only if it can join the
			// last report without changing the target, axis, or direction.
			auto& last = pending.back();
			const int sum = last.wheelDelta + delta;
			if (last.wheel == wheel && last.viewport == viewport && (last.wheelDelta > 0) == (delta > 0) &&
				sum >= INT16_MIN && sum <= INT16_MAX && SamePoint(last.release,at) &&
				EqualRect(&last.source,&client) && EqualRect(&last.picture,&picture)) {
				last.wheelDelta = sum;
			}
		}
		return true;
	}
	bool Input(HWND receiver, UINT message, WPARAM wp, LPARAM lp) {
		if (message == WM_POINTERWHEEL || message == WM_POINTERHWHEEL || message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL)
			return Wheel(receiver,message,wp,lp);
		POINTER_INFO info{};
		INPUT_MESSAGE_SOURCE origin{};
		const UINT32 id = GET_POINTERID_WPARAM(wp);
		if (message == WM_POINTERCAPTURECHANGED) {
			const auto capture = reinterpret_cast<HWND>(lp);
			if (capture && tracking && pointerId == id && receiver != capture && (capture == window || capture == guard.get()))
				return true;
			DiscardPress(id);
			return false;
		}
		if (!GetCurrentInputMessageSource(&origin) || origin.deviceType != IMDT_MOUSE ||
			!GetPointerInfo(id,&info) || info.pointerType != PT_MOUSE || info.hwndTarget != receiver) return false;
		if (exiting && receiver == guard.get() && (message == WM_POINTERUPDATE || message == WM_POINTERENTER) &&
			info.ButtonChangeType == POINTER_CHANGE_NONE) {
			if (SamePoint(info.ptPixelLocation,lastNative)) {
				exitAcknowledged = !secondLeaveSample;
				return true;
			}
		}
		if (!Current()) { Cancel(); return true; }
		CheckDisplayPointer();
		ObserveReturningStroke();
		if ((message == WM_POINTERUPDATE || message == WM_POINTERENTER) &&
			info.ButtonChangeType == POINTER_CHANGE_NONE && VnPointerRelay::IsPointerReturn(ULONG_PTR(GetMessageExtraInfo()))) {
			return true;
		}
		if (info.pointerFlags & POINTER_FLAG_CANCELED) { DiscardPress(id); return true; }
		if (pointerSession.IsLocal() && relay && relay->Ready() && info.ButtonChangeType == POINTER_CHANGE_NONE &&
			(message == WM_POINTERUPDATE || message == WM_POINTERENTER) &&
			(origin.originId == IMO_HARDWARE || (pointerSession.IsNative() && receiver == guard.get() &&
				((relayPointerReturn && relayPointerReturn->localPositionTarget &&
					SamePoint(info.ptPixelLocation, relayPointerReturn->target)) || SamePoint(info.ptPixelLocation, lastNative)))))
			return true;
		if (relay && origin.originId == IMO_HARDWARE && info.ButtonChangeType == POINTER_CHANGE_NONE &&
			(message == WM_POINTERUPDATE || message == WM_POINTERENTER) &&
			(handoff.Tracking() ||
				(relay->PhysicalSequence() != relayPhysical && relay->PhysicalEvent() == WM_MOUSEMOVE &&
					(pointerSession.Pressed() || relay->DeferredPhysicalMove() == relay->PhysicalSequence())))) {
			// The guarded native point is only a temporary location during the
			// remote drag. Keep its screen anchor until the physical move arrives.
			Schedule(1);
			return true;
		}
		if (restoring && returningStroke && info.ButtonChangeType==POINTER_CHANGE_NONE &&
			(message==WM_POINTERUPDATE || message==WM_POINTERENTER) && (SamePoint(info.ptPixelLocation,returningStroke->physical) ||
			ContinueReturningStroke(info.ptPixelLocation,info.dwTime))) return true;
		if (restoring && issuedReturn && (SamePoint(info.ptPixelLocation,*issuedReturn) || SamePoint(info.ptPixelLocation,lastNative)) &&
			info.ButtonChangeType==POINTER_CHANGE_NONE && (message==WM_POINTERUPDATE || message==WM_POINTERENTER)) return true;
		if (info.ButtonChangeType!=POINTER_CHANGE_NONE)
			unmarkedMove.reset();
		if ((message == WM_POINTERUPDATE || message == WM_POINTERENTER) && info.ButtonChangeType == POINTER_CHANGE_NONE) {
			POINT actual{};
			if (GetCursorPos(&actual) && SamePoint(actual,info.ptPixelLocation)) {
				const bool fromParkedMouse = origin.originId == IMO_HARDWARE && nativeHoverParked &&
					!tracking && pending.empty() && !SamePoint(actual,lastNative);
				if (ResumeHoverMovement(actual,true,fromParkedMouse)) return true;
			}
		}
		// A software mouse can deliberately move to the screen pixel where the
		// game's hidden cursor is parked. That report still belongs to the picture.
		const bool externalMoveAtGamePoint = nativeHoverParked && receiver == guard.get() && !advancing &&
			!tracking && pending.empty() && SamePoint(info.ptPixelLocation,lastNative) &&
			origin.originId == IMO_INJECTED && message == WM_POINTERUPDATE &&
			info.ButtonChangeType == POINTER_CHANGE_NONE && !(info.pointerFlags & POINTER_FLAG_INCONTACT);
		const bool stationaryOnGuard = returning && !restoring && !externalMoveAtGamePoint &&
			(SamePoint(info.ptPixelLocation,lastNative) || (relativeAt && SamePoint(info.ptPixelLocation,*relativeAt)));
		const POINT at = stationaryOnGuard ? lastVisual : info.ptPixelLocation;
		auto& player = ScalingWindow::Get();
		const auto [picture, client, viewport] = player.InputProjection();
		const auto mapped = StreamingGeometry::MapPoint(at,picture,client,tracking.has_value());
		POINT current{};
		const bool realPosition = !stationaryOnGuard && mapped &&
			(!returning || (GetCursorPos(&current) && SamePoint(current,at)));
		if (realPosition && (message == WM_POINTERENTER || message == WM_POINTERUPDATE || message == WM_POINTERDOWN || message == WM_POINTERUP)) {
			if (origin.originId == IMO_HARDWARE) {
				keepSoftwareCursorAtGame = nativeHoverParked = false;
				softwareHover.reset();
				ResumeMouseCursor(receiver,at);
			} else if (origin.originId == IMO_INJECTED &&
				((!returning && !touchInRange) || nativeHoverParked) && !tracking &&
				message == WM_POINTERUPDATE && info.ButtonChangeType == POINTER_CHANGE_NONE &&
				!(info.pointerFlags & POINTER_FLAG_INCONTACT) && !SamePoint(at,lastVisual)) {
				// A remote tap can include a single absolute positioning packet.
				// Restore the cursor when separate motion samples indicate hovering.
				const bool continuous = softwareHover && softwareHover->time != info.dwTime &&
					info.dwTime - softwareHover->time <= SoftwareHoverGap;
				if (!sdlMouse && touchAvailable) {
					keepSoftwareCursorAtGame = true;
					if (!touchCursorHidden) HideTouchCursor();
				} else if (continuous) ResumeMouseCursor(receiver,at);
				softwareHover = SoftwareHover{at,info.dwTime,continuous};
			}
			lastVisual = at;
			outsideWindow = nullptr;
			if (hasDisplayPointer) displayedPointer.Move(at);
		}
		const auto changed = ChangedButton(info.ButtonChangeType);
		if (message == WM_POINTERDOWN || (message == WM_POINTERUPDATE && IsDown(info.ButtonChangeType))) {
			hover.reset();
			KillTimer(window,HoverTimerId);
			if (!mapped || !changed || tracking) return true;
			const bool drawPointer = origin.originId != IMO_INJECTED;
			if (!drawPointer) HideDisplayPointer();
			tracking = Gesture{.source=client,.picture=picture,.viewport=viewport,
				.initialControl=ScalingWindow::Get().SrcTracker().InputControlAt(*mapped),.button=*changed,.points={*mapped},
				.drawPointerForTap=drawPointer};
			tracking->pressedAt = info.dwTime;
			pointerId = id;
			return true;
		}
		if (!tracking || pointerId != id) {
			// A desktop streamer can send absolute moves through a virtual mouse.
			// Wait briefly for it to settle so rapidly crossing the picture never
			// competes with the user's real cursor. Buttons use their own timestamp.
			if ((message == WM_POINTERUPDATE || message == WM_POINTERENTER) && realPosition && !(info.pointerFlags & POINTER_FLAG_INCONTACT))
				QueueHover(at,*mapped,picture,client,viewport);
			return message == WM_POINTERUPDATE || message == WM_POINTERUP;
		}
		if (!mapped || tracking->viewport != viewport || !EqualRect(&tracking->source,&client) || !EqualRect(&tracking->picture,&picture)) {
			DiscardPress(id); return true;
		}
		if (message == WM_POINTERUP || (message==WM_POINTERUPDATE && changed && !IsDown(info.ButtonChangeType))) {
			if (!changed || changed->down != tracking->button.down) return true;
			tracking->points.Append(*mapped);
			tracking->release = at;
			tracking->contactTime = info.dwTime - tracking->pressedAt;
			const bool atSoftwareHover = softwareHover && softwareHover->continuous && SamePoint(at,softwareHover->point);
			const bool hidePointer = !tracking->drawPointerForTap && tracking->button.down == Mouse::LeftDown &&
				tracking->points.size() == 1 && tracking->contactTime <= SoftwareTapDuration && !atSoftwareHover;
			// Finish the contact before a cursor change can dispatch another
			// message. Cancellation can now discard this exact tap, and a new
			// press won't be cleared on our way back.
			if (!atSoftwareHover) softwareHover.reset();
			const bool queued = pending.Push(*tracking);
			tracking.reset();
			if (hidePointer) {
				const auto before = cancellation;
				HideTouchCursor();
				CheckCancellation(before);
			}
			if (queued) Schedule(1);
		} else if (message == WM_POINTERUPDATE) {
			if (info.historyCount > 1 && !stationaryOnGuard) {
				std::array<POINTER_INFO,InputCore::ContactPath::Capacity> history;
				UINT32 count = UINT32(history.size());
				if (GetPointerInfoHistory(id,&count,history.data())) {
					// Windows lists coalesced input newest first; element zero is
					// the current point already mapped below.
					for (size_t i = std::min<size_t>(count,history.size()); i > 1; --i) {
						const auto& sample = history[i-1];
						if (sample.pointerId != id || sample.hwndTarget != receiver || sample.sourceDevice != info.sourceDevice ||
							!(sample.pointerFlags & POINTER_FLAG_INCONTACT) || (sample.pointerFlags & POINTER_FLAG_CANCELED)) continue;
						if (auto native = StreamingGeometry::MapPoint(sample.ptPixelLocation,picture,client,true)) tracking->points.Append(*native);
					}
				}
			}
			tracking->points.Append(*mapped);
		}
		return true;
	}
	void Hover() {
		if (canceling || detached) return;
		KillTimer(window,HoverTimerId);
		if (tracking || !pending.empty() || (returning && !nativeHoverParked)) return;
		const auto nowTicks = GetTickCount64();
		if (hover && nowTicks<hoverDue) { SetTimer(window,HoverTimerId,UINT(hoverDue-nowTicks),nullptr); return; }
		auto candidate = std::exchange(hover,std::nullopt);
		if (!candidate && initialHoverUntil) {
			if (GetTickCount64() > initialHoverUntil) { initialHoverUntil = 0; return; }
			POINT at{};
			bool held = false;
			if (!Current() || !GetCursorPos(&at) || WindowFromPoint(at) != window || !ReadGameCapture(held) || held) {
				SetTimer(window,HoverTimerId,60,nullptr);
				return;
			}
			auto& player = ScalingWindow::Get();
			const auto [picture, client, viewport] = player.InputProjection();
			if (auto pos = StreamingGeometry::MapPoint(at,picture,client)) {
				lastVisual = at;
				candidate = Gesture{.source=client,.picture=picture,.viewport=viewport,
					.points={*pos},.release=at,.hover=true};
			}
		}
		initialHoverUntil = 0;
		if (!candidate || !Current()) return;
		POINT now{};
		if (!GetCursorPos(&now) || !SamePoint(now,candidate->release)) return;
		const HWND hit = WindowFromPoint(now);
		if (hit != window && (!nativeHoverParked || hit != guard.get())) return;
		// Keep the screen coordinates while the cursor is over the toolbar's
		// reveal area so that the toolbar can open under it.
		if (ScalingWindow::Get().PlayerToolbarCanRevealAt(now, candidate->picture)) return;
		if (pending.empty() && pending.Push(*candidate)) Tick();
	}
	bool ContactTap(HWND receiver, UINT32 id) {
		if (canceling || detached || gamePointerLocked) return false;
		POINTER_INFO info{};
		INPUT_MESSAGE_SOURCE origin{};
		if (!GetCurrentInputMessageSource(&origin) || (origin.deviceType != IMDT_TOUCH && origin.deviceType != IMDT_PEN) ||
			!GetPointerInfo(id,&info) || (info.pointerType != PT_TOUCH && info.pointerType != PT_PEN) ||
			info.hwndTarget != receiver || !(info.pointerFlags & POINTER_FLAG_UP) ||
			(info.pointerFlags & POINTER_FLAG_CANCELED) || !Current()) return false;
		const auto [picture, client, viewport] = ScalingWindow::Get().InputProjection();
		const auto mapped = StreamingGeometry::MapPoint(info.ptPixelLocation,picture,client);
		if (!mapped || pending.size() >= MaxPending) return false;
		lastVisual = info.ptPixelLocation;
		const auto& tracker = ScalingWindow::Get().SrcTracker();
		if (!pending.Push(Gesture{.source=client,.picture=picture,.viewport=viewport,
			.initialControl=tracker.InputControlAt(*mapped),.button={Mouse::LeftDown,Mouse::LeftUp},
			.points={*mapped},.release=info.ptPixelLocation,.drawPointerForTap=false})) return false;
		Schedule(1);
		return true;
	}
	bool RelayAllowed() const noexcept {
		return touchAvailable && !moonlightReceiver && !gamePointerLocked && !canceling && !detached &&
			!localCursorRecovery && Current();
	}

	void PublishRelay() noexcept {
		if (!relay) return;
		const auto& player = ScalingWindow::Get();
		const auto projection = player.InputProjection();
		const bool receiverLeave = moonlightReceiver && !gamePointerLocked && !canceling && !detached && Current();
		const bool allowed = RelayAllowed();
		const bool parked = allowed && (touchInRange || pointerSession.IsNative()) && nativeHoverParked &&
			(pointerSession.Pressed() || (pointerSession.Hovering() && relayedInput.empty() && !relayDelivery && !nativeButton && !restoring));
		const bool directEdge = parked && pointerSession.NativeEdgeReady() && !relayPointerReturn &&
			!relayDelivery && relayedInput.empty() && pending.empty() && !tracking && !restoring &&
			!relayPressReady && !handoff.Tracking() && !touchInRange;
		// A game that owns a press keeps receiving motion through the hidden toolbar area.
		const RECT revealArea = pointerSession.Pressed() ? RECT{} : player.PlayerToolbarRevealArea(projection.picture);
		relay->Publish(projection, revealArea, guard.get(), player.VisiblePlayerToolbar(),
			receiverLeave || allowed,
			parked ? std::optional{VnPointerRelay::ParkedPosition{lastNative, lastVisual,
				pointerSession.Pressed(), directEdge ? relay->ReadTicket() : 0,
				pointerSession.SampledHover() ? deliveredHoverHit : nullptr}} : std::nullopt);
		const bool ready = relay->Ready();
		if (ready && !relayAdvertised) relayAdvertised = SetPropW(window, RelayReadyProperty, reinterpret_cast<HANDLE>(1)) != FALSE;
		if (!ready && std::exchange(relayAdvertised, false)) RemovePropW(window, RelayReadyProperty);
	}

	bool CollectRelay() {
		if (!relay) return false;
		const DWORD overflow = relay->QueueOverflow();
		VnPointerRelay::Report report;
		if (relayOverflow != overflow) {
			relayOverflow = overflow;
			Cancel();
			while (relay->Read(report)) {}
			return false;
		}
		const DWORD revision = relay->PhysicalSequence();
		const DWORD layout = relay->Layout();
		if (relayPhysical != revision || relayLayout != layout) {
			const bool physicalMove = relayPhysical != revision && relayLayout == layout &&
				relay->PhysicalEvent() == WM_MOUSEMOVE;
			relayPhysical = revision;
			relayLayout = layout;
			pointerSession.Invalidate();
			localPressHits.Clear();
			handoff.EndTracking();
			relayedInput.clear();
			gameCursorHover.reset();
			relayFinishDue = relayPressReady = 0;
			if (physicalMove && (pointerSession.Pressed() || relay->DeferredPhysicalMove() == revision))
				handoff.Begin(InputCore::MonotonicMillis());
			else if (pointerSession.Pressed()) Cancel();
		}
		while (relay->Read(report)) {
			if (report.physicalSequence != revision || report.layout != layout) continue;
			newRelayInput = true;
			if (!relayedInput.Push(report, touchPosition && touchPosition->outsideEntry)) {
				Cancel();
				while (relay->Read(report)) {}
				return false;
			}
		}
		return !relayedInput.empty() || relayDelivery.has_value() || relayPointerReturn.has_value() || handoff.Settling() ||
			handoff.Tracking();
	}

	void FinishDeferredTakeover(POINT physical, DWORD hardware) {
		relayDelivery.reset();
		hover.reset();
		KillTimer(window, HoverTimerId);
		localTakeoverUntil = GetTickCount64() + 90;
		nativeButton.reset();
		pointerSession.Reset();
		keepSoftwareCursorAtGame = nativeHoverParked = false;
		softwareHover.reset();
		restoringSoftwareMouse = restoring = true;
		beforeReturn.reset();
		issuedReturn.reset();
		lastVisual = physical;
		const auto before = cancellation;
		if (!handoff.Retire(InputCore::MonotonicMillis(), {physical, {relayLayout, relayPhysical, hardware}})) {
			Cancel(true);
			return;
		}
		POINT cursor{};
		if (transparentCursor && hardware == relay->HardwareSequence() && GetPhysicalCursorPos(&cursor) &&
			SamePoint(cursor, lastNative) && !SamePoint(physical, lastNative) && OpenAt(cursor, true) &&
			WindowFromPoint(cursor) == guard.get()) SetCursor(transparentCursor.get());
		CheckCancellation(before);
		RetireTouchDevice();
		CheckCancellation(before);
		Schedule(2);
	}

	InputCore::CursorStamp CurrentStamp() const noexcept {
		return {relay->Layout(), relay->PhysicalSequence(), relay->HardwareSequence()};
	}

	bool SettleRetiredPointer() {
		if (!handoff.Settling()) return false;
		POINT actual{};
		if (!RelayAllowed() || !GetPhysicalCursorPos(&actual)) { Cancel(true); return true; }

		const auto previous = handoff.Anchor();
		const auto now = InputCore::MonotonicMillis();
		const auto action = !relayedInput.empty() ? handoff.Incoming() :
			handoff.Observe(now, {actual, CurrentStamp()}, SamePoint(actual, lastNative),
				ScalingWindow::Get().InputProjection().Contains(previous.point));
		if (action == HandoffDecision::Correct) {
			// A late promotion can park the cursor on the retired touch pixel.
			// Keep the original ownership and expiration all the way to the hook.
			const VnPointerRelay::PointerReturn request{
				.target=previous.point, .observed=actual,
				.hardwareSequence=previous.stamp.hardware, .layout=previous.stamp.layout,
				.deadline=GetTickCount64()+RelayDeliveryTimeout, .physicalSequence=previous.stamp.physical,
				.correctionUntil=now+handoff.Remaining()};
			if (!relayPointerReturn && relay->QueuePointerReturn(request)) {
				relayPointerReturn = request;
				returnStarted = GetTickCount64();
				lastVisual = issuedReturn.emplace(previous.point);
			}
			Schedule(handoff.Delay());
			return true;
		}
		if (action == HandoffDecision::Wait) {
			Schedule(handoff.Delay());
			return true;
		}
		lastVisual = issuedReturn.emplace(actual);
		ResumeMouseCursor(guard.get(), actual);

		Finish();
		if (action != HandoffDecision::Settled || opened || returning || relayPointerReturn ||
			!RelayAllowed() || CurrentStamp() != previous.stamp || !relayedInput.empty() ||
			gameCursor.Hidden()) return true;

		CURSORINFO cursor{sizeof(cursor)};
		if (GetCursorInfo(&cursor) && SamePoint(cursor.ptScreenPos, actual) && WindowFromPoint(actual) == window &&
			((cursor.flags & CURSOR_SUPPRESSED) || !(cursor.flags & CURSOR_SHOWING) ||
			 !cursor.hCursor || cursor.hCursor == transparentCursor.get())) {
			const VnPointerRelay::PointerReturn request{.target=actual, .observed=actual,
				.hardwareSequence=previous.stamp.hardware, .layout=previous.stamp.layout,
				.deadline=GetTickCount64()+RelayDeliveryTimeout, .stationary=true,
				.physicalSequence=previous.stamp.physical};
			if (relay->QueuePointerReturn(request)) {
				relayPointerReturn = request;
				Schedule(1);
			}
		}
		return true;
	}

	bool FinishRelayTakeover() {
		if (!handoff.Tracking()) return false;
		// A move between the position read and the commit cannot give an
		// older pixel the device stamp of that newer move.
		const DWORD hardware = relay->HardwareSequence();
		POINT physical{};
		bool captured = false;
		if (!RelayAllowed() || !GetPhysicalCursorPos(&physical)) {
			Cancel();
			return true;
		}
		if (const DWORD deferred = relay->DeferredPhysicalMove(); deferred && deferred == relayPhysical) {
			if (!pointerSession.Pressed() && relay->ExitsLocalPicture(deferred) && !touchInRange) {
				// The local mouse is already the Windows pointer. Close its
				// input opening before the broker moves to the desktop.
				if (!relay->PhysicalMovePrepared(deferred)) {
					// Keep the last image until the broker has established the
					// desktop point. The broker keeps the native image masked.
					if (!CloseGuard(true)) { Schedule(1); return true; }
					relayPointerReturn.reset();
					relayDelivery.reset();
					pointerSession.Reset();
					returning = hoverTransfer = keepSoftwareCursorAtGame = nativeHoverParked = false;
					relay->PreparePhysicalMove(deferred);
				}
				if (const auto desktop = relay->CommittedPhysicalMove(deferred)) {
					const auto& player = ScalingWindow::Get();
					const RECT& picture = player.InputProjection().picture;
					const HWND toolbar = player.VisiblePlayerToolbar();
					const HWND hit = toolbar ? WindowFromPoint(physical) : nullptr;
					const bool revealsToolbar = player.PlayerToolbarCanRevealAt(physical, picture);
					const bool atDesktop = !PtInRect(&picture, physical) || SamePoint(physical, desktop->point) ||
						revealsToolbar || (toolbar && (hit == toolbar || IsChild(toolbar, hit)));
					const bool reentered = !relayedInput.empty() && relayedInput.front().localMouse;
					// Windows can finish applying a preceding game position
					// after the desktop move. Keep that cursor image masked
					// while the local image follows the confirmed desktop point.
					const auto action = handoff.Desktop(InputCore::MonotonicMillis(), atDesktop, reentered);
					if (action == HandoffDecision::Present) {
						HideDisplayPointer();
						relay->PresentDesktopPointer(deferred);
						if (revealsToolbar && !reentered) PostMessageW(window, VnPlayerToolbar::HoverMessage, 0, 0);
					} else if (hasDisplayPointer) {
						hasDisplayPointer = displayedPointer.Move(action == HandoffDecision::FollowActual ? physical : desktop->point);
					}
				}
				Schedule(1);
				return true;
			}
			if (const auto committed = relay->CommittedPhysicalMove(deferred)) {
				const bool parked = SamePoint(physical, lastNative);
				const bool stillOwned = hardware == committed->hardwareSequence;
				const auto action = handoff.Committed(InputCore::MonotonicMillis(), parked, stillOwned);
				if (action == HandoffDecision::FollowCommitted || action == HandoffDecision::FollowActual) {
					// A late touch message may have already restored the native
					// pixel. Keep the broker's observed point until newer input.
					if (relay->ExitsLocalPicture(deferred)) relay->PresentDesktopPointer(deferred);
					FinishDeferredTakeover(action == HandoffDecision::FollowCommitted ? committed->point : physical, hardware);
					return true;
				}
			}
			if (!pointerSession.Pressed() && relay->ExitsLocalPicture(deferred) && !relay->PhysicalMovePrepared(deferred)) {
				// Retire the displayed cursor and the tablet before the broker
				// publishes the physical mouse at the desktop point.
				HideDisplayPointer();
				awaitingSystemPointer = false;
				const auto before = cancellation;
				if (transparentCursor && touchInRange && SamePoint(physical, lastNative) &&
					OpenAt(physical, true) && WindowFromPoint(physical) == guard.get())
					SetCursor(transparentCursor.get());
				CheckCancellation(before);
				RetireTouchDevice();
				CheckCancellation(before);
				relay->PreparePhysicalMove(deferred);
			} else if (pointerSession.Pressed() && !relay->PhysicalMovePrepared(deferred)) {
				// A held game keeps capture while our surface masks the old pixel.
				// Retire the synthetic device before the desktop broker releases
				// the button and applies the hardware motion from the display point.
				if (transparentCursor && touchInRange && SamePoint(physical, lastNative) &&
					ReadGameCapture(captured) && captured) {
					const auto before = cancellation;
					if (OpenAt(physical, true) && WindowFromPoint(physical) == guard.get()) {
						restoringSoftwareMouse = true;
						SetCursor(transparentCursor.get());
						RetireTouchDevice();
						CheckCancellation(before);
					}
				}
				relay->PreparePhysicalMove(deferred);
			}
			Schedule(1);
			return true;
		}
		if (!pointerSession.Pressed()) {
			handoff.EndTracking();
			if (!SamePoint(physical, lastNative)) ResumeHoverMovement(physical, false, true);
			return true;
		}
		if (!nativeButton || !ReadGameCapture(captured) || !relay->OwnsButtonPress()) {
			Cancel();
			return true;
		}
		if (SamePoint(physical, lastNative)) {
			// The low-level hook observes the report before Windows applies it.
			if (handoff.HeldAtOrigin(InputCore::MonotonicMillis()) == HandoffDecision::Wait) Schedule(handoff.Delay());
			else Cancel();
			return true;
		}
		if (!captured && (!OpenAt(physical) || !GameAt(physical))) {
			Cancel();
			return true;
		}
		if (transparentCursor) SetCursor(transparentCursor.get());
		const auto button = *nativeButton;
		GameAction(physical, button.up, button.data, &button, false);
		relay->DisarmButtonRelease();
		pointerSession.Disarm();
		handoff.EndTracking();
		nativeHoverParked = true;
		relayDelivery.reset();
		if (!ResumeHoverMovement(physical, false, true)) Cancel();
		return true;
	}

	bool RestoreLocalCursorImage() noexcept {
		if (!pendingLocalCursor) return false;
		const auto state = *pendingLocalCursor;
		POINT actual{};
		if (!RelayAllowed() || state.anchor.stamp != CurrentStamp() ||
			opened || returning || touchCursorHidden ||
			tracking || !pending.empty() || !relayedInput.empty() ||
			!GetPhysicalCursorPos(&actual) || !SamePoint(actual, state.anchor.point) || WindowFromPoint(actual) != window) {
			pendingLocalCursor.reset();
			return false;
		}

		CURSORINFO cursor{sizeof(cursor)};
		if (GetCursorInfo(&cursor) && (cursor.flags & CURSOR_SHOWING) && !(cursor.flags & CURSOR_SUPPRESSED) &&
			cursor.hCursor && cursor.hCursor != transparentCursor.get()) {
			pendingLocalCursor.reset();
			return false;
		}

		const auto now = GetTickCount64();
		if (now < state.readyAt) {
			Schedule(UINT(state.readyAt - now));
			// Finishing the previous gesture would cancel this wake.
			return timerArmed || wakePosted;
		}
		pendingLocalCursor.reset();
		const auto shape = gameCursor.OrArrow();
		if (shape && displayedPointer.Show(window, shape, actual)) {
			localCursorAnchor = actual;
			awaitingSystemPointer = true;
			returnStarted = now;
		}
		return false;
	}

	bool CanReadGameCursor() const noexcept {
		return pointerSession.IsLocal() && pointerSession.Hovering() && nativeHoverParked && (touchInRange || pointerSession.IsNative()) && !restoring &&
			!tracking && !nativeButton && !pointerSession.Pressed() && !relayDelivery && pending.empty() &&
			relayedInput.empty() && !MouseButtonHeld();
	}

	void RefreshStationaryCursor() noexcept {
		if (!cursorWatch) return;
		if (!relay || !pointerSession.IsNative() || !pointerSession.Hovering() || !nativeHoverParked ||
			canceling || detached || restoring || touchInRange || !relay->LocalGameCursorMasked()) {
			cursorWatch.Reset();
			return;
		}
		const HWND target = cursorWatch.Poll(CurrentStamp(), lastNative, GetTickCount64());
		if (target && !relayPointerReturn) ReadGameCursor(false, target);
	}

	bool AdvanceGameCursorHover() noexcept {
		if (!gameCursorHover) return false;
		const auto scheduled = *gameCursorHover;
		if (!CanReadGameCursor() || scheduled.stamp != CurrentStamp()) {
			gameCursorHover.reset();
			return false;
		}
		const auto now = GetTickCount64();
		if (now < scheduled.readyAt) {
			Schedule(UINT(scheduled.readyAt - now));
			return timerArmed || wakePosted;
		}
		gameCursorHover.reset();
		POINT point{};
		if (!GetPhysicalCursorPos(&point) || !SamePoint(point, lastNative)) return false;
		const HWND target = WindowFromPoint(point);
		if (!ScalingWindow::Get().SrcTracker().OwnsInputWindow(target)) return false;
		if (pointerSession.IsNative()) cursorWatch.Observe({point, scheduled.stamp}, target, now);
		if (scheduled.goal == GameCursorHover::Goal::ReadShape) {
			// The game may have selected its own cursor before a click
			// cancelled the pending hover sample. Observe the settled shape
			// without injecting a move or authorizing direct button delivery.
			ReadGameCursor();
			return false;
		}
		const VnPointerRelay::PointerReturn request{.target=point, .observed=point,
			.hardwareSequence=scheduled.stamp.hardware, .layout=scheduled.stamp.layout, .deadline=now + 55,
			.stationary=true, .cursorSampleWindow=target};
		if (!relay->QueuePointerReturn(request)) return false;
		relayPointerReturn = request;
		gameCursorReadAt = 0;
		Schedule(1);
		return true;
	}

	bool AdvanceGameCursorRead() {
		using Result = VnPointerRelay::DeliveryResult;
		const auto request = *relayPointerReturn;
		POINT actual{};
		if (!CanReadGameCursor() ||
			request.hardwareSequence != relay->HardwareSequence() || request.layout != relay->Layout() ||
			!GetPhysicalCursorPos(&actual) || !SamePoint(actual, request.observed) ||
			WindowFromPoint(actual) != request.cursorSampleWindow) {
			relayPointerReturn.reset();
			return false;
		}

		const auto now = GetTickCount64();
		const auto result = relay->CheckPointerReturn();
		if (result == Result::Pending && now <= request.deadline) {
			Schedule(1);
			return true;
		}
		if (result == Result::Delivered) {
			// Give the game time to handle WM_SETCURSOR at the same pixel
			// while the desktop helper keeps the native image hidden.
			if (!gameCursorReadAt) gameCursorReadAt = now + 20;
			if (now < gameCursorReadAt) {
				Schedule(UINT(gameCursorReadAt - now));
				return true;
			}
			relayPointerReturn.reset();
			// This sample has passed the desktop hook at the same HWND and
			// pixel as our earlier, acknowledged native move. Never grant
			// reuse from elapsed time or cursor placement alone. The broker
			// checks the queue ticket, physical state and hit again at DOWN.
			if (request.cursorSampleWindow == deliveredHoverHit && pointerSession.ConfirmSample())
				PublishRelay();
			ReadGameCursor(true);
			// Leave the active tablet contact untouched. Windows can deliver a
			// real click here as soon as the game receives the sampled move.
		} else {
			relayPointerReturn.reset();
			return false;
		}
		return true;
	}

	// The local picture and game have independent clocks. A slow release
	// must not replay the entire mouse trail to the viewer. Only the
	// excluded cursor image can lead. Placement, hit testing, stationary
	// samples and button acknowledgements still use lastNative/lastVisual.
	std::optional<POINT> LocalImagePoint(const VnProjection& projection) const noexcept {
		const auto newest = relayedInput.LatestLocalPoint();
		if (!newest || !projection.Contains(*newest) ||
			!relay->MatchesProjection(relayedInput.front(), projection) ||
			ScalingWindow::Get().PlayerToolbarCanRevealAt(*newest, projection.picture)) return {};
		return newest;
	}

	void UpdateLocalImage() {
		if (!std::exchange(newRelayInput, false) || relayedInput.empty() || !hasDisplayPointer ||
			!pointerSession.IsNative() || !nativeHoverParked || !relay->LocalGameCursorMasked() ||
			(!relayDelivery && !pointerSession.Draining()) || !pending.empty() || tracking || restoring || !RelayAllowed()) return;
		const auto newest = LocalImagePoint(ScalingWindow::Get().InputProjection());
		if (!newest) return;
		const auto before = cancellation;
		const bool shown = displayedPointer.Move(*newest);
		CheckCancellation(before);
		hasDisplayPointer = shown;
	}

	// Retire desktop work before reading a new report. A pending delivery
	// owns the only slot. A queued report stays immutable through hit testing.
	bool AdvanceRelay() {
		if (FinishRelayTakeover() || AwaitCursorReturn() ||
			SettleRetiredPointer() || RestoreLocalCursorImage()) return true;
		UpdateLocalImage();
		if (AwaitInputReceipt() == RelayStep::Stop) return true;
		const bool canDrainTap = pointerSession.IsNative() && !pointerSession.Pressed() && !nativeButton &&
			relay->LocalGameCursorMasked();
		if (DrainRelay(canDrainTap)) return true;
		if (relayedInput.empty()) return AdvanceIdleRelay();
		if (!RelayAllowed()) {
			relayedInput.clear();
			relayFinishDue = 0;
			return false;
		}
		// Only an established native route supplies a motion prefix on the
		// same desktop packet as the press. Never fold across a handoff.
		if (canDrainTap && opened && nativeHoverParked && !touchInRange &&
			!tracking && !restoring && pending.empty() && pointerSession.Hovering()) {
			relayedInput.FoldNativeTapMotion(GetTickCount64());
		}
		const auto front = relayedInput.Peek();
		if (!front) return true;
		if (front->report.message == WM_MOUSELEAVE) {
			ConsumeRelay(*front);
			if (relayedInput.empty() && pending.empty() && !tracking && !nativeButton && !pointerSession.Pressed() && pointerSession.Hovering())
				relayFinishDue = GetTickCount64() + 1;
			if (!relayedInput.empty() || relayFinishDue) Schedule(1);
			return true;
		}
		if (!pending.empty() || tracking || restoring || (nativeButton && !pointerSession.Pressed())) return false;
		ProcessRelayReport(*front, canDrainTap);
		return true;
	}

	enum class RelayStep { Proceed, Stop };
	using RelayReceipt = VnPointerRelay::DeliveryResult;
	using Delivery = VnPointerRelay::DeliveryRequest;

	bool AwaitCursorReturn() {
		if (relayPointerReturn && relayPointerReturn->cursorSampleWindow && AdvanceGameCursorRead()) return true;
		if (!relayPointerReturn) return false;
		const auto result = relay->CheckPointerReturn();
		if (result == RelayReceipt::Pending && GetTickCount64() <= relayPointerReturn->deadline) {
			const auto until = relayPointerReturn->correctionUntil;
			if (!until || InputCore::MonotonicMillis() < until) {
				Schedule(until ? 1 : 4);
				return true;
			}
		}
		const auto request = *std::exchange(relayPointerReturn, std::nullopt);
		POINT actual{};
		const bool stillOwnsPoint = RelayAllowed() && request.layout == relay->Layout() &&
			request.hardwareSequence == relay->HardwareSequence() && GetPhysicalCursorPos(&actual) &&
			SamePoint(actual, request.observed);
		if (request.localPositionTarget) {
			if (result == RelayReceipt::Rejected && request.physicalSequence == relay->PhysicalSequence() &&
				request.layout == relay->Layout()) { Cancel(true); return true; }
		} else if (request.stationary) {
			if (stillOwnsPoint && request.physicalSequence == relay->PhysicalSequence() &&
				!opened && !returning && !touchCursorHidden && relayedInput.empty() &&
				WindowFromPoint(actual) == window) {
				if (const auto shape = gameCursor.OrArrow()) {
					SetCursor(shape);
					CURSORINFO cursor{sizeof(cursor)};
					if (!GetCursorInfo(&cursor) || (cursor.flags & CURSOR_SUPPRESSED) ||
						!(cursor.flags & CURSOR_SHOWING) || !cursor.hCursor || cursor.hCursor == transparentCursor.get()) {
						// A moving native cursor can become visible on the next report.
						// Use the local image only once the confirmed point has settled.
						pendingLocalCursor = LocalCursorRestore{
							{actual, {request.layout, request.physicalSequence, request.hardwareSequence}},
							relay->LastHardwareTime() + LocalCursorQuietTime};
					}
				}
			}
		} else if (!request.correctionUntil && stillOwnsPoint && (result == RelayReceipt::Rejected || result == RelayReceipt::Pending)) {
			InjectMouse({Packet(request.target, Mouse::None)});
		}
		return false;
	}

	RelayStep AwaitInputReceipt() {
		if (!relayDelivery) return RelayStep::Proceed;
		const auto result = relay->CheckDelivery();
		// The helper signals its event on completion. A timer is the
		// watchdog, never a self-posting loop while a worker is busy.
		// Expiry makes the helper reject a stale hover. It does not
		// return the delivery slot. Never replace the pending move with a
		// button or inject a second move from inside that button's path.
		if (result == RelayReceipt::Pending && GetTickCount64() <= relayDelivery->AcknowledgeBy()) { Schedule(4); return RelayStep::Stop; }
		const auto request = *std::exchange(relayDelivery, std::nullopt);
		if (request.Press()) return AcceptPress(request, result);
		if (request.Release()) return AcceptRelease(request, result);
		AcceptHover(request, result);
		return RelayStep::Proceed;
	}

	RelayStep AcceptPress(const Delivery& request, RelayReceipt result) {
		if (result == RelayReceipt::Withdrawn && nativeButton && !relay->OwnsButtonPress() &&
			relay->LocalGameCursorMasked() && request.layout == relay->Layout() &&
			request.physicalSequence == relay->PhysicalSequence() && RelayAllowed() &&
			relayedInput.WithdrawRelease(request) && pointerSession.ConfirmWithdrawal()) {
			nativeButton.reset();
			relayPressReady = 0;
			relayFinishDue = GetTickCount64() + 8;
			PublishRelay();
			Schedule(1);
			return RelayStep::Stop;
		}
		if (result != RelayReceipt::Delivered || (pointerSession.AwaitingPress() && !pointerSession.ConfirmPress())) {
			// A timed-out press may still be accepted by Windows.
			// End this gesture rather than issuing a second press.
			Cancel();
			return RelayStep::Stop;
		}
		return RelayStep::Proceed;
	}

	RelayStep AcceptRelease(const Delivery& request, RelayReceipt result) {
		if (result != RelayReceipt::Delivered) { Cancel(); return RelayStep::Stop; }
		if (pointerSession.AwaitingRelease()) {
			// Windows has applied the up. Drop the release obligation now,
			// even if the target has not yet left its release handler.
			nativeButton.reset();
			bool captured = false;
			if (pointerSession.IsLocal() && !ReadGameCapture(captured)) { Cancel(); return RelayStep::Stop; }
			if (!pointerSession.ConfirmRelease(captured, InputCore::MonotonicMillis())) { Cancel(); return RelayStep::Stop; }
			// An immediate click may inherit a stale or empty image. Verify
			// only a missing image with a stationary mouse packet. Otherwise
			// sample passively after the receiver has had a turn.
			if (pointerSession.IsNative() && request.unroutedHardwareSequence &&
				request.hardwareSequence == relay->HardwareSequence() && request.layout == relay->Layout()) {
				const auto goal = hasDisplayPointer ? GameCursorHover::Goal::ReadShape : GameCursorHover::Goal::VerifyMotion;
				gameCursorHover = GameCursorHover{{request.layout, request.physicalSequence, request.hardwareSequence},
					GetTickCount64() + GameCursorQuietTime, goal};
			}
			releaseProgress.Arm(nullptr, 0);
			if (pointerSession.IsNative() && !request.originalRelease &&
				request.hit && request.unroutedHardwareSequence && request.layout == relay->Layout()) {
				const auto& tracker = ScalingWindow::Get().SrcTracker();
				DWORD targetPid = 0;
				const DWORD queue = GetWindowThreadProcessId(request.hit, &targetPid);
				if (queue && targetPid == pid && (queue == thread || queue == tracker.InputViewportThread()) &&
					tracker.OwnsInputWindow(request.hit))
					releaseProgress.Arm(request.hit, queue);
			}
		} else if (!relay->OwnsButtonPress()) {
			nativeButton.reset();
		}
		return RelayStep::Proceed;
	}

	void AcceptHover(const Delivery& request, RelayReceipt result) {
		if (result == RelayReceipt::Delivered && request.hit && request.unroutedHardwareSequence &&
			gameCursorHover && request.hardwareSequence == gameCursorHover->stamp.hardware &&
			request.hardwareSequence == relay->HardwareSequence() && request.layout == relay->Layout() &&
			request.physicalSequence == relay->PhysicalSequence() && SamePoint(request.position, lastNative) &&
			SamePoint(request.visual, lastVisual) && pointerSession.ConfirmMotion()) {
			deliveredHoverHit = request.hit;
		}
		POINT current{};
		if (result == RelayReceipt::Rejected && RelayAllowed() &&
			request.layout == relay->Layout() && request.physicalSequence == relay->PhysicalSequence() &&
			GetPhysicalCursorPos(&current) && SamePoint(current, request.position) &&
			WindowFromPoint(current) == request.hit && GameAt(current))
			InjectMouse({MouseAtCursor(Mouse::Move | Mouse::MoveNoCoalesce)});
	}

	bool DrainRelay(bool canDrainTap) {
		// Cancellation and cursor handoff can retire our local request
		// before the helper has invalidated it. Wait for that slot, not for
		// another mouse movement, before taking ownership of the next edge.
		if (canDrainTap && relayedInput.DiscardExpiredTap(GetTickCount64())) {
			relayPressReady = 0;
			Schedule(1);
			return true;
		}
		if (!relayedInput.empty() && relay->CheckDelivery() == RelayReceipt::Pending) {
			if (GetTickCount64() > relayedInput.FrontTiming(canDrainTap).deadline) Cancel();
			else Schedule(4);
			return true;
		}
		if (pointerSession.Draining()) {
			bool captured = false;
			if (!ReadGameCapture(captured)) { Cancel(); return true; }
			const auto now = InputCore::MonotonicMillis();
			const auto depth = captured ? 0u : relayedInput.DrainPressure(GetTickCount64());
			const auto wait = captured ? InputCore::ReleaseWait::Skip :
				pointerSession.Progress(now, depth, releaseProgress.PreviousReply());
			if (!releaseProgress.Pending(wait)) pointerSession.Observe(captured, now, depth);
			if (pointerSession.Draining()) {
				// Publish a fresh idle ticket after a stationary release. New
				// input wakes the relay immediately, independent of this timer.
				Schedule(relayedInput.empty() && pointerSession.IsNative() ? 8 : 2);
				return true;
			}
			if (relayedInput.empty() && pointerSession.IsNative()) PublishRelay();
		}
		return false;
	}

	bool AdvanceIdleRelay() {
		if (pointerSession.IsNative() && pointerSession.Hovering() && !pointerSession.Pressed() && pending.empty() && !tracking) {
			relayFinishDue = 0;
			AdvanceGameCursorHover();
			return true;
		}
		if (!relayFinishDue) return AdvanceGameCursorHover();
		const auto now = GetTickCount64();
		if (now < relayFinishDue) {
			Schedule(UINT(relayFinishDue - now));
			return true;
		}
		relayFinishDue = 0;
		if (!pointerSession.Pressed()) {
			if (pointerSession.IsLocal()) ReadGameCursor();
			Finish();
			AdvanceGameCursorHover();
		} else {
			// A game with mouse capture keeps receiving its drag even if the
			// input surface briefly covers the parked pixel. The surface
			// owns the transparent cursor while the physical mouse takes over.
			POINT parked{};
			if (touchInRange && relay->PhysicalSequence() == relayPhysical &&
				GetPhysicalCursorPos(&parked) && SamePoint(parked, lastNative) && GameAt(parked)) {
				bool captured = false;
				if (transparentCursor && ReadGameCapture(captured) && captured &&
					OpenAt(parked, true) && WindowFromPoint(parked) == guard.get()) {
					SetCursor(transparentCursor.get());
				} else {
					SetCursor(nullptr);
				}
			}
		}
		return true;
	}

	// One report keeps its projection and device ownership across the
	// placement and hit checks. No Windows call stores a reference to it.
	using PendingReport = InputCore::ReportInbox::Pending;
	using RelayAction = InputCore::RelayIntent::Kind;
	struct RelayPoint {
		const PendingReport& pending;
		const VnProjection& projection;
		POINT at;
		POINT current;
		bool wasNative;
		InputCore::RelayIntent intent;
	};
	struct RelayHit {
		HWND target;
		bool captured;
		bool sameNativePoint;
		bool moveWithPacket;
	};

	[[noreturn]] void AbandonRelayReport() {
		if (!relayedInput.empty()) Schedule(1);
		throw InteractionCanceled{};
	}

	void ConsumeRelay(const PendingReport& front, std::optional<uint32_t> release = {}) {
		if (!relayedInput.Consume(front, release)) AbandonRelayReport();
	}

	void ProcessRelayReport(const PendingReport& front, bool canDrainTap) {
		gameCursorHover.reset();
		const auto& player = ScalingWindow::Get();
		const auto projection = player.InputProjection();
		const auto& view = projection.picture;
		// Keep movement ahead of a same-pixel button. The coordinates
		// describe intent, not a native position acknowledged by Windows.
		const auto& report = front.report;
		// Do not reinterpret queued coordinates using a later window layout.
		if (!relay->MatchesProjection(report, projection)) {
			Cancel();
			return;
		}
		const auto coordinate = projection.ToGame(report.position, pointerSession.Pressed());
		if (!coordinate || (!pointerSession.Pressed() && player.PlayerToolbarCanRevealAt(report.position, view))) {
			ConsumeRelay(front);
			if (!relayedInput.empty()) Schedule(1);
			return;
		}
		const auto at = *coordinate;
		POINT current{};
		if (!GetPhysicalCursorPos(&current)) { Cancel(); return; }
		const bool previousLocal = pointerSession.IsLocal();
		const bool wasNative = pointerSession.IsNative();
		if (!SelectRelayOwner(report, projection, wasNative, previousLocal)) return;
		if (!relayedInput.Current(front)) AbandonRelayReport();
		const DWORD held = nativeButton && pointerSession.Pressed() ?
			DWORD(MAKELONG(ButtonMessage(nativeButton->down), nativeButton->data)) : 0;
		const auto intent = InputCore::RelayIntent::Classify(report, held);
		if (intent.kind == RelayAction::Invalid) { Cancel(); return; }
		const RelayPoint point{front, projection, at, current, wasNative, intent};
		// A complete local tap can outlive a short consumer stall. An
		// unpaired edge, drag, touch or ownership transition cannot.
		const auto timing = relayedInput.FrontTiming(intent.StartsPress() && canDrainTap && previousLocal && pointerSession.IsNative());
		if (intent.kind == RelayAction::Press && timing.Expired(GetTickCount64())) {
			// A stale press can outlive the user's release. Do not turn it into a drag.
			ConsumeRelay(front, timing.pairedRelease);
			relayPressReady = 0;
			if (!relayedInput.empty() || relayFinishDue) Schedule(1);
			return;
		}
		if (intent.kind == RelayAction::OriginalPress) {
			AdoptOriginalPress(point);
			return;
		}
		if (auto hit = PrepareRelayHit(point)) {
			CommitRelayPoint(point, *hit);
			SubmitRelayInput(point, *hit, timing);
		}
	}

	bool SelectRelayOwner(const VnPointerRelay::Report& report, const VnProjection& projection, bool wasNative, bool previousLocal) {
		const bool useNative = report.localMouse &&
			(wasNative || (!pointerSession.Pressed() && relay->LocalGameCursorMasked()));
		if (!pointerSession.Select(report.localMouse, useNative)) {
			Cancel();
			return false;
		}
		if (report.localMouse) {
			if (useNative && !wasNative && (touchCursorHidden || touchInRange))
				gameCursor.ResumeMouse(GetTickCount64());
			touchCursorHidden = false;
			softwareHover.reset();
			const auto at = useNative && wasNative && relay->LocalGameCursorMasked() ?
				LocalImagePoint(projection).value_or(report.position) : report.position;
			// A continuous sweep may never reach the stationary sample.
			// Observe only the last native game pixel, paint at the newest
			// visual point, and leave all delivery and hover state untouched.
			const bool changed = wasNative && useNative && report.message == WM_MOUSEMOVE &&
				pointerSession.Hovering() && !pointerSession.Pressed() && !nativeButton && nativeHoverParked &&
				!restoring && !tracking && !touchInRange && !relayDelivery && !relayPointerReturn &&
				relay->LocalGameCursorMasked() && cursorWatch.Moving(GetTickCount64()) &&
				RelayAllowed() && CopyGameCursor(false);
			if (changed || !previousLocal || (!hasDisplayPointer && !gameCursor.Hidden())) {
				const auto shape = gameCursor.OrArrow();
				// A game can hide its cursor mid-sweep. A null shape must
				// reach Show once to remove any previously visible copy.
				hasDisplayPointer = displayedPointer.Show(window, shape, at) && shape;
			} else if (hasDisplayPointer) {
				hasDisplayPointer = displayedPointer.Move(at);
			}
		} else if (previousLocal) {
			gameCursor.EndObservation();
			localPressHits.Clear();
			HideTouchCursor();
		}
		if (useNative && !wasNative) {
			const auto before = cancellation;
			RetireTouchDevice();
			CheckCancellation(before);
		}
		return true;
	}

	void AdoptOriginalPress(const RelayPoint& point) {
		if (!relay->OwnsButtonPress() || !SamePoint(point.at, lastNative) || !SamePoint(point.current, point.at)) {
			Cancel();
			return;
		}
		ConsumeRelay(point.pending);
		relayPressReady = 0;
		if (!pointerSession.BeginPress(!point.pending.report.localMouse) || !pointerSession.ConfirmPress()) {
			Cancel();
			return;
		}
		if (point.pending.report.localMouse) localPressHits.Remember(point.at, GetTickCount64() + PressHitLifetime);
		nativeButton = NativeButton(*point.intent.button);
		relayFinishDue = GetTickCount64() + 8;
		PublishRelay();
		Schedule(relayedInput.empty() ? 8 : 1);
	}

	void PlaceNativeCursor(const RelayPoint& point) {
		const auto& report = point.pending.report;
		const POINT at = point.at;
		// Position directly over a verified game pixel when the local
		// cursor is already masked. Closing the old hit and then opening
		// the new one in separate commits also hides movement from the game.
		const bool placeOnGame = report.localMouse && point.wasNative && opened && point.projection.Contains(at);
		if (!OpenAt(at, !placeOnGame, false, report.localMouse) || !RelayAllowed()) { Cancel(true); return; }
		const HWND target = WindowFromPoint(at);
		if ((placeOnGame || target != guard.get()) && !ScalingWindow::Get().SrcTracker().OwnsInputWindow(target)) {
			Cancel(true);
			return;
		}
		if (!relayedInput.Current(point.pending)) AbandonRelayReport();
		PublishRelay();
		if (!relayedInput.Current(point.pending)) AbandonRelayReport();
		const VnPointerRelay::PointerReturn request{.target=at, .observed=point.current, .layout=report.layout,
			.deadline=GetTickCount64() + RelayDeliveryTimeout, .localPositionTarget=target,
			.physicalSequence=report.physicalSequence};
		if (relay->QueuePointerReturn(request)) relayPointerReturn = request;
		Schedule(1);
	}

	bool PlaceTouchCursor(const RelayPoint& point) {
		const auto& report = point.pending.report;
		const POINT at = point.at, current = point.current;
		std::optional<TouchPosition::OutsideEntry> entering;
		if (report.message == WM_MOUSEMOVE && !nativeButton && !SamePoint(current, at) && !point.projection.Contains(current) &&
			(!touchPosition || !touchPosition->outsideEntry)) {
			const HWND origin = WindowFromPoint(current);
			const DWORD originThread = GetWindowThreadProcessId(origin, nullptr);
			entering = TouchPosition::OutsideEntry{current, origin, originThread, relay->HardwareSequence(),
				report.physicalSequence, report.layout, report.localMouse};
			if (!originThread || !OutsideEntryCurrent(*entering)) { Cancel(); return false; }
			RetireTouchDevice();
			POINT observed{};
			if (!RelayAllowed() || !OutsideEntryCurrent(*entering) || !GetPhysicalCursorPos(&observed) ||
				!SamePoint(observed, current) || WindowFromPoint(current) != origin) {
				Cancel();
				return false;
			}
		}
		if (!touchInRange || parkedTouch || entering) {
			if (!OpenAt(at, true) || WindowFromPoint(at) != guard.get()) { Cancel(); return false; }
			if (entering && !OutsideEntryCurrent(*entering)) { Cancel(); return false; }
			if (!relayedInput.Current(point.pending)) AbandonRelayReport();
			if (!report.localMouse) HideTouchCursor();
			if (transparentCursor) SetCursor(transparentCursor.get());
			lastNative = at;
			returning = true;
			if (entering)
				touchPosition = TouchPosition{.point=at,.since=GetTickCount64(),.outsideEntry=entering};
			StartTouchHover(current, at);
		}
		const auto route = report.message == WM_MOUSEMOVE ? PointerPosition::RelayedHover : PointerPosition::BehindGuard;
		return ConfirmTouchPosition(at, report.position, route);
	}

	std::optional<RelayHit> PrepareRelayHit(const RelayPoint& point) {
		const auto& report = point.pending.report;
		const auto& projection = point.projection;
		const POINT at = point.at, current = point.current;
		const bool down = point.intent.kind == RelayAction::Press;
		const bool ownedRelease = point.intent.EndsPress();
		bool captured = false;
		// The last mapped drag motion already established this native pixel.
		// When the game still captures input, an up should use the same point
		// without inserting a fresh tablet reposition ahead of the release.
		const bool originalRelease = ownedRelease && report.originalButton;
		const bool sameNativePoint = SamePoint(at, current) && SamePoint(at, lastNative);
		const bool settledRelease = ownedRelease && sameNativePoint && (touchInRange || pointerSession.IsNative()) &&
			!parkedTouch && ReadGameCapture(captured) && captured;
		const bool settledPress = down && sameNativePoint && (touchInRange || pointerSession.IsNative()) && !parkedTouch && GameAt(at);
		const auto before = cancellation;
		// Moving to a pixel with SetPhysicalCursorPos before sending a
		// move+edge packet can leave the game with its previous WM_MOUSEMOVE.
		// Keep real movement in the same native stream as its button edge.
		// After a remote hover the same masked game pixel is still
		// under the real pointer. Deliver the first local move once.
		// Placing a separate guard in between can race a hardware
		// report and leave the game with a stale hover. A press,
		// wheel or recovery never establishes this handoff.
		const bool continuingHover = point.intent.kind == RelayAction::Motion && nativeHoverParked &&
			returning && !restoring && !nativeButton && !tracking && !touchInRange &&
			SamePoint(current, lastNative) && projection.Contains(current);
		const bool moveWithPacket = (point.wasNative || continuingHover) && pointerSession.IsNative() &&
			report.localMouse && opened && !SamePoint(at, current) && projection.Contains(at) &&
			point.intent.CanCarryMotion() && relay->LocalGameCursorMasked();
		if (pointerSession.IsNative() && !originalRelease && !SamePoint(at, current) && !moveWithPacket) {
			PlaceNativeCursor(point);
			return {};
		}
		if (!pointerSession.IsNative() && !originalRelease && !settledRelease && !PlaceTouchCursor(point))
			return {};

		bool adjacent = false;
		if (down && !nativeButton && !pointerSession.IsNative()) {
			const RECT& sourceRect = projection.source;
			const POINT neighboringPixels[] = {
				{at.x - 1, at.y - 1}, {at.x + 1, at.y - 1}, {at.x - 1, at.y + 1}, {at.x + 1, at.y + 1}
			};
			const HWND control = StreamingInput::ClientTargetAt(source, at);
			adjacent = control && std::all_of(std::begin(neighboringPixels), std::end(neighboringPixels), [&](POINT pixel) {
				return PtInRect(&sourceRect, pixel) && StreamingInput::ClientTargetAt(source, pixel) == control;
			});
		}
		if (!originalRelease && ((!settledRelease && !OpenAt(at, false, adjacent, report.localMouse && pointerSession.IsNative())) ||
			!Current(&captured))) { Cancel(); return {}; }
		const HWND hit = WindowFromPoint(at);
		if (!originalRelease && !ScalingWindow::Get().SrcTracker().OwnsInputWindow(hit) &&
			!(settledRelease && hit == guard.get())) { Cancel(); return {}; }
		CheckCancellation(before);
		// The local native route sends an exact move and press together, after
		// confirming both the target and the physical position. Only tablet
		// promotion needs a separate settling interval.
		const bool nativePacket = report.localMouse && pointerSession.IsNative();
		if (down && !settledPress && !nativePacket) {
			const auto now = GetTickCount64();
			if (!relayPressReady) relayPressReady = now + 12;
			if (now < relayPressReady) {
				Schedule(UINT(relayPressReady - now));
				return {};
			}
		}
		return RelayHit{hit, captured, sameNativePoint, moveWithPacket};
	}

	void CommitRelayPoint(const RelayPoint& point, const RelayHit& hit) {
		const auto& report = point.pending.report;
		relayPressReady = 0;
		ConsumeRelay(point.pending);
		lastVisual = report.position;
		lastNative = point.at;
		hover.reset();
		deliveredHover = point.at;
		hoverViewport = point.projection.viewport;
		returning = hoverTransfer = keepSoftwareCursorAtGame = nativeHoverParked = true;
		// Arrival revokes both kinds of native reuse. The first press travels
		// with its move unless a separate stationary sample has completed.
		if (report.message == WM_MOUSEMOVE || !hit.sameNativePoint || !pointerSession.Hovering())
			pointerSession.Arrive();
		relayFinishDue = GetTickCount64() + 8;
		// Shape-only reads start after the normal local hover has settled.
		// Button and wheel reports never start a probe.
		if (report.localMouse && report.message == WM_MOUSEMOVE && !pointerSession.Pressed())
			gameCursorHover = GameCursorHover{CurrentStamp(), relay->LastHardwareTime() + GameCursorQuietTime};
	}

	void SubmitRelayInput(const RelayPoint& point, const RelayHit& hit, InputCore::ReportInbox::Timing timing) {
		const auto& event = point.pending.report;
		switch (point.intent.kind) {
		case RelayAction::Press:
			if (!pointerSession.BeginPress(hit.captured)) { Cancel(); return; }
			nativeButton = NativeButton(*point.intent.button);
			break;
		case RelayAction::OriginalRelease:
		case RelayAction::Release:
			if (!pointerSession.BeginRelease(hit.captured)) { Cancel(); return; }
			break;
		case RelayAction::Wheel:
			InjectMouse({MouseAtCursor(event.message == WM_MOUSEWHEEL ? Mouse::Wheel : Mouse::HWheel,
				uint32_t(int(GET_WHEEL_DELTA_WPARAM(event.data))))});
			break;
		case RelayAction::Motion:
		case RelayAction::Ignore:
			break;
		default:
			// Original presses end at AdoptOriginalPress and never reach this path.
			Cancel();
			return;
		}
		const bool press = point.intent.kind == RelayAction::Press;
		if (press || point.intent.EndsPress() || point.intent.kind == RelayAction::Motion) {
			if (!QueueRelayDelivery(point, hit, timing)) { Cancel(); return; }
		}
		if (!press && pointerSession.Pressed()) PublishRelay();
		Schedule(relayedInput.empty() ? 8 : 1);
	}

	bool QueueRelayDelivery(const RelayPoint& point, const RelayHit& hit, InputCore::ReportInbox::Timing timing) {
		const auto& report = point.pending.report;
		const bool press = point.intent.kind == RelayAction::Press;
		const bool motion = point.intent.kind == RelayAction::Motion;
		const auto now = GetTickCount64();
		// A release can wait for a native hook, a move has only a short lease.
		const auto deadline = press ? std::min(timing.deadline, now + VnPointerRelay::LocalMaxPressAge) :
			now + (motion ? RelayDeliveryTimeout : VnPointerRelay::MaxPressAge);
		Delivery request{
			.position = point.at, .hit = hit.target, .physicalSequence = report.physicalSequence,
			.layout = report.layout, .deadline = deadline, .message = report.message,
			.buttonData = WORD(motion ? 0 : point.intent.button->data), .originalRelease = point.intent.kind == RelayAction::OriginalRelease,
			.visual = report.position, .hardwareSequence = relay->HardwareSequence()
		};
		// Withheld local reports queued behind a verified original up do
		// not change Windows state. Unrouted hardware still invalidates it.
		if (request.originalRelease || (report.localMouse && (!motion || pointerSession.IsNative())))
			request.unroutedHardwareSequence = report.unroutedHardwareSequence;
		if (press) request.pairedRelease = timing.pairedRelease;
		if (hit.moveWithPacket) request.moveFrom = point.current;

		// Publish the pressed view before waking the broker. A pending press
		// cannot advertise a direct hardware release.
		if (press) {
			const auto before = cancellation;
			PublishRelay();
			CheckCancellation(before);
		}
		if (!relay->QueueDelivery(request)) {
			// Only a plain move can be retried at the current pixel.
			if (!motion || hit.moveWithPacket) return false;
			InjectMouse({MouseAtCursor(Mouse::Move | Mouse::MoveNoCoalesce)});
			return true;
		}
		if (press && report.localMouse && pointerSession.IsNative())
			localPressHits.Remember(point.at, GetTickCount64() + PressHitLifetime);
		relayDelivery = request;
		return true;
	}

	bool ReadyForGesture() {
		if (wheelTargetToCover) {
			const auto target = *wheelTargetToCover;
			const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(target.coverAt-std::chrono::steady_clock::now());
			CURSORINFO cursor{sizeof(cursor)};
			if (remaining.count() > 0 && GetCursorInfo(&cursor) && SamePoint(cursor.ptScreenPos,target.point) &&
				(cursor.flags & CURSOR_SUPPRESSED)) {
				Schedule(UINT(std::clamp<int64_t>(remaining.count(),2,4)));
				return false;
			}
			wheelTargetToCover.reset();
			if (!CoverWheelTarget(target.point)) { Cancel(); return false; }
			if (DeferWheelUntil(wheelDispatchDue)) return false;
		}
		// Another wake can precede the timer after the last detent. Keep the
		// native point through the game's window-message read interval.
		if (pending.empty() && returning && !restoring && !exiting && DeferWheelUntil(wheelDispatchDue)) return false;
		if (!pending.empty() && pending.front().hover && (tracking || pending.size() > 1)) {
			// A button or wheel has its own target. Finishing the old hover
			// first would let its deferred move replace that target in games
			// which cache the most recent mouse position.
			pending.pop_front();
			positionSamples = 0;
			touchPosition.reset();
		}
		if (!pending.empty() && pending.front().sdlMouseSample) {
			auto sample = pending.Begin();
			if (!AdvanceSdlMouseSample(sample.Get()) || !sample.Current()) return false;
		}
		if (awaitingSystemPointer && pending.empty() && !returning) { CheckDisplayPointer(); return false; }
		if (secondLeaveSample) {
			POINT at{};
			secondLeaveSample = false;
			if (GetCursorPos(&at) && SamePoint(at,lastNative) && WindowFromPoint(at) == guard.get()) {
				PositionGamePointer(lastNative,SecondMouseSample);
				TRACKMOUSEEVENT leave{sizeof(leave),TME_LEAVE,source,0};
				TrackMouseEvent(&leave);
				Schedule(16);
				return false;
			}
		}
		ObserveDisplayMovement();
		ObservePointerBetweenPackets();
		if (unmarkedMove) {
			if (std::chrono::steady_clock::now() < unmarkedMove->until) { Schedule(6); return false; }
			unmarkedMove.reset();
		}
		if (const auto now = GetTickCount64(); now < buttonReleaseDue) {
			Schedule(UINT(buttonReleaseDue-now));
			return false;
		}
		if (sdlUpAt) {
			bool held = false;
			const auto elapsed = GetTickCount64() - sdlUpAt;
			if (elapsed < 160 && ReadGameCapture(held) && (held || (!sawClickCapture && elapsed < 65))) {
				// Keep the native click point reachable while SDL dequeues the up.
				Schedule(10);
				return false;
			}
			sdlUpAt = 0;
		}
		if (tracking && opened && !nativeButton) {
			// While the user holds a second physical press, Windows already
			// considers that button down. Sending the first native down now would
			// leave the game with only an up. The genuine release wakes us again.
			positionSamples = 0;
			return false;
		}
		if (sdlMouse && pending.empty() && returning && !exiting && !restoring && hover &&
			SamePoint(hover->release,lastVisual)) {
			bool held = false;
			if (ReadGameCapture(held) && !held) {
				// A new physical move arrived during the click. Deliver the latest
				// mapped hover before returning the desktop cursor to its display pixel.
				if (!hover || !pending.empty() || !pending.Push(*hover)) return false;
				hover.reset();
				KillTimer(window,HoverTimerId);
			}
		}
		if (pending.empty() || exiting || restoring) {
			Finish();
			if (!returning && !pending.empty()) Schedule(1);
			return false;
		}
		exiting = exitAcknowledged = false;
		return true;
	}

	// A point stays local to this tick. A reentrant cancel can invalidate
	// the turn but cannot mutate its coordinates or free a referenced path.
	struct GesturePoint {
		Gestures::Turn& action;
		POINT at;
		size_t last;
	};

	// Snapshot only after the pointer image has been selected. That step
	// may enter or leave touch range.
	struct GestureRoute {
		bool guardedTouch;
		bool legacySdl;
		bool wheel;

		bool GuardedWheel() const noexcept { return guardedTouch && wheel; }
	};

	bool WheelReady(Gestures::Turn& action, POINT at, bool& sdlWheelPrimed) {
		if (sdlMouse && positionSamples && touchInRange && !moonlightReceiver) {
			POINT physical{};
			sdlWheelPrimed = GetPhysicalCursorPos(&physical) && SamePoint(physical,at) && GameAt(at);
			if (!sdlWheelPrimed) {
				positionSamples = 0;
				if (!OpenAt(at,true) || WindowFromPoint(at)!=guard.get() || !Current()) { Cancel(); return false; }
			}
		}
		auto due = wheelDispatchDue;
		if (!sdlWheelPrimed && touchAvailable) {
			// Absolute mice can repeat their screen point on the release which
			// follows a wheel report. Give the guard a short window to collect
			// a burst while bounding the delay of the oldest action.
			const auto quietUntil = action->hardwareWheel ? lastHardwareWheelArrival+FirstPhysicalWheelQuiet :
				lastWheelArrival+InjectedWheelQuiet;
			const auto limit = action->hardwareWheel ? FirstPhysicalWheelWaitLimit : InjectedWheelWaitLimit;
			due = std::max(due, std::min(quietUntil,action->queuedWheelAt+limit));
		}
		if (action->wheelAwaitedDevice || (action->hardwareWheel && !SamePoint(action->release,lastVisual))) {
			// Keep the recorded target of each detent while the same device
			// continues moving the pointer to a newer visible location.
			const auto quietUntil = action->hardwareWheel ? lastHardwareWheelArrival+PhysicalWheelQuiet :
				lastWheelArrival+InjectedWheelQuiet;
			const auto limit = action->hardwareWheel ? PhysicalWheelWaitLimit : InjectedWheelWaitLimit;
			due = std::max(due, std::min(quietUntil,action->queuedWheelAt+limit));
		}
		if (DeferWheelUntil(due)) {
			if (!sdlWheelPrimed) {
				// A new report can defer a transfer that was already starting.
				// Time waiting for the device is outside the native-position
				// and cursor-suppression timeouts for the next attempt.
				touchPosition.reset();
				action->wheelSuppressionStarted = {};
				action->wheelCursorRenewed = false;
			}
			return false;
		}
		return true;
	}

	bool PriorPositionSettled(const GesturePoint& point) {
		auto& [action, at, last] = point;
		if (sdlDownAt && nativeButton && next == last) {
			bool held = false;
			if (ReadGameCapture(held)) sawClickCapture = held;
			if (!sawClickCapture && GetTickCount64() - sdlDownAt < 65) {
				Schedule(10);
				return false;
			}
		}
		POINT currentPoint{};
		if (action->hover && !sdlMouse && positionSamples) {
			if (!GetCursorPos(&currentPoint) || !SamePoint(currentPoint,at)) {
				if (touchInRange && !ConfirmTouchPosition(at,action->release)) return false;
				if (GetTickCount64()-positionStarted < PositionTimeout) { Schedule(6); return false; }
				deliveredHover.reset();
			} else {
				deliveredHover = at;
				hoverViewport = action->viewport;
			}
			action.Consume();
			positionSamples = 0;
			usedMouseFallback = false;
			Finish();
			return false;
		}
		if (positionSamples && !nativeButton && !next && !touchInRange &&
			(!GetCursorPos(&currentPoint) || !SamePoint(currentPoint,at))) {
			if (GetTickCount64()-positionStarted >= PositionTimeout) { Cancel(); return false; }
			if (!action->hover && !action->nativePositionRetried && GetPhysicalCursorPos(&currentPoint) &&
				SamePoint(currentPoint,lastVisual) && IsNewPicturePoint(currentPoint)) {
				// Revisit the queued click after a newer mouse move on our picture.
				// lastVisual retains the real move and still owns the return point.
				if (!OpenAt(at) || !GameAt(at) || !Current()) { Cancel(); return false; }
				action->nativePositionRetried = true;
				PositionGamePointer(at);
			}
			Schedule(10);
			return false;
		}
		if (!MonitorFromPoint(at,MONITOR_DEFAULTTONULL)) { Cancel(); return false; }
		return true;
	}

	bool PointerImageReady(Gestures::Turn& action, POINT at, bool nativeReceiverAction) {
		const bool drawPointer = action->drawPointerForTap || action->points.size() > 1;
		if (nativeReceiverAction && touchInRange) {
			if (returning) {
				Finish();
				if (!returning) Schedule(1);
				return false;
			}
			const auto before = cancellation;
			EndTouchHover();
			CheckCancellation(before);
		}
		if (!returning && !next && !hasDisplayPointer && (nativeReceiverAction || (!touchAvailable && nativeCursorFeedback)))
			PrepareDisplayPointer(lastVisual,drawPointer);
		if (touchAvailable && !nativeReceiverAction && !returning && !next) {
			POINT physical{};
			if (!GetCursorPos(&physical)) { Cancel(); return false; }
			if (action->hover && touchInRange && !parkedTouch && SamePoint(physical,action->release)) {
				if (auto latest=NewDisplayInput(physical,action->release)) {
					// The initial tablet packet can finish after the player has
					// already resumed moving. Discard the stale hover in that case.
					POINT check{};
					if (WindowFromPoint(*latest)==window && GetCursorPos(&check) && SamePoint(check,physical)) {
						action.Check();
						InjectMouse({Packet(*latest,Mouse::None)});
						physical=*latest;
					}
				}
			}
			// The first retry records the outside point as lastVisual. Recheck
			// the picture on the next wake even if that point has stayed still.
			if (!PtInRect(&action->picture,physical)) {
				if (action->hover || !BeginDepartedAction(physical,at)) Cancel();
				return false;
			}
			if (!SamePoint(physical,lastVisual) || (action->hover && !SamePoint(physical,action->release))) {
				if (WindowFromPoint(physical)!=window) { Cancel(); return false; }
				lastVisual=physical;
				// The mouse has already moved on our picture. Retiring the tablet at
				// the first observed pixel would issue a late absolute move over an
				// ongoing mouse stroke. Leave it idle until the next settled gesture.
				parkedTouch = touchInRange;
				if (hasDisplayPointer) {
					displayedPointer.Move(physical);
					awaitingSystemPointer = true;
					CheckDisplayPointer();
				}
				if (action->hover) {
					const auto bounds=action->picture, sourceBounds=action->source;
					const HWND viewport=action->viewport;
					action.Consume();
					if (auto native=StreamingGeometry::MapPoint(lastVisual,bounds,sourceBounds))
						QueueHover(lastVisual,*native,bounds,sourceBounds,viewport);
					return false;
				}
			}
			BeginPointerImage(action->hover ? action->release : lastVisual,drawPointer);
			if (!touchInRange || parkedTouch) {
				if (GetCursorPos(&physical) && !SamePoint(physical,lastVisual)) { Schedule(1); return false; }
				Cancel();
				return false;
			}
			if (!GetCursorPos(&physical) || !SamePoint(physical,lastVisual)) {
				Schedule(1);
				return false;
			}
			// Only move away from the presentation after it owns the transparent
			// cursor or Windows acknowledges tablet suppression.
			CURSORINFO state{sizeof(state)};
			if (GetCursorInfo(&state) && (state.flags & CURSOR_SHOWING) && state.hCursor &&
				state.hCursor!=transparentCursor.get() && GetTickCount64()-suppressionStarted < 100) {
				if (WindowFromPoint(physical)==window && transparentCursor) SetCursor(transparentCursor.get());
				Schedule(6);
				return false;
			}
		}
		return true;
	}

	bool GameTargetReady(Gestures::Turn& action, POINT at, GestureRoute route, bool sdlWheelPrimed) {
		POINT currentPoint{};
		// Position over our own input surface. WM_POINTER handlers in the game
		// cannot stop that movement or see a synthetic touch before its mouse press.
		if (route.GuardedWheel() && !sdlWheelPrimed && (!OpenAt(at,true) || WindowFromPoint(at)!=guard.get() || !Current())) { Cancel(); return false; }
		if (route.guardedTouch && !ConfirmTouchPosition(at,action->release,
			route.GuardedWheel() ? PointerPosition::GuardedWheel : PointerPosition::BehindGuard)) return false;
		if (route.GuardedWheel()) {
			if (!sdlWheelPrimed && !ConfirmWheelSuppression(action.Get(),at)) return false;
		} else if (!OpenAt(at) || !GameAt(at) || !Current()) {
			Cancel();
			return false;
		}
		if (route.guardedTouch && (!GetPhysicalCursorPos(&currentPoint) || !SamePoint(currentPoint,at))) {
			Schedule(10);
			return false;
		}
		if (route.guardedTouch) touchPosition.reset();
		if (route.GuardedWheel() && route.legacySdl && !sdlWheelPrimed) {
			// WinDIB drains WM_MOUSEWHEEL before polling the cursor. Let the
			// game's cached coordinates reach the mapped point first.
			const auto now = std::chrono::steady_clock::now();
			if (action->wheelPositionDeadline == std::chrono::steady_clock::time_point{})
				action->wheelPositionDeadline = now + std::chrono::milliseconds(300);
			if (now >= action->wheelPositionDeadline) { Cancel(); return false; }
			if (BeginSdlMouseSample(action.Get(),at)) return false;
			if (!OpenAt(at) || !GameAt(at) || !Current()) { Cancel(); return false; }
			action.Check();
			lastNative = at;
			returning = true;
			++positionSamples;
			PositionGamePointer(at);
			Schedule(24);
			return false;
		}
		const bool refreshSdlPosition = sdlMouse && (route.legacySdl || !action->hover);
		if (route.guardedTouch && refreshSdlPosition && !route.wheel && !next && !positionSamples && !action->sdlSampleAttempted) {
			action->sdlSampleAttempted = true;
			if (BeginSdlMouseSample(action.Get(),at)) return false;
			if (!OpenAt(at) || !GameAt(at) || !Current() ||
				!GetPhysicalCursorPos(&currentPoint) || !SamePoint(currentPoint,at)) { Cancel(); return false; }
		}
		if (!next && !action->hover && action->wheel == Mouse::None) {
			// A new physical press can arrive while the previous one is being
			// positioned. Windows would already see its button as pressed even
			// before the guard receives the notification.
			if (tracking || MouseButtonHeld()) { Schedule(6); return false; }
			// A native HUD can cover the same pixel as a browser-rendered command.
			// Recheck after opening the picture and immediately before the native press.
			const auto control = action->initialControl;
			const HWND hit = WindowFromPoint(at);
			if (control != ScalingWindow::Get().SrcTracker().InputControlAt(at) || (control && hit != control && !IsChild(control, hit))) {
				Cancel(); return false;
			}
		}
		return true;
	}

	void DeliverGuardedHover(Gestures::Turn& action, POINT at, bool legacySdl) {
		if (legacySdl && !positionSamples) {
			// WinDIB polls the desktop after draining window messages.
			// Hold its native position through a second input sample.
			++positionSamples;
			InjectMouse({MouseAtCursor(Mouse::Move|Mouse::MoveNoCoalesce)});
			action.Check();
			TouchHover(at,TouchFlags::Update|TouchFlags::InRange);
			Schedule(18);
			return;
		}
		if (!positionSamples && !sdlMouse) {
			// Let the input queue observe the exposed game pixel before
			// sending a new sample. The former tablet hover belonged to
			// the guard, even though both windows use the same pixel.
			++positionSamples;
			Schedule(6);
			return;
		}
		// After exposing the game's pixel, tell it about the already-mapped
		// position without moving the suppressed system cursor.
		deliveredHover = at;
		hoverViewport = action->viewport;
		action.Consume();
		positionSamples = 0;
		InjectMouse({MouseAtCursor(Mouse::Move|Mouse::MoveNoCoalesce)});
		if (legacySdl) TouchHover(at,TouchFlags::Update|TouchFlags::InRange);
		Schedule(18);
	}

	bool SampleGesturePosition(const GesturePoint& point, GestureRoute route, bool nativePress) {
		POINT currentPoint{};
		auto& [action, at, last] = point;
		const bool primeHover = route.guardedTouch && !sdlMouse && !route.wheel && !action->viewport && !action->initialControl;
		if (route.guardedTouch && !route.wheel && !next && positionSamples < (sdlMouse || primeHover ? 2u : 1u)) {
			// The game can receive a promoted move once its pixel is exposed.
			// Leave the tablet in range to keep the desktop cursor suppressed.
			if (primeHover && !positionSamples) TouchHover(at,TouchFlags::Update|TouchFlags::InRange);
			else InjectMouse({MouseAtCursor(Mouse::Move|Mouse::MoveNoCoalesce)});
			action.Check();
			if (route.legacySdl) TouchHover(at,TouchFlags::Update|TouchFlags::InRange);
			++positionSamples;
			Schedule(route.legacySdl ? 18 : primeHover && positionSamples == 1 ? 4 : 10);
			return false;
		}
		if (route.guardedTouch && !nativePress && !sdlMouse && !action->initialControl && !route.wheel && !next && last == 1 &&
			action->pressedAt && action->contactTime <= 64) {
			InjectMouse({MouseAtCursor(action->button.down,action->button.data),MouseAtCursor(action->button.up,action->button.data)});
			// Some engines read the desktop cursor when their up event reaches the next frame.
			action.Check();
			buttonReleaseDue = GetTickCount64()+28;
			lastNative = at;
			deliveredHover = at;
			hoverViewport = action->viewport;
			returning = true;
			action.Consume();
			positionSamples = 0;
			Schedule(16);
			return false;
		}
		if (!touchInRange && !nativePress && !sdlMouse && !action->initialControl && !action->hover && !route.wheel &&
			!next && last == 1 && action->pressedAt &&
			positionSamples && (action->contactTime <= 64 || pending.size() > 1)) {
			// Windows can dequeue a button pair before a move in the same input
			// batch. Position the mouse on its own tick for games that cache hover.
			// Keep the button transitions together to avoid taking an intervening press.
			MOUSEMOVEPOINT sample{};
			if (MouseHistory(lastVisual,&sample,1)==1) nativeTap = NativeTap{at,lastVisual,sample,GetTickCount()};
			InjectMouse({Packet(at,action->button.down,action->button.data),Packet(at,action->button.up,action->button.data)});
			action.Check();
			lastNative = at;
			deliveredHover = at;
			hoverViewport = action->viewport;
			returning = true;
			action.Consume();
			positionSamples = 0;
			usedMouseFallback = false;
			Schedule(16);
			return false;
		}
		const bool confirmPosition = sdlMouse || action->initialControl || (!action->hover && action->contactTime > 64);
		if (!route.guardedTouch && positionSamples < (confirmPosition ? 2u : 1u)) {
			// The first move enters the native client. SDL receivers may still have
			// the previous position cached on entry. Send the same pixel again on
			// a separate input tick before the button or wheel uses that position.
			lastNative = at;
			returning = true;
			positionStarted = GetTickCount64();
			if (touchInRange) touchPosition = TouchPosition{at,positionStarted};
			const bool legacySample = sdlMouse && !sdl2OrLater && !moonlightReceiver && positionSamples &&
				GetPhysicalCursorPos(&currentPoint) && SamePoint(currentPoint,at);
			// SDL 1.2 WinDIB polls the desktop position after dispatching Win32
			// messages. Give that poll a separate native motion before the press.
			if (legacySample) InjectMouse({Packet(at,Mouse::None,0,SecondMouseSample)});
			else PositionGamePointer(at);
			action.Check();
			++positionSamples;
			if (!action->hover || sdlMouse) {
				deliveredHover = at;
				hoverViewport = action->viewport;
			}
			const UINT delay = legacySample && !action->hover ? 34 : 12;
			if (action->hover && sdlMouse && positionSamples == 2) {
				action.Consume(); positionSamples = 0; usedMouseFallback = false;
			}
			Schedule(delay);
			return false;
		}
		return true;
	}

	void SendWheelDetent(Gestures::Turn& action, POINT at, bool guardedWheel, Mouse phase, UINT hold) {
		POINT currentPoint{};
		if (moonlightReceiver && (!GetPhysicalCursorPos(&currentPoint) || !SamePoint(currentPoint,at))) {
			if (GetTickCount64()-positionStarted >= PositionTimeout) Cancel();
			else Schedule(6);
			return;
		}
		// Expose the native target only for the mouse broker call. All waits
		// for position and cursor suppression happen while the guard owns it.
		if (guardedWheel) {
			if (!OpenAt(at) || !GameAt(at) || !Current()) { Cancel(); return; }
			if (!GetPhysicalCursorPos(&currentPoint) || !SamePoint(currentPoint,at)) {
				if (!OpenAt(at,true)) Cancel();
				else Schedule(1);
				return;
			}
			if (sdl2OrLater && positionSamples < 2) {
				// SDL caches hover independently from the wheel message. Give
				// the engine two native samples at the same pixel on separate ticks.
				action.Check();
				const auto sample = positionSamples++ ? SecondMouseSample : FirstMouseSample;
				InjectMouse({Packet(at,Mouse::None,0,sample)});
				Schedule(14);
				return;
			}
		}
		// The Windows broker can pump messages during delivery. Remove the
		// delivered part first. Windows can combine device reports before this
		// window sees them, so replay an accumulated delta one detent at a time.
		const int total=action->wheelDelta;
		const int amount=std::clamp(total,-WHEEL_DELTA,WHEEL_DELTA);
		const uint32_t delta=uint32_t(amount);
		const bool hardwareWheel = action->hardwareWheel;
		hoverViewport=action->viewport;
		if (total==amount) action.Consume();
		else {
			action->wheelDelta=total-amount;
			action->wheelSuppressionStarted={};
			action->wheelPositionDeadline={};
			action->wheelCursorRenewed=false;
		}
		const bool moreWheel=!pending.empty() && pending.front().wheel!=Mouse::None;
		const bool sameNativeTarget = moreWheel && pending.front().viewport == hoverViewport &&
			SamePoint(pending.front().points.front(),at);
		lastNative=at;
		deliveredHover=at;
		returning=true;
		next=0;
		positionSamples=0;
		usedMouseFallback=false;
		if (guardedWheel) {
			const auto before = cancellation;
			if (hasDisplayPointer && transparentCursor) SetCursor(transparentCursor.get());
			CheckCancellation(before);
			InjectMouse({MouseAtCursor(phase,delta)});

			if (sdl2OrLater) {
				// Some SDL engines consume the wheel only while their mouse is
				// focused. Keep the native point through the next event poll.
				POINT current{};
				if (Current() && GetPhysicalCursorPos(&current) && SamePoint(current,at) && GameAt(at)) {
					if (transparentCursor) SetCursor(transparentCursor.get());
					CheckCancellation(before);
					TouchHover(at,TouchFlags::Update|TouchFlags::InRange);
				}
			} else {
				// Receipt by the input broker can precede Windows' target lookup.
				// Keep that lookup possible briefly while the OS cursor is hidden.
				CURSORINFO state{sizeof(state)};
				if (GetCursorInfo(&state) && SamePoint(state.ptScreenPos,at) && (state.flags & CURSOR_SUPPRESSED) && GameAt(at)) {
					const auto delay = hardwareWheel ? PhysicalWheelTargetHold : std::chrono::milliseconds(moreWheel ? 6 : 10);
					wheelTargetToCover = WheelTarget{at,std::chrono::steady_clock::now()+delay};
				} else {
					if (!CoverWheelTarget(at)) { Cancel(); return; }
				}
			}
		} else if (moonlightReceiver) {
			// The receiver already consumed the mapped moves. A wheel-only
			// packet keeps SDL's mouse position from seeing another move.
			InjectMouse({MouseAtCursor(phase,delta)});
		} else {
			GameAction(at,phase,delta);
		}
		// Give the target time to dequeue consecutive wheel messages before
		// Windows combines them again. Each delivery still rechecks its target.
		UINT readDelay = 32;
		if (!moreWheel && guardedWheel) readDelay = 42;
		else if (sameNativeTarget && !sdl2OrLater) readDelay = hardwareWheel ? 22 : 18;
		wheelDispatchDue = std::chrono::steady_clock::now()+std::chrono::milliseconds(readDelay);
		Schedule(wheelTargetToCover ? 4 : guardedWheel || moreWheel ? readDelay : hold);
	}

	void SendButtonOrDrag(const GesturePoint& point, GestureRoute route, bool nativePress, Mouse phase, UINT hold) {
		auto& [action, at, last] = point;
		action.Check();
		const bool queueTransition = nativePress && (!next || (next == last && relay->OwnsButtonPress()));
		bool queued = false;
		if (queueTransition) {
			const auto message = ButtonMessage(phase);
			const VnPointerRelay::DeliveryRequest request{ .position = at, .hit = WindowFromPoint(at),
				.physicalSequence = relay->PhysicalSequence(), .layout = relay->Layout(),
				.deadline = GetTickCount64() + VnPointerRelay::MaxPressAge, .message = message,
				.buttonData = LOWORD(action->button.data), .hardwareSequence = relay->HardwareSequence() };
			queued = message && relay->QueueDelivery(request);
			if (queued) {
				relayDelivery = request;
				if (!next) nativeButton = action->button;
			}
		}
		if (!queued) {
			if (route.guardedTouch && phase == Mouse::None) {
				InjectMouse({MouseAtCursor(Mouse::Move|Mouse::MoveNoCoalesce)});
			} else {
				GameAction(at, phase, action->button.data, &action->button, !route.guardedTouch || route.legacySdl);
			}
		}
		action.Check();
		if (route.guardedTouch && next == last) buttonReleaseDue = GetTickCount64()+28;
		if (sdlMouse && (!route.guardedTouch || route.legacySdl) && !next) { sdlDownAt = GetTickCount64(); sawClickCapture = false; }
		if (sdlMouse && (!route.guardedTouch || route.legacySdl) && next == last) { sdlUpAt = GetTickCount64(); sdlDownAt = 0; }
		lastNative = at;
		deliveredHover = at;
		hoverViewport = action->viewport;
		returning = true;
		if (next == last) { action.Consume(); next = 0; positionSamples = 0; usedMouseFallback = false; }
		else ++next;
		Schedule(hold);
	}

	void DeliverGesture(const GesturePoint& point, GestureRoute route, bool nativeReceiverAction) {
		auto& [action, at, last] = point;
		POINT currentPoint{};
		if (route.guardedTouch && action->hover) {
			DeliverGuardedHover(action, at, route.legacySdl);
			return;
		}
		// Embedded drawing windows can have their own touch promotion and
		// capture policy. Keep their normal mouse-only handoff.
		const bool nativePress = !route.wheel && !action->hover && action->drawPointerForTap && relay && relay->Ready() &&
			!moonlightReceiver && (!sdlMouse || sdl2OrLater);
		if (!SampleGesturePosition(point, route, nativePress)) return;

		const bool isDrag = !action->hover && last > 1;
		const Mouse phase = route.wheel ? action->wheel : !next ? action->button.down : next == last ? action->button.up : Mouse::None;
		// Give a polling game a full frame to observe the final drag position with
		// the button still down. Otherwise it can release at the right pixel while
		// committing the previous position it saw during the hold.
		const bool finalDragMove = route.guardedTouch && isDrag && phase == Mouse::None && next+1 == last;
		UINT hold = 12;
		if (finalDragMove || (route.guardedTouch && isDrag && sdl2OrLater && !next)) hold = 34;
		else if (!route.wheel && !next && !isDrag) hold = std::clamp<UINT>(action->contactTime,12,48);
		// A button-only packet acts at the current desktop cursor. Complete
		// positioning first even when the next native drag sample is far away.
		if (!route.guardedTouch && touchInRange && phase!=Mouse::None && !ConfirmTouchPosition(at,action->release)) return;
		if (usedMouseFallback && phase!=Mouse::None && (!GetPhysicalCursorPos(&currentPoint) || !SamePoint(currentPoint,at))) {
			if (GetTickCount64()-positionStarted >= PositionTimeout) Cancel();
			else Schedule(10);
			return;
		}
		if (nativeReceiverAction && !route.wheel && !action->initialControl && !next && last == 1 && action->pressedAt &&
			action->contactTime <= 64) {
			// A video receiver can drain all queued motion before it forwards either
			// button. Keep both halves of a short tap in one native input batch,
			// after the two confirmed samples at the clicked video point.
			InjectMouse({Packet(at,action->button.down,action->button.data),Packet(at,action->button.up,action->button.data)});
			action.Check();
			sdlUpAt = GetTickCount64();
			sawClickCapture = false;
			lastNative = at;
			deliveredHover = at;
			hoverViewport = action->viewport;
			returning = true;
			action.Consume();
			positionSamples = 0;
			usedMouseFallback = false;
			Schedule(16);
			return;
		}
		if (route.wheel) SendWheelDetent(action, at, route.GuardedWheel(), phase, hold);
		else SendButtonOrDrag(point, route, nativePress, phase, hold);
	}

	void Tick() {
		if (canceling || detached) return;
		if (advancing) { Schedule(6); return; }
		advancing=true;
		const auto finished=wil::scope_exit([this]{advancing=false;});
		StopTimer();
		if (AdvanceLocalCursorRecovery()) return;
		if (!Current()) { Cancel(); return; }
		if (relay) {
			PublishRelay();
			CollectRelay();
			if (AdvanceRelay()) return;
		}
		if (!ReadyForGesture()) return;
		auto& player = ScalingWindow::Get();
		auto action = pending.Begin();
		hoverTransfer = action->hover;
		if (!player.InputProjection().Matches({action->picture, action->source, action->viewport})) { Cancel(); return; }
		// Deliver the last drag coordinate while the button is still held;
		// sliders and streamed hosts may commit their selection on that move.
		const size_t last = action->points.size();
		const POINT at = action->points.AtOrLast(next);
		bool sdlWheelPrimed = false;
		if (action->wheel != Mouse::None && !WheelReady(action, at, sdlWheelPrimed)) return;
		const GesturePoint point{ action, at, last };
		if (!PriorPositionSettled(point)) return;

		// Keep Moonlight on the ordinary mouse path for both hover and buttons.
		// Touch positioning can update SDL's cached location before it sees
		// the mouse move, leaving the remote cursor at the previous point.
		const bool nativeReceiverAction = moonlightReceiver;
		if (!PointerImageReady(action, at, nativeReceiverAction)) return;
		const GestureRoute route{ touchInRange, sdlMouse && !sdl2OrLater, action->wheel != Mouse::None };
		if (!GameTargetReady(action, at, route, sdlWheelPrimed)) return;
		DeliverGesture(point, route, nativeReceiverAction);
	}
};

VnProjectedInput::VnProjectedInput() noexcept = default;
VnProjectedInput::~VnProjectedInput() { Detach(); }
void VnProjectedInput::Attach(HWND window) noexcept {
	Detach();
	try {
		if (!IsMouseInPointerEnabled()) return;
		auto s = std::make_shared<Session>();
		s->window = window;
			s->source = ScalingWindow::Get().SrcTracker().Handle();
		s->thread = GetWindowThreadProcessId(s->source,&s->pid);
		// SDL reports a button with its cached mouse position. Native Win32
		// controls use the message position and can accept rapid taps sooner.
		wchar_t className[64]{};
		s->sdl2OrLater = GetPropW(s->source,L"SDL_WindowData") != nullptr;
		s->sdlMouse = s->sdl2OrLater ||
			(GetClassNameW(s->source,className,ARRAYSIZE(className)) && wcscmp(className,L"SDL_app") == 0);
		if (s->sdlMouse) {
			// Moonlight uses "<computer name> - Moonlight" on Windows. Its host
			// distinguishes native mouse and promoted pointer releases during drags.
			wchar_t title[512]{};
			const int length = GetWindowTextW(s->source,title,ARRAYSIZE(title));
			s->moonlightReceiver = std::wstring_view(title,length).ends_with(L" - Moonlight");
		}
		SetLastError(ERROR_SUCCESS);
		const auto classCursor = reinterpret_cast<HCURSOR>(GetClassLongPtrW(s->source,GCLP_HCURSOR));
		if ((classCursor || GetLastError()==ERROR_SUCCESS) && classCursor!=LoadCursorW(nullptr,IDC_ARROW))
			s->nativeCursorFeedback = true;
		// An engine may install its own hand, targeting reticle, or hidden cursor.
		// Observe its actual cursor before the presentation covers the game.
		CURSORINFO initial{sizeof(initial)};
		if (GetCursorInfo(&initial) && s->GameAt(initial.ptScreenPos) && GetForegroundWindow()==s->source &&
			ScalingWindow::Get().InputProjection().InSource(initial.ptScreenPos)) {
			if (initial.flags & CURSOR_SUPPRESSED) s->touchCursorHidden = true;
			else {
				s->lastNative=initial.ptScreenPos;
				s->ReadGameCursor();
			}
		}
		s->injector = InputInjector::TryCreate();
		if (s->thread && s->injector && s->EnsureGuard()) {
			s->inputTimer.reset(CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
				TIMER_MODIFY_STATE | SYNCHRONIZE));
			try {
				s->injector.InitializeTouchInjection(InjectedInputVisualizationMode::None);
				s->touchAvailable = true;
				std::array<BYTE,128> passThrough{}, empty{};
				passThrough.fill(0xff);
				s->transparentCursor.reset(CreateCursor(wil::GetModuleInstanceHandle(),0,0,32,32,passThrough.data(),empty.data()));
			} catch (const winrt::hresult_error&) {}
			if (s->sdlMouse) {
				// A rebuilt presentation may appear under a stationary remote mouse.
				// Seed one mapped hover when that verified window becomes visible.
				s->initialHoverUntil = GetTickCount64()+900;
				SetTimer(window,HoverTimerId,70,nullptr);
			}
			if (s->touchAvailable || s->moonlightReceiver)
				s->relay = VnPointerRelay::Start(window, s->source, s->pid, s->moonlightReceiver);
			const auto consumer = s->moonlightReceiver ? "Moonlight" : s->sdl2OrLater ? "SDL 2/3" : s->sdlMouse ? "SDL 1.2" : "Win32";
			Logger::Get().Info(fmt::format("Projected mouse input: {}; separate cursor={}", consumer, s->touchAvailable));
			_session = std::move(s);
		}
	} catch (const winrt::hresult_error& e) { Logger::Get().ComError("Windows game pointer unavailable",e.code()); }
}
void VnProjectedInput::Detach() noexcept {
	if (auto active = std::exchange(_session, {})) {
		active->detached = true;
		active->Cancel();
	}
}
void VnProjectedInput::Cancel(bool preserveCursor) noexcept {
	if (const auto active = _session) active->Cancel(preserveCursor);
}
bool VnProjectedInput::Tracking() const noexcept { return _session && _session->tracking.has_value(); }
bool VnProjectedInput::BlocksToolbarHover() const noexcept {
	return _session && (_session->tracking || _session->pointerSession.Pressed());
}
std::optional<POINT> VnProjectedInput::DisplayPosition() const noexcept {
	const auto& active = _session;
	if (active && !active->outsideWindow && (active->hasDisplayPointer || (active->returning && active->touchInRange))) {
		if (active->hasDisplayPointer && active->pointerSession.IsNative() && !active->relayedInput.empty()) {
			if (const auto point = active->displayedPointer.Position()) return point;
		}
		return active->lastVisual;
	}
	return std::nullopt;
}
bool VnProjectedInput::UpdateGamePointerLock() noexcept {
	const auto active = _session;
	return active && active->UpdateGamePointerLock();
}
void VnProjectedInput::DiscardPress(UINT32 pointerId) noexcept {
	if (_session) _session->DiscardPress(pointerId);
}
bool VnProjectedInput::ApplyGameCursor(HWND receiver) const noexcept {
	const auto active = _session;
	return active && active->ApplyGameCursor(receiver);
}
bool VnProjectedInput::Handle(HWND receiver, UINT msg, WPARAM wp, LPARAM lp) noexcept {
	const auto active = _session;
	return active && active->Handle(receiver,msg,wp,lp);
}
void VnProjectedInput::TouchStarted(HWND receiver) noexcept {
	if (auto active = _session) active->TouchStarted(receiver);
}
bool VnProjectedInput::ContactTap(HWND receiver, UINT32 id) noexcept {
	const auto active = _session;
	try { return active && active->ContactTap(receiver,id); }
	catch (const InteractionCanceled&) { return true; }
	catch (const winrt::hresult_error& e) { Logger::Get().ComError("Deliver game tap",e.code()); active->Cancel(); return false; }
}
void VnProjectedInput::Tick() noexcept {
	const auto active = _session;
	try { if (active) active->Tick(); }
	catch (const InteractionCanceled&) {}
	catch (const winrt::hresult_error& e) { Logger::Get().ComError("Deliver game pointer",e.code()); active->Cancel(); }
}
void VnProjectedInput::Wake() noexcept {
	if (_session && std::exchange(_session->wakePosted,false)) Tick();
}
HANDLE VnProjectedInput::InputTimer() const noexcept {
	return _session && _session->kernelTimerArmed ? _session->inputTimer.get() : nullptr;
}
void VnProjectedInput::SetSourceAppearance(SourceAppearanceRequest request) noexcept {
	if (_session && _session->relay) _session->relay->SetSourceAppearance(request);
}
SourceAppearanceState VnProjectedInput::GetSourceAppearance() const noexcept {
	return _session && _session->relay ? _session->relay->GetSourceAppearance() : SourceAppearanceState::Unavailable;
}
HANDLE VnProjectedInput::RelayEvent() const noexcept {
	return _session && _session->relay ? _session->relay->Event() : nullptr;
}
void VnProjectedInput::UpdateRelay() noexcept {
	if (const auto active = _session) {
		if (active->pointerSession.Pressed() && !active->RelayAllowed()) active->Cancel();
		active->PublishRelay();
		active->RefreshStationaryCursor();
	}
}
void VnProjectedInput::ServiceReleaseReply() noexcept {
	if (_session && _session->releaseProgress.TakeReply() && _session->pointerSession.Draining()) Tick();
}
void VnProjectedInput::ReadRelay() noexcept {
	if (const auto active = _session) {
		active->PublishRelay();
		if (active->localCursorRecovery || active->CollectRelay()) Tick();
	}
}
void VnProjectedInput::WindowTimer() noexcept {
	if (_session && _session->timerArmed && !_session->kernelTimerArmed) Tick();
}
void VnProjectedInput::Hover() noexcept {
	const auto active = _session;
	try { if (active) active->Hover(); }
	catch (const InteractionCanceled&) {}
	catch (const winrt::hresult_error& e) { Logger::Get().ComError("Deliver game hover",e.code()); active->Cancel(); }
}
}
