// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "VnPointerRelay.h"
#include "VnInputCore.h"
#include "VnCursorMask.h"
#include "VnReleaseProgress.h"
#include "VnInputQueue.h"
#include "VnRelayViews.h"
#include "VnMouseButtons.h"
#include "VnNativeDelivery.h"
#include "VnShortcutAppearance.h"
#include "Win32Helper.h"
#include <array>
#include <atomic>
#include <optional>
#include <span>
#include <appmodel.h>
#include <dwmapi.h>
#include <magnification.h>
#include <shobjidl.h>

namespace Magpie {
namespace {
// 0x64 publishes the layout and input scope with the selected view.
constexpr uint32_t Protocol = 0x56524C66;
constexpr size_t ButtonReserve = 4;
constexpr size_t EchoCapacity = 16;
using View = InputCore::RelayView;
constexpr ULONGLONG PhysicalMoveLease = 24, HeldMoveLease = 180;
constexpr ULONGLONG CursorPlacementLifetime = 42;
constexpr ULONG_PTR OwnTouchMask = 0xFFFFFF00;
constexpr ULONG_PTR OwnTouchValue = 0xFF515700;
constexpr ULONG_PTR TouchMouseFlag = 0x80;
constexpr ULONGLONG RemoteExitLifetime = 550;
constexpr ULONG_PTR OwnPointerReturn = 0x564E5052;
constexpr ULONG_PTR OwnCursorRefresh = 0x564E4352;
constexpr std::wstring_view DesktopCursorRefreshArgument = L"--restore-desktop-cursor ";
constexpr std::wstring_view SourceAppearanceRestoreArgument = L"--restore-source-appearance ";
constexpr wchar_t SourceAppearanceOwner[] = L"VN.SourceAppearance.Owner";
constexpr uint32_t SourceAppearanceProtocol = 0x564E5342;
constexpr uint32_t AppearanceValueMask = 0xff;
// The Windows input pipeline can preserve only the low 32 bits.
constexpr ULONG_PTR NativePacketSequenceMask = 0xffff;
constexpr ULONG_PTR NativePacketTag = 0x56430000;

bool IsNativePacketTag(ULONG_PTR value) noexcept {
	return (value & ~NativePacketSequenceMask) == NativePacketTag;
}
constexpr wchar_t RelayOwner[] = L"VN.PointerRelay.Owner";
constexpr wchar_t RelayMemory[] = L"VN.PointerRelay.Memory";
constexpr wchar_t RelayWake[] = L"VN.PointerRelay.Wake";
constexpr wchar_t RelayHoverWake[] = L"VN.PointerRelay.HoverWake";
constexpr wchar_t RelayStartupError[] = L"VN.PointerRelay.StartupError";
DWORD clientPid = 0;

struct Echo {
	std::atomic<uint64_t> ticket = 0;
	std::atomic<LONG> x = 0, y = 0;
	std::atomic<uint16_t> mouseData = 0;
	std::atomic<ULONGLONG> deadline = 0;
};

uint64_t PackPoint(POINT point) noexcept {
	return (uint64_t(uint32_t(point.x)) << 32) | uint32_t(point.y);
}

POINT UnpackPoint(uint64_t point) noexcept {
	return {LONG(point >> 32), LONG(uint32_t(point))};
}

struct Shared {
	uint32_t protocol = Protocol;
	HWND picture{}, game{};
	DWORD gamePid = 0;
	bool receiverLeaveOnly = false;
	std::atomic<bool> ready = false, stop = false;
	// Request and reply encode the operation/state in the low byte and share
	// a sequence in the upper bits. An old concealment cannot authorize a move.
	std::atomic<uint32_t> sourceAppearanceRequest = 0, sourceAppearanceResult = 0;
	std::atomic<ULONG_PTR> sourceAppearanceMark = 0;
	InputCore::RelayViews views;
	InputCore::ReportChannel channel;
	std::atomic<DWORD> queueOverflow = 0;
	std::atomic<DWORD> physical = 0;
	std::atomic<UINT> physicalEvent = 0;
	std::atomic<DWORD> deferredPhysical = 0, preparedPhysical = 0, desktopMove = 0, presentedDesktopMove = 0;
	std::atomic<DWORD> committedPhysical = 0, committedHardware = 0;
	std::atomic<LONG> committedX = 0, committedY = 0;
	std::atomic<DWORD> buttonToRelease = 0;
	std::array<Echo, EchoCapacity> echoes{};
	std::atomic<DWORD> deliverySent = 0, deliverySeen = 0;
	VnPointerRelay::DeliveryRequest delivery{};
	VnPointerRelay::DeliveryResult deliveryResult = VnPointerRelay::DeliveryResult::Outside;
	std::atomic<DWORD> hardwareSequence = 0, unroutedHardwareSequence = 0, returnSent = 0, returnSeen = 0;
	std::atomic<ULONGLONG> lastHardwareTime = 0;
	std::atomic<bool> localGameCursorMasked = false;
	std::atomic<ULONGLONG> localCursorMaskHold = 0;
	std::atomic<uint64_t> latestCursorPlacement = 0, previousCursorPlacement = 0;
	std::atomic<ULONGLONG> cursorPlacementTime = 0;
	std::atomic<DWORD> cursorPlacementLayout = 0;
	VnPointerRelay::PointerReturn pointerReturn{};
	VnPointerRelay::DeliveryResult returnResult = VnPointerRelay::DeliveryResult::Outside;
};

static_assert(sizeof(VnPointerRelay::DeliveryRequest) == 80 &&
	offsetof(VnPointerRelay::DeliveryRequest, pairedRelease) == 72,
	"Changing the delivery layout requires a new broker protocol");
static_assert(sizeof(VnPointerRelay::Report) == 48 && offsetof(VnPointerRelay::Report, ordinal) == 28,
	"Changing the report layout requires a new broker protocol");
static_assert(sizeof(VnPointerRelay::PointerReturn) == 72 &&
	offsetof(VnPointerRelay::PointerReturn, correctionUntil) == 64,
	"Changing the pointer return layout requires a new broker protocol");
static_assert(std::atomic<uint32_t>::is_always_lock_free);
static_assert(std::atomic<HWND>::is_always_lock_free);
static_assert(std::atomic<ULONGLONG>::is_always_lock_free);

bool SameImage(HANDLE process) noexcept {
	wchar_t self[32768], peer[32768];
	const DWORD size = GetModuleFileNameW(nullptr, self, ARRAYSIZE(self));
	DWORD peerSize = ARRAYSIZE(peer);
	return size && size < ARRAYSIZE(self) && QueryFullProcessImageNameW(process, 0, peer, &peerSize) &&
		CompareStringOrdinal(self, int(size), peer, int(peerSize), TRUE) == CSTR_EQUAL;
}

wil::unique_handle StartDesktopHelper(std::wstring_view prefix, UINT_PTR argument, std::span<HANDLE> handles) noexcept try {
	SIZE_T bytes = 0;
	InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
	wil::unique_hlocal_ptr<BYTE> storage(static_cast<BYTE*>(LocalAlloc(LPTR, bytes)));
	if (!storage) return {};
	const auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.get());
	if (!InitializeProcThreadAttributeList(attributes, 1, 0, &bytes)) return {};
	const auto cleanup = wil::scope_exit([&] { DeleteProcThreadAttributeList(attributes); });
	if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
		handles.data(), handles.size_bytes(), nullptr, nullptr)) return {};

	wchar_t executable[32768]{};
	const DWORD length = GetModuleFileNameW(nullptr, executable, ARRAYSIZE(executable));
	if (!length || length == ARRAYSIZE(executable)) return {};
	auto command = fmt::format(L"\"{}\" {}{}", executable, prefix, argument);
	STARTUPINFOEXW startup{.StartupInfo={.cb=sizeof(STARTUPINFOEXW)},.lpAttributeList=attributes};
	PROCESS_INFORMATION child{};
	if (!CreateProcessW(executable, command.data(), nullptr, nullptr, TRUE,
		EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, nullptr, &startup.StartupInfo, &child)) return {};
	wil::unique_handle thread(child.hThread);
	return wil::unique_handle(child.hProcess);
} catch (...) {
	return {};
}

struct LayeredAppearance {
	COLORREF key{};
	DWORD flags{};
	BYTE alpha{};

	bool Matches(const LayeredAppearance& other) const noexcept {
		return flags == other.flags && (!(flags & LWA_COLORKEY) || key == other.key) &&
			(!(flags & LWA_ALPHA) || alpha == other.alpha);
	}

	bool Apply(HWND window) const noexcept {
		return SetLayeredWindowAttributes(window, key, alpha, flags) != FALSE;
	}
};

std::optional<LayeredAppearance> ReadLayeredAppearance(HWND window) noexcept {
	LayeredAppearance result;
	if (!GetLayeredWindowAttributes(window, &result.key, &result.alpha, &result.flags) ||
		!result.flags || (result.flags & ~(LWA_ALPHA | LWA_COLORKEY))) return std::nullopt;
	return result;
}

struct SourceAppearanceReceipt {
	uint32_t protocol = SourceAppearanceProtocol;
	HWND window{};
	DWORD process{}, thread{};
	HANDLE owner{}, done{}, ready{};
	ULONG_PTR cookie{};
	LayeredAppearance original;

	LayeredAppearance Concealed() const noexcept {
		// Retain existing color-key holes. Zero alpha would discard native input.
		return {original.key, original.flags | LWA_ALPHA, 1};
	}
};

constexpr ULONG_PTR ActiveAppearance = 1;

ULONG_PTR SourceAppearanceMarker(const SourceAppearanceReceipt& receipt) noexcept {
	DWORD process = 0;
	if (!receipt.cookie || GetWindowThreadProcessId(receipt.window, &process) != receipt.thread ||
		process != receipt.process) return 0;
	const auto mark = reinterpret_cast<ULONG_PTR>(GetPropW(receipt.window, SourceAppearanceOwner));
	return (mark & ~ActiveAppearance) == receipt.cookie ? mark : 0;
}

bool RestoreSourceAppearance(const SourceAppearanceReceipt& receipt) noexcept {
	const auto mark = SourceAppearanceMarker(receipt);
	if (!mark) return true;
	const LONG_PTR style = GetWindowLongPtrW(receipt.window, GWL_EXSTYLE);
	if (style & WS_EX_LAYERED) {
		const auto current = ReadLayeredAppearance(receipt.window);
		const bool held = current && current->Matches(receipt.Concealed());
		if (receipt.original.flags) {
			// The game may have changed its own transparency since we acquired it.
			if (held && !receipt.original.Apply(receipt.window)) return false;
		} else if (held || (!current && !(mark & ActiveAppearance))) {
			// A crashed acquisition can leave just the new style bit installed.
			SetLastError(ERROR_SUCCESS);
			if (!SetWindowLongPtrW(receipt.window, GWL_EXSTYLE, style & ~WS_EX_LAYERED) && GetLastError()) return false;
			RedrawWindow(receipt.window, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
		}
	}
	RemovePropW(receipt.window, SourceAppearanceOwner);
	return true;
}

// Warm the independent recovery process while the picture already covers the
// source. Only a request to reveal that area acquires the appearance lease.
class SourceAppearance {
public:
	~SourceAppearance() noexcept {
		RestoreSourceAppearance(_receipt);
		if (_done) SetEvent(_done.get());
	}

	SourceAppearanceState Update(HWND window, DWORD process, SourceAppearanceRequest request, bool foreground) noexcept {
		if (request == SourceAppearanceRequest::Release ||
			(request == SourceAppearanceRequest::Prepare && _active)) {
			if (!RestoreSourceAppearance(_receipt)) _unavailable = true;
			_active = false;
			if (request == SourceAppearanceRequest::Release) return SourceAppearanceState::Idle;
		}
		if (_unavailable) return SourceAppearanceState::Unavailable;
		if (!_watcher) {
			if (!foreground || GetPropW(window, SourceAppearanceOwner)) return SourceAppearanceState::Preparing;
			if (!StartWatcher(window, process)) return _Disable();
		}
		if (WaitForSingleObject(_watcher.get(), 0) != WAIT_TIMEOUT) return _Disable();
		if (_active) {
			const auto current = ReadLayeredAppearance(window);
			if (!SourceAppearanceMarker(_receipt) || !current || !current->Matches(_receipt.Concealed()))
				return _Disable();
			return SourceAppearanceState::Concealed;
		}
		if (WaitingForWatcher()) return SourceAppearanceState::Preparing;
		if (request == SourceAppearanceRequest::Prepare || !foreground) return SourceAppearanceState::Ready;
		if (!_Conceal()) return _Disable();
		_active = true;
		return SourceAppearanceState::Concealed;
	}

	ULONG_PTR ActiveMarker() const noexcept { return _receipt.cookie | ActiveAppearance; }

	bool WaitingForWatcher() const noexcept {
		return _ready && !_unavailable && WaitForSingleObject(_ready.get(), 0) == WAIT_TIMEOUT;
	}

private:
	SourceAppearanceState _Disable() noexcept {
		RestoreSourceAppearance(_receipt);
		_active = false;
		_unavailable = true;
		return SourceAppearanceState::Unavailable;
	}

	bool _Conceal() noexcept {
		const HWND window = _receipt.window;
		DWORD actual = 0;
		const LONG_PTR style = GetWindowLongPtrW(window, GWL_EXSTYLE);
		if (GetWindowThreadProcessId(window, &actual) != _receipt.thread || actual != _receipt.process ||
			GetPropW(window, SourceAppearanceOwner) ||
			bool(style & WS_EX_LAYERED) != bool(_receipt.original.flags)) return false;
		if (_receipt.original.flags) {
			const auto current = ReadLayeredAppearance(window);
			if (!current || !current->Matches(_receipt.original)) return false;
		}
		if (!SetPropW(window, SourceAppearanceOwner, reinterpret_cast<HANDLE>(_receipt.cookie))) return false;
		if (!(style & WS_EX_LAYERED)) {
			SetLastError(ERROR_SUCCESS);
			if ((!SetWindowLongPtrW(window, GWL_EXSTYLE, style | WS_EX_LAYERED) && GetLastError()) ||
				!(GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_LAYERED)) return false;
		}
		const auto expected = _receipt.Concealed();
		if (!expected.Apply(window)) return false;
		const auto current = ReadLayeredAppearance(window);
		if (!current || !current->Matches(expected)) return false;
		if (!SetPropW(window, SourceAppearanceOwner, reinterpret_cast<HANDLE>(_receipt.cookie | ActiveAppearance)))
			return false;
		// Synchronize this compositor update before permitting the picture to move.
		return SUCCEEDED(DwmFlush());
	}

	bool StartWatcher(HWND window, DWORD process) noexcept {
		DWORD actual = 0;
		const DWORD thread = GetWindowThreadProcessId(window, &actual);
		if (!thread || process != actual || GetAncestor(window, GA_ROOT) != window) return false;
		LayeredAppearance original;
		if (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_LAYERED) {
			const auto current = ReadLayeredAppearance(window);
			// UpdateLayeredWindow does not expose these attributes. Setting them
			// would invalidate the game's per-pixel updates, so leave it alone.
			if (!current || ((current->flags & LWA_ALPHA) && !current->alpha)) return false;
			original = *current;
		} else if (GetClassLongPtrW(window, GCL_STYLE) & CS_CLASSDC) {
			return false;
		}

		SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
		wil::unique_handle done(CreateEventW(&inheritable, TRUE, FALSE, nullptr));
		wil::unique_handle ready(CreateEventW(&inheritable, TRUE, FALSE, nullptr));
		wil::unique_handle owner, readable;
		wil::unique_handle mapping(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(SourceAppearanceReceipt), nullptr));
		const HANDLE self = GetCurrentProcess();
		if (!done || !ready || !mapping ||
			!DuplicateHandle(self, self, self, owner.put(), SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, TRUE, 0) ||
			!DuplicateHandle(self, mapping.get(), self, readable.put(), FILE_MAP_READ, TRUE, 0)) return false;
		wil::unique_mapview_ptr<SourceAppearanceReceipt> view(
			static_cast<SourceAppearanceReceipt*>(MapViewOfFile(mapping.get(), FILE_MAP_WRITE, 0, 0, sizeof(SourceAppearanceReceipt))));
		if (!view) return false;
		static std::atomic<uint32_t> sequence = 0;
		const auto cookie = ULONG_PTR((uint64_t(GetCurrentProcessId()) << 32) | (uint64_t(++sequence) << 1));
		_receipt = {SourceAppearanceProtocol, window, process, thread, owner.get(), done.get(), ready.get(), cookie, original};
		*view = _receipt;
		HANDLE handles[]{readable.get(), owner.get(), done.get(), ready.get()};
		_watcher = StartDesktopHelper(SourceAppearanceRestoreArgument, UINT_PTR(readable.get()), handles);
		if (!_watcher) return false;
		_done = std::move(done);
		_ready = std::move(ready);
		return true;
	}
	SourceAppearanceReceipt _receipt;
	wil::unique_handle _watcher, _done, _ready;
	bool _active = false, _unavailable = false;
};

using InputCore::ButtonBit;
using InputCore::FindButtonTransition;
using InputCore::TrackableButton;
using InputCore::TrackableButtons;
using InputCore::TrackedButton;

bool MatchesNativeInput(const Shared& state, DWORD hardware, DWORD deferred) noexcept {
	return deferred ? state.physical == deferred && state.deferredPhysical == deferred :
		state.hardwareSequence == hardware;
}

bool MatchesDeliveryInput(const Shared& state, const VnPointerRelay::DeliveryRequest& request) noexcept {
	return request.unroutedHardwareSequence ? state.unroutedHardwareSequence == *request.unroutedHardwareSequence :
		MatchesNativeInput(state, request.hardwareSequence, 0);
}

std::optional<INPUT> PointerPacket(POINT target) noexcept {
	const int width = GetSystemMetrics(SM_CXVIRTUALSCREEN), height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
	if (width <= 0 || height <= 0) return std::nullopt;
	const auto normalize = [](LONG value, int first, int size) {
		return LONG(std::clamp<int64_t>(((int64_t(value) - first) * 65536 + 16384) / size, 0, 65535));
	};
	INPUT input{};
	input.type = INPUT_MOUSE;
	input.mi.dx = normalize(target.x, GetSystemMetrics(SM_XVIRTUALSCREEN), width);
	input.mi.dy = normalize(target.y, GetSystemMetrics(SM_YVIRTUALSCREEN), height);
	input.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_MOVE_NOCOALESCE;
	input.mi.dwExtraInfo = OwnPointerReturn;
	return input;
}

using InputCore::NativeDelivery;

// Sending a native input event can wait for the low-level hook installed
// by this process. A separate worker keeps the hook responsive.
class NativeInputDispatch {
public:
	explicit NativeInputDispatch(Shared& state) noexcept : _state(state) {}
	~NativeInputDispatch() {
		if (_work) {
			WaitForThreadpoolWorkCallbacks(_work, TRUE);
			CloseThreadpoolWork(_work);
		}
	}

	HANDLE Completion() const noexcept { return _wake.get(); }

	bool Initialize() noexcept {
		_wake.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
		if (!_wake) return false;
		_work = CreateThreadpoolWork(Callback, this, nullptr);
		return _work != nullptr;
	}

	bool Queue(const VnPointerRelay::DeliveryRequest& request, DWORD activity, INPUT packet) noexcept {
		return Submit({request, activity, request.hardwareSequence, 0, request.deadline, packet});
	}

	bool QueueCleanup(DWORD activity, DWORD hardware, DWORD deferred, ULONGLONG deadline, INPUT packet) noexcept {
		return Submit({std::nullopt, activity, hardware, deferred, deadline, packet});
	}

	bool QueueDesktop(POINT point, HWND hit, DWORD sequence, ULONGLONG deadline, INPUT packet) noexcept {
		return Submit({std::nullopt, 0, 0, 0, deadline, packet, DesktopTarget{point, hit, sequence}});
	}

	bool Busy() const noexcept {
		return _completed.load(std::memory_order_acquire) != _submitted.load(std::memory_order_relaxed);
	}

	void Drain() const noexcept {
		while (Busy()) {
			// Even on shutdown the thread must answer pending low-level-hook calls.
			MsgWaitForMultipleObjectsEx(0, nullptr, 10, QS_SENDMESSAGE, MWMO_INPUTAVAILABLE);
			MSG message{};
			PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
		}
	}

	bool WithdrawTap() noexcept { return _tap.Claim(); }

	bool FinishedWithoutInput() const noexcept {
		return !Busy() && !_inserted.load(std::memory_order_relaxed);
	}

private:
	struct DesktopTarget { POINT point; HWND hit; DWORD sequence; };

	struct Job {
		std::optional<VnPointerRelay::DeliveryRequest> request;
		DWORD activity{}, hardware{}, deferred{};
		ULONGLONG deadline{};
		INPUT packet{};
		std::optional<DesktopTarget> desktop;
	};

	bool Submit(Job job) noexcept {
		if (Busy()) return false;
		if (job.request && job.request->pairedRelease) _tap.Prepare();
		_job = job;
		_submitted.fetch_add(1, std::memory_order_release);
		SubmitThreadpoolWork(_work);
		return true;
	}

	static void CALLBACK Callback(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK) noexcept {
		auto& dispatch = *static_cast<NativeInputDispatch*>(context);
		const auto submission = dispatch._submitted.load(std::memory_order_acquire);
		auto job = dispatch._job;
		const auto& state = dispatch._state;
		bool valid = GetTickCount64() <= job.deadline;
		if (job.desktop) {
			const auto& target = *job.desktop;
			POINT cursor{};
			valid = valid && !state.stop && state.physical == target.sequence && GetPhysicalCursorPos(&cursor) &&
				cursor.x == target.point.x && cursor.y == target.point.y && WindowFromPoint(cursor) == target.hit;
		} else {
			valid = valid && state.buttonToRelease == job.activity &&
				(job.request ? MatchesDeliveryInput(state, *job.request) : MatchesNativeInput(state, job.hardware, job.deferred));
		}
		if (valid && job.request) {
			const auto& request = *job.request;
			POINT cursor{};
			valid = !state.stop && state.views.Current().Allows(request.layout) &&
				state.physical == request.physicalSequence && GetForegroundWindow() == state.game &&
				GetPhysicalCursorPos(&cursor) && NativeDelivery::MatchesPixel(request, cursor, true, state.localGameCursorMasked) &&
				WindowFromPoint(request.position) == request.hit;
		}
		bool inserted = false;
		if (valid && (!job.request || !job.request->pairedRelease || dispatch._tap.Claim())) {
			const bool prefix = job.request && job.request->unroutedHardwareSequence && job.request->message != WM_MOUSEMOVE;
			auto pointer = prefix ? PointerPacket(job.request->position) : std::nullopt;
			if (pointer) {
				// Games may use the last mouse move as their click location.
				// Put the exact source pixel ahead of each edge in the native queue.
				pointer->mi.dwExtraInfo = job.packet.mi.dwExtraInfo;
				INPUT packets[] = {*pointer, job.packet};
				inserted = SendInput(ARRAYSIZE(packets), packets, sizeof(INPUT)) == ARRAYSIZE(packets);
			} else if (!prefix) {
				inserted = SendInput(1, &job.packet, sizeof(INPUT)) == 1;
			}
		}
		dispatch._inserted.store(inserted, std::memory_order_relaxed);
		dispatch._completed.store(submission, std::memory_order_release);
		// The hook observes an edge before Windows updates the button state.
		// Wake the owner again after SendInput actually returns.
		SetEvent(dispatch._wake.get());
	}

	Shared& _state;
	wil::unique_handle _wake;
	PTP_WORK _work{};
	std::atomic<DWORD> _submitted = 0, _completed = 0;
	std::atomic<bool> _inserted = false;
	InputCore::TapSubmission _tap;
	Job _job;
};

using HardwareMotion = InputCore::Sample;

// Owns the magnifier API and the optional desktop refresh process. The
// state machine above it is the only client allowed to hide/show the image.
struct DesktopCursorPlatform {
	Shared& state;
	wil::unique_handle desktopCursorPermit, desktopCursorProcess;
	bool initialized = false;
	DWORD masks = 0, restores = 0;

	explicit DesktopCursorPlatform(Shared& shared) noexcept : state(shared) {}
	~DesktopCursorPlatform() noexcept {
		if (initialized) MagUninitialize();
	}
	bool Initialize() noexcept {
		if (!initialized) initialized = MagInitialize() != FALSE;
		return initialized;
	}
	bool Hide() noexcept { return Initialize() && MagShowSystemCursor(FALSE); }
	void Show() noexcept {
		MagShowSystemCursor(TRUE);
		MagUninitialize();
		initialized = false;
	}
	void PublishLocal(bool value) noexcept {
		state.localGameCursorMasked.store(value, std::memory_order_release);
	}
	void CancelRefresh() noexcept {
		if (desktopCursorPermit) ResetEvent(desktopCursorPermit.get());
	}
	void Trace(DWORD status) noexcept {
		if (status == 1) ++masks;
		if (status == 3 || status == 4) ++restores;
		const DWORD value = ((masks & 255) << 24) | ((restores & 255) << 16) | status;
		SetPropW(state.picture, L"VN.DesktopCursorTrace", reinterpret_cast<HANDLE>(UINT_PTR(value)));
	}
	bool StartRefresh() noexcept {
		if (desktopCursorProcess && WaitForSingleObject(desktopCursorProcess.get(), 0) == WAIT_TIMEOUT)
			return SetEvent(desktopCursorPermit.get()) != FALSE;

		SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
		wil::unique_handle permit(CreateEventW(&security, TRUE, TRUE, nullptr));
		if (!permit) return false;
		HANDLE handles[]{permit.get()};
		auto child = StartDesktopHelper(DesktopCursorRefreshArgument, UINT_PTR(permit.get()), handles);
		if (!child) return false;
		desktopCursorPermit = std::move(permit);
		desktopCursorProcess = std::move(child);
		return true;
	}
};

struct Broker {
	Shared& state;
	HANDLE notify;
	NativeInputDispatch nativeInput{state};
	std::optional<POINT> lastRemote, lastLocal;
	std::optional<InputCore::ReleasedHover> remoteUp;
	InputCore::PointerStream localStream;
	struct LocalDesktopExit {
		POINT point;
		HWND hit;
		DWORD sequence;
		ULONGLONG deadline;
		struct Packet { INPUT input; UINT message; WORD data; const TrackableButton* release; };
		std::array<Packet, ButtonReserve> packets{};
		size_t read = 0, count = 0;
		ULONGLONG cursorReadyAt = 0, packetAckAt = 0;
		ULONG_PTR tag = 0;
		bool passedHook = false, retried = false;
	};
	std::optional<LocalDesktopExit> localDesktopExit;
	struct DesktopRelease {
		POINT point;
		HWND hit;
		const TrackableButton* button;
		ULONGLONG deadline;
		ULONG_PTR tag;
	};
	std::optional<DesktopRelease> desktopRelease;
	struct RemoteDesktopExit {
		POINT native, point;
		RECT picture;
		HWND hit;
		ULONGLONG deadline;
	};
	std::optional<RemoteDesktopExit> remoteDesktopExit;
	ULONGLONG localAllowedAt = 0;
	std::optional<View> lastCompleteView;
	std::optional<VnPointerRelay::DeliveryRequest> lastHoverDelivery;
	std::optional<NativeDelivery> delivery;
	uint32_t held = 0, skippedPresses = 0;
	InputCore::WithheldPresses withheld;
	ULONGLONG mostRecentPress = 0;
	DWORD currentLayout = 0;
	struct ObservedMove {
		POINT point{};
		bool absolute = false;
	};
	struct DeferredMove {
		POINT before{}, latest{}, displacement{}, visual{};
		DWORD layout = 0, sequence = 0;
		ULONGLONG deadline = 0;
		DWORD messageTime = 0;
		bool releaseDrag = false, followsReturn = false;
		std::optional<ObservedMove> observed;
		DWORD lastHardware = 0;
		bool retireTouch = false;
		std::optional<HardwareMotion> latestHardwareMotion;
		std::optional<uint64_t> releasedAt;
	};
	InputCore::ReleaseProgress takeoverProgress;
	std::optional<DeferredMove> deferredMove;
	struct PendingReturn {
		POINT before{}, target{};
		DWORD layout = 0, sequence = 0, hardwareSequence = 0;
		ULONGLONG retryAt = 0, deadline = 0;
		bool retried = false;
		std::optional<DWORD> desktopMotionSequence;
	};
	std::optional<PendingReturn> pendingReturn;
	std::optional<POINT> localPlacement, recentLocalPlacement;
	std::optional<InputCore::NativePlacement> nativePlacement;
	ULONGLONG localPlacementTime = 0;
	DWORD hardwareMotionSequence = 0;
	std::optional<VnPointerRelay::PointerReturn> cursorRefresh;
	bool refreshObserved = false;
	struct CleanupRelease {
		DWORD activity, hardware, deferred;
		ULONGLONG deadline;
		ULONG_PTR tag;
	};
	std::optional<CleanupRelease> cleanupRelease;
	ULONG_PTR nativePacketSequence = 0;
	bool rawMouse = false, positioningCursor = false, submittingReturn = false;
	DesktopCursorPlatform desktop{state};
	InputCore::CursorMask<DesktopCursorPlatform> cursorMask{desktop};
	SourceAppearance sourceAppearance;

	void RequestDesktopCursorRestore(bool rawOnly = false) noexcept {
		if (!cursorMask.Remote()) return;
		const bool waitForHook = rawOnly && lastRemote;
		if (cursorMask.RequestRestore(waitForHook, waitForHook ? InputCore::MonotonicMillis() : 0))
			PostThreadMessageW(GetCurrentThreadId(), WM_NULL, 0, 0);
	}

	void RestoreDesktopCursorAfterInput() noexcept {
		const auto now = GetTickCount64();
		if (cursorMask.Local()) {
			const auto view = ReadView();
			CURSORINFO cursor{sizeof(cursor)};
			const bool known = GetCursorInfo(&cursor) != FALSE;
			const DWORD exitSequence = state.desktopMove.load(std::memory_order_acquire);
			const bool awaitingPresentation = exitSequence && state.deferredPhysical == exitSequence &&
				state.physical == exitSequence && state.presentedDesktopMove != exitSequence &&
				view && view->active && view->IsFresh(now);
			const bool localTransition = lastLocal || (deferredMove && deferredMove->retireTouch) ||
				(pendingReturn && pendingReturn->desktopMotionSequence) || awaitingPresentation;
			const bool outside = GetForegroundWindow() != state.game ||
				(!localTransition && view && known && !InPicture(cursor.ptScreenPos, *view));
			const bool suppressed = !localTransition && cursorMask.LocalExpired(now) && known &&
				(cursor.flags & CURSOR_SUPPRESSED) && !held && !state.buttonToRelease;
			const bool returningToPicture = now < state.localCursorMaskHold && GetForegroundWindow() == state.game;
			if (!returningToPicture && (outside || (view && !view->active) || suppressed))
				cursorMask.FinishLocal(now, outside);
		}
		const bool wait = cursorMask.AwaitingHook();
		cursorMask.FinishRemote(now, wait ? InputCore::MonotonicMillis() : 0,
			!wait || GetForegroundWindow() == state.game);
		if (!cursorMask.TakeRefresh(now)) return;
		CURSORINFO cursor{sizeof(cursor)};
		const auto view = ReadView();
		if (!GetCursorInfo(&cursor) || !(cursor.flags & CURSOR_SHOWING) ||
			(cursor.flags & CURSOR_SUPPRESSED) || !cursor.hCursor) {
			desktop.Trace(0x10 | (cursor.flags & 3) | (cursor.hCursor ? 4 : 0));
			return;
		}
		if (view && view->active && InPicture(cursor.ptScreenPos, *view)) {
			desktop.Trace(0x20);
			return;
		}
		desktop.Trace(desktop.StartRefresh() ? 0x50 : 0x51);
	}

	bool ConsumeInjectedEcho(UINT message, const MSLLHOOKSTRUCT& mouse, ULONGLONG now) noexcept {
		// Retire matches against our own input even when Windows tags the packet.
		// InputInjector can also report an absolute return as unmarked mouse input.
		// A remote wheel can arrive at the native pixel before our own wheel.
		// Keep oppositely directed detents and the X buttons distinct.
		const WORD mouseData = HIWORD(mouse.mouseData);
		for (auto& echo : state.echoes) {
			auto ticket = echo.ticket.load(std::memory_order_acquire);
			if (ticket && UINT(ticket & 0xFFFF) == message && now <= echo.deadline &&
				mouse.pt.x == echo.x && mouse.pt.y == echo.y && mouseData == echo.mouseData &&
				echo.ticket.compare_exchange_strong(ticket, 0, std::memory_order_acq_rel)) return true;
		}
		return false;
	}

	static inline thread_local Broker* current = nullptr;

	static LRESULT CALLBACK Callback(int code, WPARAM message, LPARAM value) noexcept {
		if (code != HC_ACTION || !current) return CallNextHookEx(nullptr, code, message, value);
		const auto& mouse = *reinterpret_cast<const MSLLHOOKSTRUCT*>(value);
		if (current->Handle(UINT(message), mouse)) return 1;
		const auto next = CallNextHookEx(nullptr, code, message, value);
		if (next && current->desktopRelease && current->desktopRelease->tag == mouse.dwExtraInfo)
			current->desktopRelease.reset();
		return next;
	}

	static LRESULT CALLBACK RawWindowProc(HWND window, UINT message, WPARAM parameter, LPARAM data) noexcept {
		if (message == WM_NCCREATE) {
			const auto* create = reinterpret_cast<const CREATESTRUCTW*>(data);
			SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
		}
		if (message == WM_INPUT) {
			if (auto* broker = reinterpret_cast<Broker*>(GetWindowLongPtrW(window,GWLP_USERDATA)))
				broker->ObserveRawMove(reinterpret_cast<HRAWINPUT>(data));
		}
		return DefWindowProcW(window, message, parameter, data);
	}

	wil::unique_hwnd ObserveRawMouse() noexcept {
		constexpr wchar_t name[] = L"VN.Pointer.RawMouse";
		const HINSTANCE module = GetModuleHandleW(nullptr);
		const WNDCLASSW type{.lpfnWndProc=RawWindowProc, .hInstance=module, .lpszClassName=name};
		if (!RegisterClassW(&type) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return {};
		wil::unique_hwnd window(CreateWindowExW(0,name,L"",0,0,0,0,0,HWND_MESSAGE,nullptr,module,this));
		if (window) {
			const RAWINPUTDEVICE device{1,2,RIDEV_INPUTSINK,window.get()};
			rawMouse = RegisterRawInputDevices(&device, 1, sizeof(device)) != FALSE;
		}
		return window;
	}

	// Device counts confirm a Windows delta only at the unaccelerated,
	// default pointer speed. Never change the user's settings.
	static bool LinearPointer() noexcept {
		int thresholds[3]{};
		int speed = 0;
		return SystemParametersInfoW(SPI_GETMOUSE, 0, thresholds, 0) && thresholds[2] == 0 &&
			SystemParametersInfoW(SPI_GETMOUSESPEED, 0, &speed, 0) && speed == 10;
	}

	HardwareMotion RecordHardwareMotion(POINT proposed, POINT before, DWORD layout) const noexcept {
		HardwareMotion motion{proposed, before};
		const auto placementTime = state.cursorPlacementTime.load(std::memory_order_acquire);
		if (placementTime && GetTickCount64() - placementTime <= CursorPlacementLifetime && layout == state.cursorPlacementLayout) {
			motion.SetOrigin<0>(UnpackPoint(state.latestCursorPlacement.load(std::memory_order_relaxed)));
			const auto previous = state.previousCursorPlacement.load(std::memory_order_relaxed);
			if (previous) motion.SetOrigin<1>(UnpackPoint(previous));
		}
		if (localPlacement) motion.SetOrigin<2>(*localPlacement);
		else if (pendingReturn) motion.SetOrigin<2>(pendingReturn->target);
		else if (recentLocalPlacement && GetTickCount64() - localPlacementTime <= CursorPlacementLifetime)
			motion.SetOrigin<2>(*recentLocalPlacement);
		return motion;
	}

	static void ConfirmRelativeDelta(POINT& total, const HardwareMotion& latest, POINT raw) noexcept {
		const POINT measured = latest.RelativeDelta(raw);
		const POINT estimated = latest.RelativeDelta();
		total.x += measured.x - estimated.x;
		total.y += measured.y - estimated.y;
	}

	void ObserveRawMove(HRAWINPUT input) noexcept {
		if (!localStream.Deadline() && !deferredMove && !cursorMask.Remote() && !(lastLocal && held))
			return;

		RAWINPUT raw{};
		UINT size = sizeof(raw);
		if (GetRawInputData(input, RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) != sizeof(raw) ||
			raw.header.dwType != RIM_TYPEMOUSE || !raw.header.hDevice) return;
		const auto& mouse = raw.data.mouse;
		if ((ULONG_PTR(mouse.ulExtraInformation) & OwnTouchMask) == OwnTouchValue) return;
		RequestDesktopCursorRestore(true);

		const bool absolute = (mouse.usFlags & MOUSE_MOVE_ABSOLUTE) != 0;
		const bool moved = absolute || mouse.lLastX || mouse.lLastY;
		const auto inputTime = DWORD(GetMessageTime());
		const auto* released = RawLocalRelease(mouse.usButtonFlags);
		const POINT absolutePoint = absolute ? Win32Helper::AbsoluteRawMousePoint(mouse) : POINT{};
		const POINT device = absolute ? absolutePoint : moved ?
			InputCore::RelativeHint({mouse.lLastX, mouse.lLastY}, GetDpiForSystem(), LinearPointer) : POINT{};
		if (localStream.Deadline() || released) {
			const auto stamp = LocalStamp(currentLayout, inputTime);
			InputCore::Edge edge{};
			if (released) edge = {released->up, DWORD(MAKELONG(0, released->data)), {}};
			const auto commands = localStream.Raw(stamp, device, absolute, edge);
			ApplyLocal(commands, stamp.epoch);
			if (commands.route == InputCore::Route::Consumed) return;
		}
		if (!moved || !deferredMove) return;
		const auto matchesAbsolute = [&](POINT proposed) {
			return !absolute || (std::abs(int64_t(absolutePoint.x) - proposed.x) <= 2 &&
				std::abs(int64_t(absolutePoint.y) - proposed.y) <= 2);
		};
		if ((deferredMove->retireTouch && (deferredMove->observed || !matchesAbsolute(deferredMove->latest))) ||
			(!deferredMove->retireTouch && !AtPoint(deferredMove->before) &&
				(!deferredMove->followsReturn || !AtPoint(deferredMove->visual))) ||
			LONG(DWORD(GetMessageTime()) - deferredMove->messageTime) < 0 ||
			GetForegroundWindow() != state.game) return;

		const auto move = *deferredMove;
		const auto view = ReadView();
		const auto now = GetTickCount64();
		if (!view || !view->active || !view->IsFresh(now) || now >= move.deadline ||
			view->layout != move.layout || state.stop || (!move.followsReturn && !InPicture(move.visual, *view))) return;

		if (move.retireTouch)
			localStream.RememberDevice(LocalEpoch(move.layout), absolute);
		POINT delta = move.displacement;
		if (!absolute && move.latestHardwareMotion)
			ConfirmRelativeDelta(delta, *move.latestHardwareMotion, device);
		POINT target = absolute ? move.latest : POINT{move.visual.x + delta.x, move.visual.y + delta.y};
		if (!MonitorFromPoint(target, MONITOR_DEFAULTTONULL)) {
			MONITORINFO monitor{sizeof(monitor)};
			if (GetMonitorInfoW(MonitorFromPoint(target, MONITOR_DEFAULTTONEAREST), &monitor)) {
				target.x = std::clamp(target.x, monitor.rcMonitor.left, monitor.rcMonitor.right - 1);
				target.y = std::clamp(target.y, monitor.rcMonitor.top, monitor.rcMonitor.bottom - 1);
			}
		}
		const ObservedMove observed{target, absolute};
		deferredMove->observed = observed;
		if (!(move.releaseDrag || move.retireTouch) ||
			state.preparedPhysical.load(std::memory_order_acquire) == move.sequence)
			SubmitDeferredReturn(move, observed);
	}

	bool SubmitDeferredReturn(const DeferredMove& move, const ObservedMove& observed) noexcept {
		if (submittingReturn) return false;
		// Keep the native origin fixed until the held button is released.
		if (move.releaseDrag && !ReleaseBeforeTakeover(move)) return false;

		POINT target = observed.point;
		POINT before = move.followsReturn && AtPoint(move.visual) ? move.visual : move.before;
		if (move.retireTouch) {
			if (!GetPhysicalCursorPos(&before)) return false;
			if (localDesktopExit && localDesktopExit->sequence == move.sequence) {
				auto& exit = *localDesktopExit;
				// Once a desktop button has been queued it belongs to its original
				// recipient. With only motion, use the latest display point.
				if (exit.count) {
					target = exit.point;
				} else {
					exit.point = target;
					exit.hit = WindowFromPoint(target);
				}
			}
		}
		const auto now = GetTickCount64();
		const ULONGLONG acknowledgement = move.retireTouch ? 32 : 18;
		pendingReturn = PendingReturn{before, target, move.layout, move.sequence, move.lastHardware, now + 4,
			now + acknowledgement, false, move.retireTouch ? std::optional{hardwareMotionSequence} : std::nullopt};
		const auto originalMove = std::exchange(deferredMove, std::nullopt);

		bool positioned = false;
		{
			submittingReturn = true;
			positioningCursor = move.retireTouch || (move.releaseDrag && !observed.absolute);
			const auto finish = wil::scope_exit([this] {
				positioningCursor = false;
				submittingReturn = false;
			});
			positioned = positioningCursor ?
				SetPhysicalCursorPos(target.x, target.y) || (AtPoint(before) && SendPointer(target)) :
				SendPointer(target);
		}
		if (!positioned) {
			pendingReturn.reset();
			if (!deferredMove) deferredMove = originalMove;
			return false;
		}

		// The desktop can accept hardware reports while this call is in progress.
		// Continue from the submitted display point when those reports are relative.
		const auto submittedAt = GetTickCount64();
		pendingReturn->retryAt = submittedAt + 4;
		pendingReturn->deadline = submittedAt + acknowledgement;
		if (deferredMove && deferredMove->followsReturn && deferredMove->sequence == move.sequence)
			deferredMove->deadline = pendingReturn->deadline;
		ConfirmDeferredReturn();
		return true;
	}

	bool LocalRouteAvailable(ULONGLONG now) const noexcept {
		return rawMouse && !lastRemote && now >= localAllowedAt && cursorMask.MayRouteLocal() && !deferredMove && !pendingReturn;
	}

	// A late player heartbeat must not split a gesture between Windows and
	// the relay. This only admits hardware into an existing local queue.
	// Native dispatch and direct edges still require a fresh publication.
	bool CanBufferLocal(const View& view, ULONGLONG now) const noexcept {
		// The oldest tap may expire while another is already down. Keep
		// collecting a continuous burst in the bounded channel. Each tap
		// still has its own expiry, independent of later arrivals.
		const bool burst = (held || skippedPresses || state.channel.Waiting()) && mostRecentPress &&
			now - mostRecentPress <= VnPointerRelay::LocalMaxPressAge;
		if (!view.active || state.stop || !view.time ||
			(!burst && now > view.time && now - view.time > VnPointerRelay::LocalTapBudget) ||
			view.layout != currentLayout || !state.views.Current().Allows(view.layout) ||
			!lastLocal || !cursorMask.Local() || !state.localGameCursorMasked || localDesktopExit ||
			!LocalRouteAvailable(now) || !OwnsGameWindow(state.game) || GetForegroundWindow() != state.game ||
			!IsWindowVisible(state.picture) || IsIconic(state.picture) || IsIconic(state.game) ||
			!InPicture(*lastLocal, view)) return false;
		GUITHREADINFO game{sizeof(game)};
		return GetGUIThreadInfo(0, &game) && !game.hwndMenuOwner && !game.hwndMoveSize &&
			(!game.hwndCapture || OwnsGameWindow(game.hwndCapture));
	}

	std::optional<View> ReadViewForInput(ULONGLONG now, bool allowPrevious) noexcept {
		auto view = ReadView();
		if (view) {
			lastCompleteView = view;
		} else if (allowPrevious && lastCompleteView && lastCompleteView->active &&
			state.views.Current().Allows(lastCompleteView->layout) &&
			(lastCompleteView->IsFresh(now) || CanBufferLocal(*lastCompleteView, now))) {
			// Publication can overlap a physical report. The last view is
			// usable for that same active layout.
			view = lastCompleteView;
		}
		return view;
	}

	std::optional<View> ReadView() const noexcept { return state.views.Read(); }

	bool InPicture(POINT at, const View& view) const noexcept {
		if (!PtInRect(&view.picture, at) || PtInRect(&view.revealArea, at)) return false;
		const HWND hit = WindowFromPoint(at);
		if (view.toolbar && (hit == view.toolbar || IsChild(view.toolbar, hit))) return false;
		return hit == state.picture || hit == view.guard ||
			(hit && (hit == state.game || IsChild(state.game, hit)));
	}

	void DispatchCommands() noexcept {
		const auto returning = state.returnSent.load(std::memory_order_acquire);
		const bool hasReturn = returning != state.returnSeen.load(std::memory_order_relaxed);
		if (hasReturn) {
			state.returnResult = ReturnPointer(state.pointerReturn);
			state.returnSeen.store(returning, std::memory_order_release);
		}
		const auto sent = state.deliverySent.load(std::memory_order_acquire);
		const bool hasDelivery = sent != state.deliverySeen.load(std::memory_order_relaxed);
		bool delivered = false;
		if (hasDelivery) {
			using Result = VnPointerRelay::DeliveryResult;
			const auto& job = state.delivery;
			auto result = DeliverMouse(job);
			if (result != Result::Pending && result != Result::Delivered &&
				job.pairedRelease && job.Press() && job.unroutedHardwareSequence) {
				const auto now = GetTickCount64();
				if (now > job.deadline && (!delivery || (delivery->Press() && !delivery->Accepted()))) {
					// Retire exactly this pair on proof that the sender never
					// submitted, or that the hook swallowed its expired down.
					// An in-flight prefix proves neither. Give it only the
					// existing acknowledgement grace, never a new dispatch.
					if (!delivery || delivery->DeniedTap() || nativeInput.WithdrawTap())
						result = Result::Withdrawn;
					else if (nativeInput.Busy() && now <= job.AcknowledgeBy())
						result = Result::Pending;
				}
			}
			if (result != Result::Pending) {
				if (delivery && delivery->Press() && !delivery->Accepted()) {
					DWORD armed = delivery->activity;
					state.buttonToRelease.compare_exchange_strong(armed, 0, std::memory_order_acq_rel);
				}
				delivery.reset();
				state.deliveryResult = result;
				state.deliverySeen.store(sent, std::memory_order_release);
				delivered = true;
			}
		}
		if (hasReturn || delivered) SetEvent(notify);
	}

	static bool AtPoint(POINT expected) noexcept {
		POINT actual{};
		return GetPhysicalCursorPos(&actual) && actual.x == expected.x && actual.y == expected.y;
	}

	static bool SendPointer(POINT target) noexcept {
		auto input = PointerPacket(target);
		return input && SendInput(1, &*input, sizeof(INPUT)) == 1;
	}

	bool OwnsGameWindow(HWND window) const noexcept {
		DWORD pid = 0;
		return window && GetWindowThreadProcessId(window,&pid) && pid == state.gamePid &&
			(window == state.game || IsChild(state.game, window));
	}

	static bool SamePoint(POINT first, POINT second) noexcept {
		return first.x == second.x && first.y == second.y;
	}

	std::optional<POINT> ConfirmedNativePoint(POINT visual, const View& view, bool dragging) const noexcept {
		const auto& parked = view.parked;
		if (parked && parked->dragging == dragging && SamePoint(parked->visual, visual) && AtPoint(parked->native))
			return parked->native;
		const auto& moved = lastHoverDelivery;
		if (moved && moved->layout == view.layout && moved->physicalSequence == state.physical.load(std::memory_order_acquire) &&
			SamePoint(moved->visual, visual) && AtPoint(moved->position))
			return moved->position;
		return std::nullopt;
	}

	static bool CursorSuppressedAt(POINT physical) noexcept {
		CURSORINFO cursor{sizeof(cursor)};
		return GetCursorInfo(&cursor) && (cursor.flags & CURSOR_SUPPRESSED) && SamePoint(cursor.ptScreenPos, physical);
	}

	static bool CursorHiddenAt(POINT physical) noexcept {
		CURSORINFO cursor{sizeof(cursor)};
		return GetCursorInfo(&cursor) && SamePoint(cursor.ptScreenPos, physical) &&
			((cursor.flags & CURSOR_SUPPRESSED) || !(cursor.flags & CURSOR_SHOWING) || !cursor.hCursor);
	}

	bool CanPassOriginalButton(UINT message, WORD mouseData, POINT physical, POINT visual,
		const View& view, bool release, bool local) const noexcept {
		if (local) {
			// Only a physical edge on the last confirmed game pixel.
			// Do not let a delayed hover, an unrelated capture or a pointer
			// handoff turn into a native click at a different location.
			const auto& parked = view.parked;
			if (!parked || parked->dragging != release || !cursorMask.Local() || !state.localGameCursorMasked ||
				!state.channel.IsSettled(parked->nativeEdgeTicket) || !SamePoint(visual, parked->visual) ||
				!SamePoint(physical, parked->native) || localStream.Deadline() ||
				delivery || pendingReturn || nativeInput.Busy()) return false;
		}
		const auto native = ConfirmedNativePoint(visual, view, release);
		if (!native || !SamePoint(*native, physical)) return false;

		const DWORD activity = release ? state.buttonToRelease.load(std::memory_order_acquire) : DWORD(MAKELONG(message, mouseData));
		const auto* button = TrackedButton(activity);
		if (!button || (release && (message != button->up || mouseData != button->data)) ||
			(GetAsyncKeyState(button->virtualKey) < 0) != release) return false;

		const HWND target = WindowFromPoint(physical);
		if (local && !release && view.parked->sampledHit && target != view.parked->sampledHit) return false;
		GUITHREADINFO game{sizeof(game)};
		return GetGUIThreadInfo(0, &game) && (!game.hwndCapture || ((!local || release) && OwnsGameWindow(game.hwndCapture))) &&
			(OwnsGameWindow(target) || (release && target == view.guard && game.hwndCapture)) &&
			GetForegroundWindow() == state.game;
	}

	bool ReleaseBeforeTakeover(const DeferredMove& move) noexcept {
		const auto* button = TrackedButton(state.buttonToRelease.load(std::memory_order_acquire));
		GUITHREADINFO game{sizeof(game)};
		if (!GetGUIThreadInfo(0, &game) || GetForegroundWindow() != state.game || !AtPoint(move.before))
			return false;
		if (game.hwndCapture && !OwnsGameWindow(game.hwndCapture)) return false;
		if (button) {
			// Only send an up to the original game. Once it is released,
			// the guard can cover that pixel again. Requiring the old hit
			// then would strand the verified motion until lease expiry.
			if (GetAsyncKeyState(button->virtualKey) < 0 && !game.hwndCapture &&
				!OwnsGameWindow(WindowFromPoint(move.before))) return false;
			ReleaseOwnedButton(move.sequence);
			if (state.buttonToRelease.load(std::memory_order_acquire)) return false;
		}

		// The cleanup up is asynchronous. Reuse the native dispatch budget
		// before moving the cursor, without blocking the hook or extending
		// the handoff lease. Further motion retains the first observation.
		const auto now = InputCore::MonotonicMillis();
		if (!move.releasedAt) {
			if (!deferredMove || deferredMove->sequence != move.sequence) return false;
			deferredMove->releasedAt = now;
			const HWND target = game.hwndCapture ? game.hwndCapture : state.game;
			takeoverProgress.Arm(target, GetWindowThreadProcessId(target, nullptr));
			return false;
		}
		const auto wait = InputCore::Detail::ib_takeover_progress(now - *move.releasedAt, game.hwndCapture != nullptr);
		return !takeoverProgress.Pending(wait);
	}

	void ClearDeferredMove() noexcept {
		deferredMove.reset();
		state.deferredPhysical.store(0, std::memory_order_release);
		SetEvent(notify);
	}

	void ConfirmDeferredReturn() noexcept {
		if (!pendingReturn) return;
		auto& move = *pendingReturn;
		const auto view = ReadView();
		const auto now = GetTickCount64();
		if (!view && !state.stop && now <= move.deadline) return;
		if (!view || !view->active || view->layout != move.layout || !view->IsFresh(now) || state.stop ||
			state.physical.load(std::memory_order_acquire) != move.sequence ||
			GetForegroundWindow() != state.game) {
			pendingReturn.reset();
			ClearDeferredMove();
			return;
		}
		const bool followingMove = deferredMove && deferredMove->followsReturn && deferredMove->sequence == move.sequence;
		const DWORD hardware = state.hardwareSequence.load(std::memory_order_acquire);
		// Desktop buttons held in the handoff belong to its verified move.
		// Only newer physical motion supersedes that destination.
		const bool newHardware = move.desktopMotionSequence ? hardwareMotionSequence != *move.desktopMotionSequence :
			hardware != move.hardwareSequence;
		POINT actual{};
		const bool positionKnown = GetPhysicalCursorPos(&actual) != FALSE;
		const bool originalPoint = SamePoint(actual, move.before);
		const bool targetPoint = SamePoint(actual, move.target);
		// An expired wait still permits acknowledging a move Windows applied.
		if (!followingMove && positionKnown && (targetPoint ||
			(!move.desktopMotionSequence && newHardware && !originalPoint))) {
			const bool localEntry = move.desktopMotionSequence && InPicture(actual, *view) &&
				(!localDesktopExit || !localDesktopExit->count);
			state.committedX = actual.x;
			state.committedY = actual.y;
			state.committedHardware = hardware;
			state.committedPhysical = move.sequence;
			pendingReturn.reset();
			if (localEntry) {
				localDesktopExit.reset();
				QueueLogicalInput(WM_MOUSEMOVE, 0, actual, actual, *view, now, true);
			}
			SetEvent(notify);
			return;
		}
		if (now > move.deadline) {
			pendingReturn.reset();
			ClearDeferredMove();
			return;
		}
		if (followingMove || !positionKnown) return;
		// A touch retirement can supersede the first mouse return. Reissue
		// it only if the pointer and the physical input sequence are unchanged.
		if (!move.retried && now >= move.retryAt && !newHardware && originalPoint &&
			!state.buttonToRelease.load(std::memory_order_acquire) && AtPoint(move.before)) {
			move.retried = true;
			const POINT target = move.target;
			const DWORD hardwareSequence = move.hardwareSequence;
			const auto desktopMotion = move.desktopMotionSequence;
			positioningCursor = true;
			const auto finish = wil::scope_exit([this]{ positioningCursor = false; });
			// The queued move did not take effect. A direct physical position
			// update can complete this same, still-owned mouse report.
			if (!SetPhysicalCursorPos(target.x, target.y) && (desktopMotion ? hardwareMotionSequence == *desktopMotion :
				state.hardwareSequence.load(std::memory_order_acquire) == hardwareSequence))
				SendPointer(target);
		}
	}

	bool PendingDelivery() const noexcept {
		return state.deliverySent.load(std::memory_order_acquire) != state.deliverySeen.load(std::memory_order_relaxed);
	}

	DWORD WaitForInput() const noexcept {
		if (pendingReturn || PendingDelivery() || cleanupRelease ||
			(deferredMove && deferredMove->releaseDrag && deferredMove->observed)) return 2;
		const auto now = GetTickCount64();
		DWORD wait = 70;
		if (deferredMove)
			wait = now < deferredMove->deadline ? DWORD(deferredMove->deadline - now) : 0;
		if (const auto deadline = localStream.Deadline()) {
			const auto streamTime = InputCore::MonotonicMillis();
			wait = std::min(wait, streamTime < deadline ? DWORD(deadline - streamTime) : 0);
		}
		if (localDesktopExit) wait = std::min(wait, 2ul);
		wait = cursorMask.LimitWait(now, wait);
		return sourceAppearance.WaitingForWatcher() ? std::min(wait, 5ul) : wait;
	}

	void AdvanceDeferredMove() noexcept {
		if (!deferredMove) return;
		const auto now = GetTickCount64();
		const auto move = *deferredMove;
		const bool expired = now >= move.deadline;
		const bool waitingForTouch = (move.releaseDrag || move.retireTouch) &&
			state.preparedPhysical.load(std::memory_order_acquire) != move.sequence;
		if (!expired && (!move.observed || waitingForTouch)) return;
		const auto view = move.retireTouch ? ReadViewForInput(now, true) : ReadView();
		if (GetForegroundWindow() == state.game && (move.retireTouch || AtPoint(move.before) ||
			(move.followsReturn && AtPoint(move.visual)))) {
			// Retain the motion validated by WM_INPUT even if the first attempt
			// to release the remote drag failed to reach the game.
			if (!waitingForTouch && move.observed && view && view->active && !state.stop && view->IsFresh(GetTickCount64()) &&
				view->layout == move.layout && (move.followsReturn || InPicture(move.visual, *view)) &&
				state.physical.load(std::memory_order_acquire) == move.sequence &&
				SubmitDeferredReturn(move, *move.observed)) return;
			// Give a release already routed for this stroke time to commit.
			// The origin must stay native until Windows applies that button-up.
			if (expired && move.releaseDrag && move.observed && cleanupRelease &&
				cleanupRelease->deferred == move.sequence && now < cleanupRelease->deadline &&
				view && view->active && view->layout == move.layout && MatchesNativeInput(state, 0, move.sequence)) {
				deferredMove->deadline = cleanupRelease->deadline;
				return;
			}
			// An interrupted worker must never keep a real mouse report withheld.
			if (expired && !move.retireTouch) SendPointer(move.latest);
		}
		if (expired) ClearDeferredMove();
	}

	// A refresh can be called from both the broker and the send hook.
	// A retired touch may only correct its own observed point, while idle.
	bool RefreshAllowed(const VnPointerRelay::PointerReturn& request) const noexcept {
		const HWND hit = WindowFromPoint(request.target);
		if (request.cursorSampleWindow)
			return lastLocal && !held && !state.buttonToRelease && hit == request.cursorSampleWindow;
		if (lastRemote || state.channel.Waiting() || request.physicalSequence != state.physical ||
			held || state.buttonToRelease) return false;
		if (!request.correctionUntil) return hit == state.picture;
		const auto view = ReadView();
		return view && view->active && view->layout == request.layout && view->IsFresh(GetTickCount64()) &&
			(hit == state.picture || (hit && hit == view->guard)) && InPicture(request.target, *view) &&
			InputCore::MonotonicMillis() < request.correctionUntil;
	}

	VnPointerRelay::DeliveryResult ReturnPointer(const VnPointerRelay::PointerReturn& request) noexcept {
		using Result = VnPointerRelay::DeliveryResult;
		const auto view = ReadView();
		const auto now = GetTickCount64();
		if (request.restoreDisplayedCursor) {
			// The input opening may have closed already. Accept only the local
			// cursor's previous native pixel and the visible projection target.
			const HWND hit = WindowFromPoint(request.target);
			RECT picture{};
			if (state.stop || now > request.deadline || lastRemote || cursorMask.Remote() ||
				GetForegroundWindow() != state.game ||
				!IsWindowVisible(state.picture) || !GetWindowRect(state.picture, &picture) ||
				!PtInRect(&picture, request.target) || !hit || (hit != state.picture && hit != request.localPositionTarget) ||
				request.physicalSequence != state.physical || request.hardwareSequence != state.hardwareSequence ||
				!AtPoint(request.observed)) return Result::Outside;
			nativePlacement.reset();
			localPlacement = recentLocalPlacement = request.target;
			localPlacementTime = now;
			const auto clear = wil::scope_exit([this] { localPlacement.reset(); });
			if (!SetPhysicalCursorPos(request.target.x, request.target.y) || !AtPoint(request.target))
				return Result::Rejected;
			cursorMask.FinishLocal(now, false);
			return Result::Delivered;
		}
		if (!view || !view->active || view->layout != request.layout || state.stop ||
			!view->IsFresh(now) || now > request.deadline ||
			GetForegroundWindow() != state.game || !AtPoint(request.observed)) return Result::Outside;

		if (const auto target = request.localPositionTarget) {
			if (!lastLocal || !state.localGameCursorMasked || request.physicalSequence != state.physical ||
				(target != view->guard && !OwnsGameWindow(target)) || WindowFromPoint(request.target) != target)
				return Result::Outside;
			// Once the picture takes over, the first placement can race an
			// already proposed physical move just like a native move packet.
			// Publish both endpoints before entering the reentrant API. The
			// linear device sample must confirm the displaced origin exactly.
			nativePlacement = InputCore::NativePlacement{
				LocalStamp(request.layout, DWORD(now)), request.observed, request.target, true};
			localPlacement = recentLocalPlacement = request.target;
			localPlacementTime = now;
			const auto clear = wil::scope_exit([this] { localPlacement.reset(); });
			if (SetPhysicalCursorPos(request.target.x, request.target.y)) return Result::Delivered;
			nativePlacement.reset();
			return Result::Rejected;
		}
		if (!InPicture(request.target, *view)) return Result::Outside;
		if (request.hardwareSequence != state.hardwareSequence.load(std::memory_order_acquire))
			return Result::Outside;
		if (request.stationary || request.correctionUntil) {
			if ((request.stationary && !SamePoint(request.target, request.observed)) || !RefreshAllowed(request))
				return Result::Outside;
			auto input = PointerPacket(request.target);
			if (!input) return Result::Rejected;
			if (request.cursorSampleWindow && (!view->parked ||
				view->parked->dragging || !SamePoint(*lastLocal, view->parked->visual) ||
				!SamePoint(request.target, view->parked->native) || !OwnsGameWindow(request.cursorSampleWindow) ||
				!cursorMask.ClaimLocal(request.deadline))) return Result::Outside;
			// The hook rechecks the live point while Windows accepts this
			// report, so a later hardware move cannot be displaced.
			input->mi.dwExtraInfo = OwnCursorRefresh;
			refreshObserved = false;
			cursorRefresh = request;
			const auto clear = wil::scope_exit([this] { cursorRefresh.reset(); });
			// SendInput can return success for a packet our own hook rejected.
			const bool sent = SendInput(1, &*input, sizeof(INPUT)) == 1;
			return sent && refreshObserved ? Result::Delivered : Result::Rejected;
		}
		return SendPointer(request.target) ? Result::Delivered : Result::Rejected;
	}

	VnPointerRelay::DeliveryResult DeliverNativePress(const VnPointerRelay::DeliveryRequest& request) noexcept {
		using Result = VnPointerRelay::DeliveryResult;
		const DWORD activity = MAKELONG(request.message, request.buttonData);
		const auto* button = TrackedButton(activity);
		if (!button || !MatchesDeliveryInput(state, request))
			return Result::Outside;

		if (delivery) {
			if (delivery->Accepted() && GetAsyncKeyState(button->virtualKey) < 0) return Result::Delivered;
			return nativeInput.FinishedWithoutInput() ? Result::Rejected : Result::Pending;
		}
		if (nativeInput.Busy()) return Result::Pending;
		if (GetAsyncKeyState(button->virtualKey) < 0) return Result::Outside;

		DWORD free = 0;
		if (!state.buttonToRelease.compare_exchange_strong(free, activity, std::memory_order_acq_rel))
			return Result::Outside;

		const ULONG_PTR tag = NextNativePacketTag();
		INPUT input{};
		input.type = INPUT_MOUSE;
		input.mi.dwFlags = button->press;
		input.mi.mouseData = button->data;
		input.mi.dwExtraInfo = tag;
		delivery = NativeDelivery{request, activity, tag};
		if (nativeInput.Queue(request, activity, input)) return Result::Pending;

		auto owned = activity;
		state.buttonToRelease.compare_exchange_strong(owned, 0, std::memory_order_acq_rel);
		return Result::Rejected;
	}

	ULONG_PTR NextNativePacketTag() noexcept {
		return NativePacketTag | (++nativePacketSequence & NativePacketSequenceMask);
	}

	bool ScopedTargetCurrent(const VnPointerRelay::DeliveryRequest& request, DWORD activity, POINT point, bool moving) const noexcept {
		POINT native{};
		return SamePoint(point, request.position) && GetTickCount64() <= request.deadline &&
			!state.stop && state.views.Current().Allows(request.layout) && state.buttonToRelease == activity &&
			MatchesDeliveryInput(state, request) && state.physical == request.physicalSequence &&
			GetForegroundWindow() == state.game && GetPhysicalCursorPos(&native) &&
			NativeDelivery::MatchesPixel(request, native, moving, state.localGameCursorMasked) && WindowFromPoint(request.position) == request.hit;
	}

	bool AcceptNativePacket(UINT message, const MSLLHOOKSTRUCT& mouse) noexcept {
		if (delivery && mouse.dwExtraInfo == delivery->tag) {
			auto& packet = *delivery;
			const auto step = packet.Inspect(mouse.dwExtraInfo, message, HIWORD(mouse.mouseData));
			if (step == NativeDelivery::Step::Reject) return false;
			if (packet.Release()) {
				const auto* button = TrackedButton(packet.activity);
				if (!button || GetAsyncKeyState(button->virtualKey) >= 0) return false;
			}
			const bool moving = message == WM_MOUSEMOVE;
			if (!ScopedTargetCurrent(packet.request, packet.activity, mouse.pt, moving)) {
				packet.Refused(step, GetTickCount64());
				return false;
			}
			if (moving) {
				if (packet.request.moveFrom) {
					recentLocalPlacement = mouse.pt;
					localPlacementTime = GetTickCount64();
					nativePlacement = InputCore::NativePlacement::Hover(
						LocalStamp(packet.request.layout, mouse.time), *packet.request.moveFrom, mouse.pt, nativePlacement);
				} else {
					nativePlacement.reset();
				}
			}
			packet.Applied(step);
			return true;
		}
		if (localDesktopExit && localDesktopExit->tag == mouse.dwExtraInfo) {
			auto& exit = *localDesktopExit;
			const auto& packet = exit.packets[exit.read];
			if (exit.passedHook || message != packet.message || HIWORD(mouse.mouseData) != packet.data ||
				state.stop || state.physical != exit.sequence || GetTickCount64() > exit.deadline ||
				!SamePoint(mouse.pt, exit.point) || !AtPoint(exit.point) || WindowFromPoint(exit.point) != exit.hit) return false;
			exit.passedHook = true;
			// A native release may have completed while the replay was in flight.
			if (packet.release) {
				if (GetAsyncKeyState(packet.release->virtualKey) >= 0) return false;
				desktopRelease = DesktopRelease{exit.point, exit.hit, packet.release,
					GetTickCount64() + VnPointerRelay::MaxPressAge, mouse.dwExtraInfo};
			}
			return true;
		}
		if (cleanupRelease && mouse.dwExtraInfo == cleanupRelease->tag &&
			state.buttonToRelease == cleanupRelease->activity &&
			MatchesNativeInput(state, cleanupRelease->hardware, cleanupRelease->deferred) &&
			GetTickCount64() <= cleanupRelease->deadline) {
			const auto* button = TrackedButton(cleanupRelease->activity);
			return button && message == button->up && HIWORD(mouse.mouseData) == button->data &&
				GetAsyncKeyState(button->virtualKey) < 0;
		}
		return false;
	}

	VnPointerRelay::DeliveryResult DeliverButtonRelease(const VnPointerRelay::DeliveryRequest& request) noexcept {
		using Result = VnPointerRelay::DeliveryResult;
		auto armed = state.buttonToRelease.load(std::memory_order_acquire);
		const auto* button = TrackedButton(armed);
		if (!button || button->data != request.buttonData || request.message != button->up)
			return Result::Outside;

		if (!MatchesDeliveryInput(state, request) || (delivery && armed != delivery->activity))
			return Result::Outside;
		if (GetAsyncKeyState(button->virtualKey) >= 0) {
			state.buttonToRelease.compare_exchange_strong(armed, 0, std::memory_order_acq_rel);
			return Result::Delivered;
		}
		const auto now = GetTickCount64();
		if (!delivery) delivery = NativeDelivery{request, armed};
		if (!delivery->CanSendRelease(now) || nativeInput.Busy()) return Result::Pending;
		// The low-level hook sees a packet before Windows applies its state.
		// Only retry a queued release that never reached the hook.
		const ULONG_PTR tag = NextNativePacketTag();
		INPUT input{};
		input.type = INPUT_MOUSE;
		input.mi.dwFlags = button->release;
		input.mi.mouseData = button->data;
		input.mi.dwExtraInfo = tag;
		if (nativeInput.Queue(request, armed, input)) {
			delivery->SubmittedRelease(tag, now);
		}
		return Result::Pending;
	}

	VnPointerRelay::DeliveryResult DeliverMouse(const VnPointerRelay::DeliveryRequest& request) noexcept {
		using Result = VnPointerRelay::DeliveryResult;
		if (request.unroutedHardwareSequence && delivery && !delivery->Motion() && delivery->Accepted()) {
			// The hook already validated the event's recipient and pixel. Keep
			// that hit region open while Windows applies the accepted edge.
			const DWORD activity = state.buttonToRelease.load(std::memory_order_acquire);
			const auto* button = TrackedButton(activity);
			if (!button || state.stop || !state.views.Current().Allows(request.layout) ||
				state.physical != request.physicalSequence || GetForegroundWindow() != state.game ||
				!MatchesDeliveryInput(state, request))
				return Result::Outside;
			if (nativeInput.Busy() || (GetAsyncKeyState(button->virtualKey) < 0) != request.Press())
				return GetTickCount64() <= request.AcknowledgeBy() ?
					Result::Pending : Result::Outside;
			if (!request.Press()) {
				auto owned = activity;
				if (!state.buttonToRelease.compare_exchange_strong(owned, 0, std::memory_order_acq_rel))
					return Result::Outside;
			}
			return Result::Delivered;
		}
		if (request.originalRelease || (delivery && delivery->Release() && delivery->Accepted())) {
			// A release already passed through the hook. The game may drop
			// capture, change the hit window, or close a popup before the
			// asynchronous key state changes. Acknowledge this exact edge,
			// never revalidate it as a new dispatch or send a second up.
			auto activity = state.buttonToRelease.load(std::memory_order_acquire);
			const auto* button = TrackedButton(activity);
			if (!button || request.message != button->up || request.buttonData != button->data ||
				request.physicalSequence != state.physical.load(std::memory_order_acquire) ||
				!MatchesDeliveryInput(state, request) || state.stop || !state.views.Current().Allows(request.layout) ||
				GetForegroundWindow() != state.game)
				return Result::Outside;
			if (GetAsyncKeyState(button->virtualKey) < 0)
				return GetTickCount64() <= request.AcknowledgeBy() ? Result::Pending : Result::Outside;
			return state.buttonToRelease.compare_exchange_strong(activity, 0, std::memory_order_acq_rel) ?
				Result::Delivered : Result::Outside;
		}
		const auto view = ReadView();
		const auto now = GetTickCount64();
		if (!view || !view->active || view->layout != request.layout ||
			!view->IsFresh(now) || now > request.deadline ||
			request.physicalSequence != state.physical.load(std::memory_order_acquire) ||
			GetForegroundWindow() != state.game) return Result::Outside;

		POINT native{};
		if (!GetPhysicalCursorPos(&native) || !NativeDelivery::MatchesPixel(request, native, true, state.localGameCursorMasked))
			return Result::Outside;
		HWND target = WindowFromPoint(request.position);
		if (target != request.hit) return Result::Outside;

		GUITHREADINFO info{sizeof(info)};
		if (!GetGUIThreadInfo(0, &info)) return Result::Rejected;
		if (state.receiverLeaveOnly) {
			// Queue the receiver's leave while Windows still records the correct
			// native position. The guard keeps the later desktop restore away
			// from that window.
			if (request.message != WM_MOUSELEAVE || !view->guard || target != view->guard ||
				info.hwndCapture || !OwnsGameWindow(state.game) || state.stop ||
				GetForegroundWindow() != state.game || !AtPoint(native)) return Result::Outside;
			return PostMessageW(state.game, WM_MOUSELEAVE, 0, 0) ? Result::Delivered : Result::Rejected;
		}
		const auto activity = state.buttonToRelease.load(std::memory_order_acquire);
		const auto* heldButton = TrackedButton(activity);
		const bool capturedRelease = heldButton && request.message == heldButton->up && request.buttonData == heldButton->data &&
			target == view->guard && OwnsGameWindow(info.hwndCapture);
		if (!OwnsGameWindow(target) && !capturedRelease) return Result::Outside;
		if (info.hwndCapture) {
			if (!OwnsGameWindow(info.hwndCapture)) return Result::Outside;
			target = info.hwndCapture;
		}

		if (request.message != WM_MOUSEMOVE) {
			POINT confirmedPoint{};
			if (state.stop || !state.views.Current().Allows(request.layout) || GetTickCount64() > request.deadline ||
				GetForegroundWindow() != state.game || !GetPhysicalCursorPos(&confirmedPoint) ||
				(!SamePoint(native, confirmedPoint) && !(delivery && delivery->OwnsTransition(native, confirmedPoint, state.localGameCursorMasked))) ||
				request.physicalSequence != state.physical.load(std::memory_order_acquire)) return Result::Outside;
			return request.Press() ? DeliverNativePress(request) : DeliverButtonRelease(request);
		}

		if (request.unroutedHardwareSequence) {
			// Preserve order even during a drag. Dispatch off the hook thread
			// and observe this packet before the next edge can take its place.
			if (!MatchesDeliveryInput(state, request)) return Result::Outside;
			if (nativeInput.Busy()) return Result::Pending;
			if (delivery) {
				if (nativeInput.FinishedWithoutInput()) return Result::Rejected;
				if (!delivery->Accepted() || !SamePoint(native, request.position)) return Result::Pending;
				lastHoverDelivery = request;
				return Result::Delivered;
			}
			auto input = PointerPacket(request.position);
			if (!input) return Result::Rejected;
			input->mi.dwExtraInfo = NextNativePacketTag();
			delivery = NativeDelivery{request, activity, input->mi.dwExtraInfo};
			return nativeInput.Queue(request, activity, *input) ? Result::Pending : Result::Rejected;
		}
		POINT clientPoint = native;
		const auto previousDpi = SetThreadDpiAwarenessContext(GetWindowDpiAwarenessContext(target));
		if (!previousDpi) return Result::Rejected;
		const bool mapped = PhysicalToLogicalPointForPerMonitorDPI(target, &clientPoint) && ScreenToClient(target, &clientPoint);
		SetThreadDpiAwarenessContext(previousDpi);
		if (!mapped || clientPoint.x < SHRT_MIN || clientPoint.x > SHRT_MAX ||
			clientPoint.y < SHRT_MIN || clientPoint.y > SHRT_MAX)
			return Result::Rejected;

		constexpr std::pair<int, WPARAM> keys[] = {
			{VK_LBUTTON, MK_LBUTTON}, {VK_RBUTTON, MK_RBUTTON}, {VK_MBUTTON, MK_MBUTTON},
			{VK_XBUTTON1, MK_XBUTTON1}, {VK_XBUTTON2, MK_XBUTTON2}, {VK_SHIFT, MK_SHIFT}, {VK_CONTROL, MK_CONTROL}
		};
		WPARAM modifiers = 0;
		for (auto [key, flag] : keys) if (GetAsyncKeyState(key) < 0) modifiers |= flag;
		if (state.stop || !state.views.Current().Allows(request.layout) ||
			GetForegroundWindow() != state.game || !OwnsGameWindow(target) ||
			request.physicalSequence != state.physical.load(std::memory_order_acquire)) return Result::Outside;
		if (!PostMessageW(target, WM_MOUSEMOVE, modifiers, MAKELPARAM(clientPoint.x, clientPoint.y))) return Result::Rejected;
		lastHoverDelivery = request;
		return Result::Delivered;
	}

	void ReleaseOwnedButton(DWORD deferred = 0) noexcept {
		auto owned = state.buttonToRelease.load(std::memory_order_acquire);
		const auto* button = TrackedButton(owned);
		if (!button || GetAsyncKeyState(button->virtualKey) >= 0) {
			cleanupRelease.reset();
			if (button) state.buttonToRelease.compare_exchange_strong(owned, 0, std::memory_order_acq_rel);
			return;
		}
		const auto now = GetTickCount64();
		const DWORD hardware = state.hardwareSequence.load(std::memory_order_acquire);
		if (nativeInput.Busy() || (cleanupRelease && cleanupRelease->activity == owned &&
			MatchesNativeInput(state, cleanupRelease->hardware, cleanupRelease->deferred) &&
			now <= cleanupRelease->deadline)) return;
		if (deferred && !MatchesNativeInput(state, hardware, deferred)) {
			cleanupRelease.reset();
			return;
		}

		// Focus can change during a drag. Release only the button owned by
		// the relay, without moving the user's pointer or sending a new press.
		const ULONG_PTR tag = NextNativePacketTag();
		const auto deadline = (deferred && deferredMove && deferredMove->sequence == deferred)
			? deferredMove->deadline : now + 35;
		if (now >= deadline) return;
		INPUT input{};
		input.type = INPUT_MOUSE;
		input.mi.dwFlags = button->release;
		input.mi.mouseData = button->data;
		input.mi.dwExtraInfo = tag;
		cleanupRelease = CleanupRelease{owned, hardware, deferred, deadline, tag};
		if (!nativeInput.QueueCleanup(owned, hardware, deferred, deadline, input)) cleanupRelease.reset();
	}

	void ReportPhysicalInput(UINT message) noexcept {
		if (lastRemote) localAllowedAt = GetTickCount64() + 500;
		lastRemote.reset();
		lastLocal.reset();
		localStream.Reset();
		lastHoverDelivery.reset();
		nativePlacement.reset();
		held = skippedPresses = 0;
		state.physicalEvent.store(message, std::memory_order_relaxed);
		state.physical.fetch_add(1, std::memory_order_release);
		SetEvent(notify);
	}

	bool BufferPhysicalMove(const MSLLHOOKSTRUCT& mouse, POINT origin, ULONGLONG now) noexcept {
		POINT actual{};
		const DWORD layout = state.views.Current().layout;
		if (GetForegroundWindow() != state.game || !GetPhysicalCursorPos(&actual) ||
			!state.views.Current().Allows(layout)) return false;
		const DWORD physical = state.physical.load(std::memory_order_acquire);
		const DWORD hardware = state.hardwareSequence.load(std::memory_order_acquire);
		if (deferredMove) {
			auto& move = *deferredMove;
			if (physical == move.sequence && layout == move.layout &&
				(now < move.deadline || (submittingReturn && move.followsReturn)) &&
				(move.retireTouch || SamePoint(actual, move.before) ||
					(move.followsReturn && SamePoint(actual, move.visual)))) {
				// Finishing an older hover may still move the hidden Windows
				// pointer inside the game. Keep the displayed position as origin.
				move.latest = mouse.pt;
				move.lastHardware = hardware;
				move.messageTime = mouse.time;
				move.observed.reset();
				POINT delta{mouse.pt.x - actual.x, mouse.pt.y - actual.y};
				if (move.retireTouch || move.followsReturn) {
					move.latestHardwareMotion = RecordHardwareMotion(mouse.pt, origin, layout);
					delta = move.latestHardwareMotion->RelativeDelta();
				}
				move.displacement.x += delta.x;
				move.displacement.y += delta.y;
				return true;
			}
		}

		if (!pendingReturn || physical != pendingReturn->sequence || layout != pendingReturn->layout) return false;
		const auto& move = *pendingReturn;
		const bool localExit = move.desktopMotionSequence.has_value();
		if (localExit && !deferredMove && !submittingReturn && SamePoint(actual, move.target)) {
			ConfirmDeferredReturn();
			return false;
		}
		if ((!submittingReturn && now >= move.deadline) || (!localExit && !SamePoint(actual, move.before))) return false;

		// Hold the next report until its raw device data distinguishes relative motion
		// from an absolute point. The desktop may still be at the previous origin.
		// Windows can prepare a relative report from the submitted position
		// before the hook reads the cursor at the old position.
		const auto motion = RecordHardwareMotion(mouse.pt, origin, layout);
		deferredMove = DeferredMove{move.before, mouse.pt, motion.RelativeDelta(), move.target, layout, physical,
			submittingReturn ? now + 18 : move.deadline, mouse.time, false, true, std::nullopt, hardware, localExit, motion};
		return true;
	}


	void RecordRemoteDesktopExit(POINT point, const View& view, ULONGLONG now) noexcept {
		if (remoteDesktopExit || !lastRemote || held || state.buttonToRelease || PtInRect(&view.picture, point)) return;
		const auto native = ConfirmedNativePoint(*lastRemote, view, false);
		const HWND hit = WindowFromPoint(point);
		if (!native || !hit || OwnsGameWindow(hit) || !CursorHiddenAt(*native)) return;
		remoteDesktopExit = RemoteDesktopExit{*native, point, view.picture, hit, now + RemoteExitLifetime};

		// Retire the worker's touch even when the destination belongs to an
		// unrelated desktop window and no leave reaches our input surface.
		const VnPointerRelay::Report leave{ .position = point, .message = WM_MOUSELEAVE,
			.physicalSequence = state.physical.load(std::memory_order_relaxed), .layout = view.layout, .enqueuedAt = now };
		if (state.channel.Push(leave, false, false)) SetEvent(notify);
	}

	void FollowRemoteDesktopMove(POINT point, HWND foreground, ULONGLONG now) noexcept {
		if (!remoteDesktopExit) return;
		auto& exit = *remoteDesktopExit;
		const HWND hit = WindowFromPoint(point);
		if (now > exit.deadline || PtInRect(&exit.picture, point) || !hit || OwnsGameWindow(hit) ||
			(foreground != state.game && foreground != GetAncestor(hit, GA_ROOT))) {
			remoteDesktopExit.reset();
			return;
		}
		exit.point = point;
		exit.hit = hit;
	}

	bool IsRetiredTouchMove(const MSLLHOOKSTRUCT& mouse, ULONGLONG now) const noexcept {
		if (!remoteDesktopExit || !(mouse.flags & LLMHF_INJECTED)) return false;
		const auto& exit = *remoteDesktopExit;
		// Only the promoted move at the abandoned game pixel is stale.
		// The incoming remote input, or any subsequent physical input, owns the cursor.
		const HWND foreground = GetForegroundWindow();
		return now <= exit.deadline && SamePoint(mouse.pt, exit.native) && AtPoint(exit.point) &&
			WindowFromPoint(exit.point) == exit.hit &&
			(foreground == state.game || foreground == GetAncestor(exit.hit, GA_ROOT));
	}

	// A direct edge reaches Windows and is also in our stream. Only a
	// completely unhandled report invalidates a queued local gesture.
	enum class Disposition : uint8_t { Unhandled, Consumed, Direct };

	Disposition QueueLogicalInput(UINT message, DWORD data, POINT proposed, POINT physical,
		const View& view, ULONGLONG now, bool local, bool inPhysicalHook = false) noexcept {
		const WORD mouseData = HIWORD(data);
		auto& pointer = local ? lastLocal : lastRemote;

		POINT logical = proposed;
		const auto* button = FindButtonTransition(message, mouseData);
		const uint32_t bit = button ? ButtonBit(*button) : 0;
		const bool down = button && message == button->down;
		const bool up = button && message == button->up;
		if (message == WM_MOUSEMOVE) {
			if (!local && !InPicture(logical, view)) {
				// Preserve the Windows desktop's own hit-testing and coordinates.
				// Its captured cursor is redundant while a remote pointer is active.
				cursorMask.ClaimRemote();
				RecordRemoteDesktopExit(logical, view, now);
				if (!held) pointer.reset();
				return Disposition::Unhandled;
			}
			if (!local && !pointer && !cursorMask.Remote()) {
				POINT origin{};
				if (GetPhysicalCursorPos(&origin) && !PtInRect(&view.picture, origin))
					cursorMask.ClaimRemote();
			}
		} else {
			if (!button && message != WM_MOUSEWHEEL && message != WM_MOUSEHWHEEL) return Disposition::Unhandled;
			if (skippedPresses & bit) {
				if (up) skippedPresses &= ~bit;
				return Disposition::Consumed;
			}
			if (!pointer || (up && !(held & bit))) {
				if (!local && !InPicture(physical, view)) cursorMask.ClaimRemote();
				return Disposition::Unhandled;
			}
			logical = *pointer;
			if (!InPicture(logical, view) && !up && !(local && held)) {
				if (!local) cursorMask.ClaimRemote();
				return Disposition::Unhandled;
			}
		}

		const auto waiting = state.channel.Waiting();
		const auto maxPressAge = local ? VnPointerRelay::LocalMaxPressAge : VnPointerRelay::MaxPressAge;
		if (down && !waiting && !state.buttonToRelease && now - mostRecentPress > maxPressAge)
			held = 0;
		if (message == WM_MOUSEMOVE && !waiting && pointer && SamePoint(*pointer, logical)) {
			// Some tablets send an identical absolute move before BOTH
			// edges. Do not queue a synthetic drag in front of a release.
			// A pending placement, a different pixel or a new owner must
			// still go through the normal motion path.
			if (local && cursorMask.Local() && state.localGameCursorMasked &&
				view.parked && view.parked->dragging == bool(held) &&
				state.channel.IsSettled(view.parked->nativeEdgeTicket) &&
				SamePoint(view.parked->visual, logical) && AtPoint(view.parked->native))
				return Disposition::Consumed;
			if (!held) {
				const auto native = ConfirmedNativePoint(logical, view, false);
				if (native && ((local && cursorMask.Local()) || CursorSuppressedAt(*native))) return Disposition::Consumed;
			}
		}
		// Both edges keep the same owner, including when motion between
		// them has to go through the projection.
		const bool originalButton = !waiting && (!local || (inPhysicalHook && view.IsFresh(now))) &&
			((down && !held && !state.buttonToRelease) || up) &&
			CanPassOriginalButton(message, mouseData, physical, logical, view, up, local);
		if (originalButton && down) {
			state.buttonToRelease.store(MAKELONG(message, mouseData), std::memory_order_release);
		}
		if (message == WM_MOUSEMOVE) {
			pointer = logical;
			if (local) cursorMask.ClaimLocal(now + View::Lifetime);
		}
		const VnPointerRelay::Report event{ .position = logical, .message = message, .data = data,
			.physicalSequence = state.physical.load(std::memory_order_relaxed), .layout = view.layout,
			.originalButton = originalButton, .enqueuedAt = now, .localMouse = local,
			.unroutedHardwareSequence = state.unroutedHardwareSequence.load(std::memory_order_relaxed) };
		if (!state.channel.Push(event, up, message == WM_MOUSEMOVE && !held)) {
			if (down && !(held & bit)) skippedPresses |= bit;
			if (up || originalButton) {
				// A saturated channel must retire any in-flight native press.
				held &= ~bit;
				state.queueOverflow.fetch_add(1, std::memory_order_release);
				SetEvent(notify);
			}
			return Disposition::Consumed;
		}
		SetEvent(notify);
		if (down) {
			held |= bit;
			mostRecentPress = now;
		}
		if (up) {
			held &= ~bit;
			if (originalButton && !local && !held)
				remoteUp = InputCore::ReleasedHover{physical, logical, view.layout, event.physicalSequence,
					state.hardwareSequence.load(std::memory_order_relaxed) + 1,
					DWORD(MAKELONG(button->down, button->data)), now};
		}
		return originalButton ? Disposition::Direct : Disposition::Consumed;
	}

	const TrackableButton* RawLocalRelease(USHORT flags) const noexcept {
		if (!lastLocal || !held || !flags) return nullptr;
		for (const auto& button : TrackableButtons) {
			const auto releaseFlag = uint32_t(RI_MOUSE_LEFT_BUTTON_UP) << (2 * (&button - TrackableButtons));
			if ((held & ButtonBit(button)) && (flags & releaseFlag)) return &button;
		}
		return nullptr;
	}

	InputCore::Epoch LocalEpoch(DWORD layout) const noexcept {
		return {layout, state.physical.load(std::memory_order_relaxed),
			state.unroutedHardwareSequence.load(std::memory_order_relaxed)};
	}

	InputCore::Stamp LocalStamp(DWORD layout, DWORD time) const noexcept {
		return {InputCore::MonotonicMillis(), time, LocalEpoch(layout)};
	}

	void AdvanceLocalMotion(HWND rawWindow) noexcept {
		const auto deadline = localStream.Deadline();
		if (!deadline || InputCore::MonotonicMillis() < deadline) return;
		// Draining sent hooks or delivering a native packet can make
		// WM_INPUT available after the pump's final PeekMessage. Give
		// one queued packet a chance to confirm the burst before using
		// the fallback. No extra wait or unbounded drain under load.
		MSG message{};
		if (rawWindow && PeekMessageW(&message, rawWindow, WM_INPUT, WM_INPUT, PM_REMOVE))
			DispatchMessageW(&message);
		if (!localStream.Deadline()) return;
		const auto stamp = LocalStamp(currentLayout, 0);
		if (stamp.now >= localStream.Deadline())
			ApplyLocal(localStream.Advance(stamp), stamp.epoch);
	}

	// The core has already advanced its state. Only this adapter may touch
	// Windows. Re-check ownership if delivering motion caused a desktop exit.
	void ApplyLocal(const InputCore::Commands& command, InputCore::Epoch epoch) noexcept {
		const auto moved = command.movement != InputCore::Movement::None;
		if ((!moved && !command.priorEdge.message) || !lastLocal) return;
		const auto now = GetTickCount64();
		const auto view = ReadViewForInput(now, true);
		if (!view || !view->active || (!view->IsFresh(now) && !CanBufferLocal(*view, now)) || state.stop ||
			LocalEpoch(view->layout) != epoch || GetForegroundWindow() != state.game) {
			lastLocal.reset();
			localStream.Reset();
			return;
		}
		if (moved) CommitLocalMotion(command, *view, now);
		const auto& edge = command.priorEdge;
		if (!edge.message) return;
		// A pending press follows its motion across the picture boundary.
		// Hand it to the existing desktop replay queue only on that exit.
		if (moved && localDesktopExit && localDesktopExit->sequence == epoch.physical + 1 &&
			HoldDesktopButton(edge.message, edge.data)) return;
		if (lastLocal && !state.stop && state.views.Current().layout == epoch.layout &&
			LocalEpoch(view->layout) == epoch && GetForegroundWindow() == state.game)
			QueueLogicalInput(edge.message, edge.data, *lastLocal, edge.physical, *view, now, true);
	}

	void CommitLocalMotion(const InputCore::Commands& motion, const View& view, ULONGLONG now) noexcept {
		const bool absolute = motion.movement == InputCore::Movement::Absolute;
		const auto add = [](LONG origin, LONG delta) {
			return LONG(std::clamp<int64_t>(int64_t(origin) + delta, LONG_MIN, LONG_MAX));
		};
		const POINT delta = motion.position;
		POINT visual = absolute ? motion.position :
			POINT{add(lastLocal->x, delta.x), add(lastLocal->y, delta.y)};
		if (InPicture(visual, view) || held) {
			QueueLogicalInput(WM_MOUSEMOVE, 0, visual, motion.before, view, now, true);
			return;
		}
		// Never schedule a desktop exit using an old picture boundary.
		// Give back the next hardware report if the player is unresponsive.
		if (!view.IsFresh(now)) {
			ReportPhysicalInput(WM_MOUSEMOVE);
			return;
		}
		if (!MonitorFromPoint(visual, MONITOR_DEFAULTTONULL)) {
			MONITORINFO monitor{sizeof(monitor)};
			if (GetMonitorInfoW(MonitorFromPoint(visual, MONITOR_DEFAULTTONEAREST), &monitor)) {
				visual.x = std::clamp(visual.x, monitor.rcMonitor.left, monitor.rcMonitor.right - 1);
				visual.y = std::clamp(visual.y, monitor.rcMonitor.top, monitor.rcMonitor.bottom - 1);
			}
		}
		POINT physical{};
		if (!GetPhysicalCursorPos(&physical)) return;
		const DWORD sequence = state.physical.load(std::memory_order_relaxed) + 1;
		const HWND hit = WindowFromPoint(visual);
		localDesktopExit = LocalDesktopExit{visual, hit, sequence, now + VnPointerRelay::MaxPressAge};
		deferredMove = DeferredMove{physical, visual, {}, visual, view.layout, sequence,
			now + VnPointerRelay::MaxPressAge, motion.time, false, true, ObservedMove{visual, absolute},
			state.hardwareSequence.load(std::memory_order_relaxed), true};
		state.committedPhysical = 0;
		state.desktopMove.store(sequence, std::memory_order_release);
		state.deferredPhysical.store(sequence, std::memory_order_release);
		// Publish the handoff after its destination and touch retirement are visible.
		ReportPhysicalInput(WM_MOUSEMOVE);
	}

	bool HoldDesktopButton(UINT message, DWORD data) noexcept {
		if (!localDesktopExit) return false;
		auto& exit = *localDesktopExit;
		if (exit.read == exit.count && !exit.tag && state.committedPhysical == exit.sequence &&
			AtPoint(exit.point) && WindowFromPoint(exit.point) == exit.hit) return false;
		INPUT packet{};
		packet.type = INPUT_MOUSE;
		const TrackableButton* tracked = nullptr;
		switch (message) {
		case WM_MOUSEWHEEL: packet.mi.dwFlags = MOUSEEVENTF_WHEEL; break;
		case WM_MOUSEHWHEEL: packet.mi.dwFlags = MOUSEEVENTF_HWHEEL; break;
		default:
			for (const auto& button : TrackableButtons) {
				if ((message == button.down || message == button.up) &&
					(!button.data || HIWORD(data) == button.data)) {
					packet.mi.dwFlags = message == button.down ? button.press : button.release;
					tracked = &button;
					break;
				}
			}
			break;
		}
		if (!packet.mi.dwFlags) return false;
		if (tracked) {
			// A desktop handoff can see the same edge again before its queued
			// input reaches Windows. Keep alternating edges and all wheel detents.
			for (size_t index = exit.count; index > 0; --index) {
				const auto& previous = exit.packets[index - 1];
				if ((previous.message == tracked->down || previous.message == tracked->up) &&
					(!tracked->data || previous.data == tracked->data)) {
					if (previous.message == message) return true;
					break;
				}
			}
		}
		packet.mi.mouseData = DWORD(int(SHORT(HIWORD(data))));
		// The user's move and button can arrive in a single hardware report.
		// Keep the button queued until the same confirmed desktop window has the pointer.
		if (exit.count < exit.packets.size()) {
			const auto* release = tracked && message == tracked->up ? tracked : nullptr;
			exit.packets[exit.count++] = {packet, message, HIWORD(data), release};
		}
		return true;
	}

	bool AlreadyReplayedDesktopRelease(UINT message, const MSLLHOOKSTRUCT& mouse, ULONGLONG now) noexcept {
		if (!desktopRelease) return false;
		const auto& release = *desktopRelease;
		if (now > release.deadline) {
			desktopRelease.reset();
			return false;
		}
		if (release.button->data && HIWORD(mouse.mouseData) != release.button->data) return false;
		if (message == release.button->down) {
			desktopRelease.reset();
			return false;
		}
		// A short physical click may reach the hook again after the scoped
		// desktop replay has already cleared the button at the same window.
		return message == release.button->up && SamePoint(mouse.pt, release.point) &&
			AtPoint(release.point) && WindowFromPoint(release.point) == release.hit;
	}

	void RefreshDesktopTargetCursor(const LocalDesktopExit& exit) const noexcept {
		CURSORINFO cursor{sizeof(cursor)};
		if (!GetCursorInfo(&cursor) || !SamePoint(cursor.ptScreenPos, exit.point) ||
			((cursor.flags & CURSOR_SHOWING) && !(cursor.flags & CURSOR_SUPPRESSED) && cursor.hCursor)) return;
		POINT logical = exit.point;
		DWORD_PTR hit = HTNOWHERE;
		if (PhysicalToLogicalPointForPerMonitorDPI(exit.hit, &logical) &&
			SendMessageTimeoutW(exit.hit, WM_NCHITTEST, 0, MAKELPARAM(logical.x, logical.y),
				SMTO_ABORTIFHUNG | SMTO_BLOCK, 12, &hit) && SHORT(hit) >= HTCLIENT &&
			AtPoint(exit.point) && WindowFromPoint(exit.point) == exit.hit) {
			// Request the receiving window's own cursor after touch is retired.
			// Neither this message nor the hit test changes the physical point.
			PostMessageW(exit.hit, WM_SETCURSOR, WPARAM(exit.hit), MAKELPARAM(SHORT(hit), WM_MOUSEMOVE));
		}
	}

	void AdvanceDesktopExit() noexcept {
		if (!localDesktopExit) return;
		auto& exit = *localDesktopExit;
		const auto now = GetTickCount64();
		if (state.stop || now > exit.deadline || state.physical != exit.sequence || !exit.hit) {
			localDesktopExit.reset();
			return;
		}
		if (exit.tag) {
			if (nativeInput.Busy() || (!exit.passedHook && !nativeInput.FinishedWithoutInput() && now < exit.packetAckAt)) return;
			exit.tag = 0;
			if (exit.passedHook) {
				++exit.read;
				exit.retried = false;
			} else if (std::exchange(exit.retried, true)) {
				localDesktopExit.reset();
				return;
			}
		}
		if (state.committedPhysical != exit.sequence || !AtPoint(exit.point) || WindowFromPoint(exit.point) != exit.hit) {
			if (exit.cursorReadyAt) localDesktopExit.reset();
			return;
		}
		if (!exit.cursorReadyAt) {
			exit.cursorReadyAt = now + 28;
			// Touch retirement and button dispatch have distinct deadlines.
			exit.deadline = now + VnPointerRelay::MaxPressAge;
		}
		if (exit.read == exit.count) {
			if (now >= exit.cursorReadyAt) {
				RefreshDesktopTargetCursor(exit);
				localDesktopExit.reset();
			}
			return;
		}
		auto packet = exit.packets[exit.read].input;
		packet.mi.dwExtraInfo = NextNativePacketTag();
		// A queued physical up must not invalidate its preceding down.
		// The hook checks the receiving window again before accepting each packet.
		if (nativeInput.QueueDesktop(exit.point, exit.hit, exit.sequence, exit.deadline, packet)) {
			exit.tag = packet.mi.dwExtraInfo;
			exit.packetAckAt = now + 22;
			exit.passedHook = false;
		}
	}

	// A quiet remote hover already identifies both ends of the projection.
	// Continue in display pixels and let the normal raw input stream classify
	// the first report. Returning Windows to the display pixel first can race
	// the tablet's final move and translate the same delta a second time.
	bool AdoptRemoteHover(UINT message, const MSLLHOOKSTRUCT& mouse, const std::optional<POINT>& origin,
		const View& view, ULONGLONG now) noexcept {
		if (!lastRemote || !rawMouse || lastLocal || held || skippedPresses ||
			deferredMove || pendingReturn || localDesktopExit || delivery || cleanupRelease ||
			nativeInput.Busy()) return false;
		if (message == WM_MOUSEMOVE) {
			if (!origin) return false;
		} else if (message != WM_MOUSEWHEEL && message != WM_MOUSEHWHEEL) {
			const auto* button = FindButtonTransition(message, HIWORD(mouse.mouseData));
			if (!button || message != button->down) return false;
		}
		const POINT native = origin.value_or(mouse.pt);
		const DWORD activity = state.buttonToRelease.load(std::memory_order_acquire);
		const auto waiting = state.channel.Waiting();
		if (activity || waiting || !view.ConfirmsHover(native, *lastRemote, now)) {
			if (!remoteUp || waiting > 1 || !remoteUp->Confirms(view, native, *lastRemote,
				state.physical.load(std::memory_order_acquire), state.hardwareSequence.load(std::memory_order_relaxed),
				activity, now)) return false;
			const auto* button = TrackedButton(remoteUp->activity);
			if (!button || GetAsyncKeyState(button->virtualKey) < 0) return false;
		}
		if (!InPicture(native, view) || !InPicture(*lastRemote, view) ||
			!AtPoint(native) || !cursorMask.AdoptLocal(now + View::Lifetime))
			return false;
		localStream.Reset();
		localAllowedAt = 0;
		lastLocal = std::exchange(lastRemote, std::nullopt);
		lastHoverDelivery.reset();
		nativePlacement.reset();
		return true;
	}

	std::optional<Disposition> RouteLocalMouse(UINT message, const MSLLHOOKSTRUCT& mouse,
		const std::optional<POINT>& origin, const View& view, ULONGLONG now) noexcept {
		if (!LocalRouteAvailable(now) && !AdoptRemoteHover(message, mouse, origin, view, now))
			return std::nullopt;
		if (message != WM_MOUSEMOVE) {
			const auto* button = FindButtonTransition(message, HIWORD(mouse.mouseData));
			const bool heldUp = button && message == button->up && lastLocal && (held & ButtonBit(*button));
			const auto stamp = LocalStamp(view.layout, mouse.time);
			using InputCore::ButtonOrder;
			const auto order = heldUp ? ButtonOrder::HeldUp :
				(button && message == button->down ? ButtonOrder::Press : ButtonOrder::Other);
			const auto commands = localStream.Button(stamp, {message, mouse.mouseData, mouse.pt}, order);
			ApplyLocal(commands, stamp.epoch);
			if (commands.route == InputCore::Route::ReleaseFirst && lastLocal)
				return QueueLogicalInput(message, mouse.mouseData, *lastLocal, mouse.pt, view, now, true, true);
			if (commands.route == InputCore::Route::Consumed) return Disposition::Consumed;
			if (HoldDesktopButton(message, mouse.mouseData)) return Disposition::Consumed;
			if (deferredMove) return std::nullopt;
			// A parked game pixel is already in source coordinates. If the local
			// history was lost, recover its displayed position before routing a click.
			const auto& parked = view.parked;
			const bool recovered = view.IsFresh(now) && parked && !parked->dragging && !held && !state.buttonToRelease &&
				(!lastLocal || (SamePoint(*lastLocal, mouse.pt) && !SamePoint(*lastLocal, parked->visual))) &&
				!state.channel.Waiting() &&
				SamePoint(mouse.pt, parked->native) && AtPoint(mouse.pt) &&
				OwnsGameWindow(WindowFromPoint(mouse.pt)) && InPicture(parked->visual, view);
			if (recovered) {
				lastLocal = parked->visual;
			} else if (!lastLocal && view.IsFresh(now) && InPicture(mouse.pt, view)) {
				QueueLogicalInput(WM_MOUSEMOVE, 0, mouse.pt, mouse.pt, view, now, true);
			}
			if (!lastLocal) return std::nullopt;
			const bool settled = !recovered && commands.movement == InputCore::Movement::None && !commands.priorEdge.message;
			return QueueLogicalInput(message, mouse.mouseData, *lastLocal, mouse.pt, view, now, true, settled);
		}
		if (!lastLocal) {
			const auto& parked = view.parked;
			if (origin && cursorMask.Local() && parked && SamePoint(*origin, parked->native) &&
				InPicture(parked->visual, view)) {
				// Rebuild local history at the displayed point before
				// classifying this physical report as relative or absolute.
				lastLocal = parked->visual;
			} else {
				if (!InPicture(mouse.pt, view)) return std::nullopt;
				return QueueLogicalInput(message, 0, mouse.pt, mouse.pt, view, now, true);
			}
		}
		if (!origin) return std::nullopt;
		const auto stamp = LocalStamp(view.layout, mouse.time);
		auto sample = RecordHardwareMotion(mouse.pt, *origin, view.layout);
		if (nativePlacement && !pendingReturn && state.localGameCursorMasked) {
			nativePlacement->Describe(sample, stamp, LinearPointer);
		}
		ApplyLocal(localStream.Motion(stamp, sample), stamp.epoch);
		return Disposition::Consumed;
	}

	bool Handle(UINT message, const MSLLHOOKSTRUCT& mouse) noexcept {
		if (mouse.dwExtraInfo == OwnCursorRefresh) {
			const bool reject = !cursorRefresh || message != WM_MOUSEMOVE || state.stop ||
				!state.views.Current().Allows(cursorRefresh->layout) || GetTickCount64() > cursorRefresh->deadline ||
				cursorRefresh->hardwareSequence != state.hardwareSequence || GetForegroundWindow() != state.game ||
				!SamePoint(mouse.pt, cursorRefresh->target) || !AtPoint(cursorRefresh->observed) ||
				!RefreshAllowed(*cursorRefresh);
			if (!reject) refreshObserved = true;
			return reject;
		}
		if (IsNativePacketTag(mouse.dwExtraInfo)) return !AcceptNativePacket(message, mouse);
		if (VnPointerRelay::IsPointerReturn(mouse.dwExtraInfo) ||
			(message == WM_MOUSEMOVE && ((localPlacement && SamePoint(mouse.pt, *localPlacement)) ||
				(positioningCursor && pendingReturn && SamePoint(mouse.pt, pendingReturn->target)))))
			return false;
		const bool hardware = !(mouse.flags & LLMHF_INJECTED) && (mouse.dwExtraInfo & OwnTouchMask) != OwnTouchValue;
		bool queuedLocalInput = false;
		const auto recordUnroutedInput = wil::scope_exit([&] {
			// A local report held inside the projection cannot change the real
			// cursor or button state while an older report is being replayed.
			if (hardware && !queuedLocalInput)
				state.unroutedHardwareSequence.fetch_add(1, std::memory_order_release);
		});
		std::optional<POINT> origin;
		if (hardware) {
			// Read the origin before any notification or hit-test can run a
			// queued programmatic placement during this physical report.
			POINT before{};
			if (message == WM_MOUSEMOVE && GetPhysicalCursorPos(&before)) origin = before;
			remoteDesktopExit.reset();
			RequestDesktopCursorRestore();
			state.lastHardwareTime.store(GetTickCount64(), std::memory_order_relaxed);
			const DWORD sequence = state.hardwareSequence.fetch_add(1, std::memory_order_release) + 1;
			if (message == WM_MOUSEMOVE) hardwareMotionSequence = sequence;
		}
		if (state.stop.load(std::memory_order_relaxed)) return false;
		const auto now = GetTickCount64();
		if ((mouse.dwExtraInfo & (OwnTouchMask | TouchMouseFlag)) == (OwnTouchValue | TouchMouseFlag)) {
			// The low bits carry a changing contact ID. A real touch button
			// ends the remote hover handoff.
			if (message == WM_MOUSEMOVE && IsRetiredTouchMove(mouse, now)) return true;
			if (message != WM_MOUSEMOVE) remoteDesktopExit.reset();
		}
		const auto* transition = message == WM_MOUSEMOVE ? nullptr :
			FindButtonTransition(message, HIWORD(mouse.mouseData));
		const bool matchingUp = transition && withheld.Take(*transition, message, now) && hardware;
		if (hardware && (AlreadyReplayedDesktopRelease(message, mouse, now) || HoldDesktopButton(message, mouse.mouseData)))
			return true;
		// A new physical button can arrive before the player's receipt for
		// an original remote up. Only a handoff into the same ordered queue
		// may keep that obligation. Otherwise the hardware owns the button.
		DWORD pendingRemoteUp = 0;
		if (hardware && (lastRemote || !lastLocal || deferredMove || pendingReturn)) {
			auto active = state.buttonToRelease.load(std::memory_order_acquire);
			if (const auto* button = TrackedButton(active); button && (message == button->down || message == button->up) &&
				(!button->data || HIWORD(mouse.mouseData) == button->data)) {
				if (lastRemote && remoteUp && remoteUp->activity == active && remoteUp->nextHardware == state.hardwareSequence)
					pendingRemoteUp = active;
				else
					state.buttonToRelease.compare_exchange_strong(active, 0, std::memory_order_acq_rel);
			}
		}
		const auto clearUnroutedUp = wil::scope_exit([&] {
			if (pendingRemoteUp && !queuedLocalInput)
				state.buttonToRelease.compare_exchange_strong(pendingRemoteUp, 0, std::memory_order_acq_rel);
		});
		if (hardware && (deferredMove || pendingReturn)) {
			if (origin && BufferPhysicalMove(mouse, *origin, now)) return true;
			if (deferredMove) ClearDeferredMove();
		}
		const auto viewTime = GetTickCount64();
		const auto view = ReadViewForInput(viewTime, hardware);
		// A publication can briefly overlap the hook. Keep the drag history
		// until focus or a completed revision actually invalidates it.
		const HWND foreground = GetForegroundWindow();
		const bool injected = (mouse.flags & LLMHF_INJECTED) != 0;
		const bool externalMouse = injected && !(mouse.flags & LLMHF_LOWER_IL_INJECTED) && !mouse.dwExtraInfo;
		if (injected && ConsumeInjectedEcho(message, mouse, now)) return false;
		if (externalMouse) {
			remoteUp.reset();
			if (cursorMask.Local()) cursorMask.ClaimRemote();
			localDesktopExit.reset();
			desktopRelease.reset();
			if (message == WM_MOUSEMOVE) FollowRemoteDesktopMove(mouse.pt, foreground, now);
		}
		if ((!view || !view->active || !view->IsFresh(viewTime) || foreground != state.game) &&
			externalMouse && IsWindow(state.picture) && !IsIconic(state.game))
			cursorMask.ClaimRemote();
		if (!view && foreground == state.game) {
			if (hardware && lastRemote) ReportPhysicalInput(message);
			return false;
		}
		if (!view || !view->active || foreground != state.game ||
			(!view->IsFresh(viewTime) && !(hardware && CanBufferLocal(*view, viewTime)))) {
			// A focus switch can cancel the down between its hover prefix
			// and delivery. Do not leak the corresponding hardware up into
			// the new window. A button Windows still holds always gets its up.
			const bool canceledUp = matchingUp && foreground != state.game &&
				GetAsyncKeyState(transition->virtualKey) >= 0;
			if (hardware && lastLocal && view && view->active && !view->IsFresh(viewTime) &&
				view->layout == currentLayout && foreground == state.game) {
				// Revoke the stalled queue before handing control to Windows.
				// A withheld down that never became native owes no Windows up.
				const auto* button = FindButtonTransition(message, HIWORD(mouse.mouseData));
				const bool unmatchedUp = button && message == button->up &&
					((held | skippedPresses) & ButtonBit(*button)) && !state.buttonToRelease;
				ReportPhysicalInput(message);
				return unmatchedUp;
			}
			lastRemote.reset();
			lastLocal.reset();
			localStream.Reset();
			held = skippedPresses = 0;
			return canceledUp;
		}
		if (currentLayout != view->layout) {
			currentLayout = view->layout;
			lastRemote.reset();
			lastLocal.reset();
			localStream.Reset();
			held = skippedPresses = 0;
		}
		if (!(mouse.flags & LLMHF_INJECTED)) {
			if (hardware) {
				if (auto routed = RouteLocalMouse(message, mouse, origin, *view, now)) {
					queuedLocalInput = *routed != Disposition::Unhandled && lastLocal && !localDesktopExit && !deferredMove;
					if (transition && message == transition->down && queuedLocalInput && *routed == Disposition::Consumed)
						withheld.Remember(*transition, now + VnPointerRelay::LocalMaxPressAge);
					if (*routed == Disposition::Unhandled) {
						// An inactive view may have let a physical down through
						// between cancellation and the next publication. Its
						// matching, unhandled up goes to Windows. The cancelled
						// generation no longer owes a release for that button.
						auto armed = state.buttonToRelease.load(std::memory_order_acquire);
						if (const auto* button = TrackedButton(armed);
							button && message == button->up && HIWORD(mouse.mouseData) == button->data &&
							!(held & ButtonBit(*button)) && !delivery &&
							!nativeInput.Busy() && !state.channel.Waiting())
							state.buttonToRelease.compare_exchange_strong(armed, 0, std::memory_order_acq_rel);
					}
					return *routed == Disposition::Consumed;
				}
				if (lastRemote) {
					const DWORD sequence = state.physical.load(std::memory_order_relaxed) + 1;
					const bool buttonOwned = state.buttonToRelease.load(std::memory_order_acquire) != 0;
					std::optional<POINT> before;
					const auto& parked = view->parked;
					const POINT visual = parked && parked->dragging == buttonOwned ? parked->visual : *lastRemote;
					if (rawMouse && message == WM_MOUSEMOVE) before = ConfirmedNativePoint(visual, *view, buttonOwned);
					const bool parkedHere = before && parked && parked->dragging == buttonOwned &&
						SamePoint(parked->native, *before) && SamePoint(parked->visual, visual);
					const bool defer = before && !SamePoint(*before, mouse.pt) && (parkedHere || CursorHiddenAt(*before)) &&
						InPicture(*before, *view) && InPicture(visual, *view);
					if (defer) {
						deferredMove = DeferredMove{*before, mouse.pt, {mouse.pt.x - before->x, mouse.pt.y - before->y},
							visual, view->layout, sequence, now + (buttonOwned ? HeldMoveLease : PhysicalMoveLease),
							mouse.time, buttonOwned, false, std::nullopt,
							state.hardwareSequence.load(std::memory_order_relaxed)};
						state.committedPhysical = 0;
						state.deferredPhysical.store(sequence, std::memory_order_release);
					}
					ReportPhysicalInput(message);
					return defer;
				}
			}
			return false;
		}
		if (!externalMouse) return false;
		if (lastLocal && !held) {
			lastLocal.reset();
			localStream.Reset();
		}
		return QueueLogicalInput(message, mouse.mouseData, mouse.pt, mouse.pt, *view, now, false) == Disposition::Consumed;
	}

};
}

struct VnPointerRelay::State {
	wil::unique_handle mapping, event, hoverEvent;
	wil::unique_mapview_ptr<Shared> shared;
	HWND publishedWindow{};
	uint64_t echoSequence = 0;
	std::optional<View> lastView;
	VnProjection projection{};
};

void SetVnPointerRelayClient(DWORD client) noexcept { clientPid = client; }

bool VnPointerRelay::IsPointerReturn(ULONG_PTR extraInfo) noexcept {
	return extraInfo == OwnPointerReturn || extraInfo == OwnCursorRefresh || IsNativePacketTag(extraInfo);
}
VnPointerRelay::VnPointerRelay() noexcept = default;
VnPointerRelay::~VnPointerRelay() {
	if (_state && _state->shared) {
		_state->shared->views.Deactivate();
		_state->shared->stop = true;
		SetEvent(_state->hoverEvent.get());
	}
	if (_state && _state->publishedWindow) {
		RemovePropW(_state->publishedWindow, RelayOwner);
		RemovePropW(_state->publishedWindow, RelayMemory);
		RemovePropW(_state->publishedWindow, RelayWake);
		RemovePropW(_state->publishedWindow, RelayHoverWake);
		RemovePropW(_state->publishedWindow, RelayStartupError);
	}
}

std::unique_ptr<VnPointerRelay> VnPointerRelay::Start(HWND picture, HWND game, DWORD gamePid, bool receiverLeaveOnly) noexcept {
	try {
		if (!clientPid) return {};
		auto endpoint = std::unique_ptr<VnPointerRelay>(new VnPointerRelay);
		endpoint->_state = std::make_unique<State>();
		auto& state = *endpoint->_state;
		state.mapping.reset(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared), nullptr));
		state.event.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
		state.hoverEvent.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
		if (!state.mapping || !state.event || !state.hoverEvent) return {};
		auto* view = MapViewOfFile(state.mapping.get(), FILE_MAP_WRITE, 0, 0, sizeof(Shared));
		if (!view) return {};
		state.shared.reset(new (view) Shared{});
		state.shared->picture = picture;
		state.shared->game = game;
		state.shared->gamePid = gamePid;
		state.shared->receiverLeaveOnly = receiverLeaveOnly;
		state.publishedWindow = picture;
		if (!SetPropW(picture, RelayMemory, state.mapping.get()) ||
			!SetPropW(picture, RelayWake, state.event.get()) ||
			!SetPropW(picture, RelayHoverWake, state.hoverEvent.get()) ||
			!SetPropW(picture, RelayOwner, reinterpret_cast<HANDLE>(UINT_PTR(clientPid)))) return {};
		return endpoint;
	} catch (...) {
		return {};
	}
}

bool VnPointerRelay::MatchesProjection(const Report& report, const VnProjection& projection) const noexcept {
	const auto& state = *_state;
	return state.lastView && state.lastView->active && state.lastView->layout == report.layout &&
		state.shared->physical.load(std::memory_order_acquire) == report.physicalSequence &&
		state.projection.Matches(projection);
}

uint64_t VnPointerRelay::ReadTicket() const noexcept {
	return _state->shared->channel.ReadTicket();
}

void VnPointerRelay::Publish(const VnProjection& projection, const RECT& revealArea,
	HWND guard, HWND toolbar, bool active, std::optional<ParkedPosition> parked) noexcept {
	const RECT& picture = projection.picture;
	auto& state = *_state;
	auto& map = *state.shared;
	const auto now = GetTickCount64();
	const auto& previous = state.lastView;
	// Showing or hiding the toolbar changes hit-testing but keeps the same
	// game coordinates. Preserve any hardware motion already in flight.
	const bool layoutChanged = !previous || !state.projection.Matches(projection) || previous->active != active;
	if (!layoutChanged && EqualRect(&previous->revealArea, &revealArea) &&
		previous->guard == guard && previous->toolbar == toolbar &&
		previous->parked.has_value() == parked.has_value() && (!parked ||
			(previous->parked->native.x == parked->native.x && previous->parked->native.y == parked->native.y &&
			 previous->parked->visual.x == parked->visual.x && previous->parked->visual.y == parked->visual.y &&
			 previous->parked->dragging == parked->dragging &&
			 previous->parked->nativeEdgeTicket == parked->nativeEdgeTicket &&
			 previous->parked->sampledHit == parked->sampledHit))) {
		map.views.Refresh(now);
		return;
	}

	const DWORD revision = previous ? previous->layout + DWORD(layoutChanged) : 1;
	state.lastView = View{picture, revealArea, guard, toolbar, now, revision, active, parked};
	map.views.Publish(*state.lastView);
	state.projection = projection;
}

void VnPointerRelay::SetSourceAppearance(SourceAppearanceRequest request) noexcept {
	auto& command = _state->shared->sourceAppearanceRequest;
	const auto current = command.load(std::memory_order_relaxed);
	if (SourceAppearanceRequest(current & AppearanceValueMask) == request) return;
	const auto next = ((current + AppearanceValueMask + 1) & ~AppearanceValueMask) | uint32_t(request);
	command.store(next, std::memory_order_release);
	SetEvent(_state->hoverEvent.get());
}

SourceAppearanceState VnPointerRelay::GetSourceAppearance() const noexcept {
	const auto request = _state->shared->sourceAppearanceRequest.load(std::memory_order_acquire);
	const auto result = _state->shared->sourceAppearanceResult.load(std::memory_order_acquire);
	if ((request ^ result) & ~AppearanceValueMask) return SourceAppearanceState::Preparing;
	const auto state = SourceAppearanceState(result & AppearanceValueMask);
	if (state == SourceAppearanceState::Concealed) {
		const auto expect = _state->shared->sourceAppearanceMark.load(std::memory_order_relaxed);
		if (!expect || reinterpret_cast<ULONG_PTR>(GetPropW(_state->shared->game, SourceAppearanceOwner)) != expect)
			return SourceAppearanceState::Unavailable;
	}
	return state;
}

void VnPointerRelay::RecordLocalCursorPlacement(POINT target) noexcept {
	auto& map = *_state->shared;
	const auto encoded = PackPoint(target);
	const auto previous = map.latestCursorPlacement.exchange(encoded, std::memory_order_relaxed);
	if (encoded != previous) map.previousCursorPlacement.store(previous, std::memory_order_relaxed);
	map.cursorPlacementLayout.store(map.views.Current().layout, std::memory_order_relaxed);
	map.cursorPlacementTime.store(GetTickCount64(), std::memory_order_release);
}

void VnPointerRelay::ExpectInjected(UINT message, POINT position, uint16_t mouseData) noexcept {
	const auto sequence = ++_state->echoSequence;
	auto& echo = _state->shared->echoes[sequence % EchoCapacity];
	echo.ticket.exchange(0, std::memory_order_acq_rel);
	echo.x = position.x;
	echo.y = position.y;
	echo.mouseData = mouseData;
	echo.deadline = GetTickCount64() + 30;
	echo.ticket.store((sequence << 16) | message, std::memory_order_release);
}

bool VnPointerRelay::Read(Report& report) noexcept {
	return _state->shared->channel.Read(report);
}

void VnPointerRelay::DisarmButtonRelease() noexcept {
	_state->shared->buttonToRelease.store(0, std::memory_order_release);
}

bool VnPointerRelay::OwnsButtonPress() const noexcept {
	return _state->shared->buttonToRelease.load(std::memory_order_acquire) != 0;
}

bool VnPointerRelay::RelayedButtonIsDown() const noexcept {
	const auto* button = TrackedButton(_state->shared->buttonToRelease.load(std::memory_order_acquire));
	return button && GetAsyncKeyState(button->virtualKey) < 0;
}

bool VnPointerRelay::QueueDelivery(const DeliveryRequest& request) noexcept {
	if (!request.Valid()) return false;
	auto& state = *_state->shared;
	const auto sent = state.deliverySent.load(std::memory_order_relaxed);
	if (!state.ready || sent != state.deliverySeen.load(std::memory_order_acquire)) return false;
	state.delivery = request;
	state.deliverySent.store(sent + 1, std::memory_order_release);
	SetEvent(_state->hoverEvent.get());
	return true;
}

VnPointerRelay::DeliveryResult VnPointerRelay::CheckDelivery() const noexcept {
	const auto& state = *_state->shared;
	if (!state.ready) return DeliveryResult::Rejected;
	if (state.deliverySent.load(std::memory_order_relaxed) != state.deliverySeen.load(std::memory_order_acquire))
		return DeliveryResult::Pending;
	return state.deliveryResult;
}

bool VnPointerRelay::QueuePointerReturn(const PointerReturn& request) noexcept {
	auto& state = *_state->shared;
	const auto sent = state.returnSent.load(std::memory_order_relaxed);
	if (!state.ready || sent != state.returnSeen.load(std::memory_order_acquire)) return false;
	state.pointerReturn = request;
	state.returnSent.store(sent + 1, std::memory_order_release);
	SetEvent(_state->hoverEvent.get());
	return true;
}

VnPointerRelay::DeliveryResult VnPointerRelay::CheckPointerReturn() const noexcept {
	const auto& state = *_state->shared;
	if (!state.ready) return DeliveryResult::Rejected;
	if (state.returnSent.load(std::memory_order_relaxed) != state.returnSeen.load(std::memory_order_acquire))
		return DeliveryResult::Pending;
	return state.returnResult;
}

DWORD VnPointerRelay::HardwareSequence() const noexcept { return _state->shared->hardwareSequence; }
ULONGLONG VnPointerRelay::LastHardwareTime() const noexcept { return _state->shared->lastHardwareTime; }
bool VnPointerRelay::LocalGameCursorMasked() const noexcept { return _state->shared->localGameCursorMasked; }
void VnPointerRelay::HoldLocalCursorMask(ULONGLONG deadline) noexcept {
	_state->shared->localCursorMaskHold.store(deadline, std::memory_order_release);
	SetEvent(_state->hoverEvent.get());
}
DWORD VnPointerRelay::Layout() const noexcept { return _state->shared->views.Current().layout; }
bool VnPointerRelay::Ready() const noexcept { return _state->shared->ready; }
DWORD VnPointerRelay::PhysicalSequence() const noexcept { return _state->shared->physical; }
UINT VnPointerRelay::PhysicalEvent() const noexcept { return _state->shared->physicalEvent; }
DWORD VnPointerRelay::DeferredPhysicalMove() const noexcept { return _state->shared->deferredPhysical; }
bool VnPointerRelay::ExitsLocalPicture(DWORD sequence) const noexcept {
	return sequence && _state && _state->shared->desktopMove.load(std::memory_order_acquire) == sequence;
}

bool VnPointerRelay::PhysicalMovePrepared(DWORD sequence) const noexcept {
	return _state->shared->preparedPhysical.load(std::memory_order_acquire) == sequence;
}
void VnPointerRelay::PreparePhysicalMove(DWORD sequence) noexcept {
	auto& state = *_state->shared;
	if (!sequence || state.deferredPhysical.load(std::memory_order_acquire) != sequence) return;
	state.preparedPhysical.store(sequence, std::memory_order_release);
	SetEvent(_state->hoverEvent.get());
}
void VnPointerRelay::PresentDesktopPointer(DWORD sequence) noexcept {
	auto& state = *_state->shared;
	if (!sequence || state.desktopMove.load(std::memory_order_acquire) != sequence) return;
	state.presentedDesktopMove.store(sequence, std::memory_order_release);
	SetEvent(_state->hoverEvent.get());
}

std::optional<VnPointerRelay::CommittedMove> VnPointerRelay::CommittedPhysicalMove(DWORD sequence) const noexcept {
	const auto& state = *_state->shared;
	if (!sequence || state.committedPhysical != sequence) return std::nullopt;
	const CommittedMove move{{state.committedX, state.committedY}, state.committedHardware};
	if (state.committedPhysical != sequence) return std::nullopt;
	return move;
}
DWORD VnPointerRelay::QueueOverflow() const noexcept { return _state->shared->queueOverflow; }
HANDLE VnPointerRelay::Event() const noexcept { return _state->event.get(); }

static int RunRelay(HWND picture, DWORD pid, HANDLE mapping, HANDLE event, HANDLE hoverEvent, HANDLE client) noexcept {
	try {
		wil::unique_handle owner(OpenProcess(PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid));
		if (!owner || !SameImage(owner.get())) return ERROR_ACCESS_DENIED;
		wil::unique_handle section, notify, hover;
		if (!DuplicateHandle(owner.get(), mapping, GetCurrentProcess(),
				section.put(), FILE_MAP_WRITE, FALSE, 0) ||
			!DuplicateHandle(owner.get(), event, GetCurrentProcess(),
				notify.put(), EVENT_MODIFY_STATE, FALSE, 0) ||
			!DuplicateHandle(owner.get(), hoverEvent, GetCurrentProcess(),
				hover.put(), SYNCHRONIZE, FALSE, 0)) return GetLastError();
		wil::unique_mapview_ptr<Shared> shared(static_cast<Shared*>(MapViewOfFile(section.get(), FILE_MAP_WRITE, 0, 0, sizeof(Shared))));
		DWORD picturePid = 0;
		if (!shared || shared->protocol != Protocol || shared->picture != picture ||
			!GetWindowThreadProcessId(shared->picture, &picturePid) ||
			picturePid != pid || GetWindowThreadProcessId(shared->game, &picturePid) == 0 ||
			picturePid != shared->gamePid) return ERROR_INVALID_DATA;

		MSG message{};
		PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);
		Broker broker{*shared, notify.get()};
		if (!shared->receiverLeaveOnly) broker.desktop.Initialize();
		if (!shared->receiverLeaveOnly && !broker.nativeInput.Initialize()) return GetLastError();
		const auto rawWindow = shared->receiverLeaveOnly ? wil::unique_hwnd{} : broker.ObserveRawMouse();
		const auto unregisterRaw = wil::scope_exit([&] {
			if (broker.rawMouse) {
				const RAWINPUTDEVICE device{1,2,RIDEV_REMOVE,nullptr};
				RegisterRawInputDevices(&device,1,sizeof(device));
			}
		});
		HHOOK hook = nullptr;
		if (!shared->receiverLeaveOnly) {
			Broker::current = &broker;
			hook = SetWindowsHookExW(WH_MOUSE_LL, Broker::Callback, GetModuleHandleW(nullptr), 0);
			if (!hook) return GetLastError();
		}
		shared->ready = true;
		SetEvent(notify.get());
		const HANDLE handles[] = {owner.get(), client, hover.get(), broker.nativeInput.Completion()};
		const DWORD count = broker.nativeInput.Completion() ? ARRAYSIZE(handles) : ARRAYSIZE(handles) - 1;
		while (!shared->stop) {
			const auto wait = MsgWaitForMultipleObjectsEx(count, handles, broker.WaitForInput(), QS_ALLINPUT, MWMO_INPUTAVAILABLE);
			if (wait == WAIT_OBJECT_0 || wait == WAIT_OBJECT_0 + 1 || wait == WAIT_FAILED) break;
			const auto request = shared->sourceAppearanceRequest.load(std::memory_order_acquire);
			const auto appearance = broker.sourceAppearance.Update(shared->game, shared->gamePid,
				SourceAppearanceRequest(request & AppearanceValueMask),
				GetForegroundWindow() == shared->game && !IsIconic(shared->game));
			if (appearance == SourceAppearanceState::Concealed)
				shared->sourceAppearanceMark.store(broker.sourceAppearance.ActiveMarker(), std::memory_order_relaxed);
			const auto result = (request & ~AppearanceValueMask) | uint32_t(appearance);
			if (shared->sourceAppearanceResult.exchange(result, std::memory_order_acq_rel) != result)
				SetEvent(notify.get());
			// A focus switch may leave the worker active and its game
			// window without capture. Release only a relay-owned button.
			if (broker.cleanupRelease)
				broker.ReleaseOwnedButton(broker.cleanupRelease->deferred);
			else if (shared->buttonToRelease && (!shared->views.Current().active || GetForegroundWindow() != shared->game))
				broker.ReleaseOwnedButton();
			// A confirmed hover already has its native point. Post it before
			// draining raw traffic, without advancing a button or pointer return.
			if (!shared->stop && wait == WAIT_OBJECT_0 + 2 &&
				shared->deliverySent.load(std::memory_order_acquire) != shared->deliverySeen &&
				shared->delivery.message == WM_MOUSEMOVE && shared->returnSent == shared->returnSeen)
				broker.DispatchCommands();
			// Let delivery and the physical return deadline run even when
			// a device keeps this queue populated with raw motion.
			for (unsigned drained = 0; drained < InputCore::ReportChannel::Capacity && !shared->stop &&
				PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++drained) {
				DispatchMessageW(&message);
			}
			if (!shared->stop && ((wait >= WAIT_OBJECT_0 + 2 && wait < WAIT_OBJECT_0 + count) ||
				broker.PendingDelivery())) broker.DispatchCommands();
			broker.RestoreDesktopCursorAfterInput();
			broker.AdvanceLocalMotion(rawWindow.get());
			broker.ConfirmDeferredReturn();
			broker.AdvanceDeferredMove();
			broker.AdvanceDesktopExit();
		}
		shared->stop.store(true, std::memory_order_release);
		broker.sourceAppearance.Update(shared->game, shared->gamePid, SourceAppearanceRequest::Release, false);
		shared->sourceAppearanceResult.store(
			shared->sourceAppearanceRequest.load(std::memory_order_relaxed) & ~AppearanceValueMask,
			std::memory_order_release);
		SetEvent(notify.get());
		broker.cursorMask.Close();
		broker.nativeInput.Drain();
		broker.ReleaseOwnedButton();
		broker.nativeInput.Drain();
		if (hook) {
			UnhookWindowsHookEx(hook);
			Broker::current = nullptr;
		}
		shared->ready = false;
		SetEvent(notify.get());
		return ERROR_SUCCESS;
	} catch (...) {
		return ERROR_UNHANDLED_EXCEPTION;
	}
}

int RunVnSourceAppearanceRestore(const wchar_t* arguments) noexcept {
	const std::wstring_view command(arguments);
	if (!command.starts_with(SourceAppearanceRestoreArgument)) return ERROR_ACCESS_DENIED;
	const wchar_t* value = arguments + SourceAppearanceRestoreArgument.size();
	if (*value < L'0' || *value > L'9') return ERROR_INVALID_PARAMETER;
	wchar_t* end = nullptr;
	const auto handle = _wcstoui64(value, &end, 10);
	if (!handle || *end || handle != UINT_PTR(handle)) return ERROR_INVALID_PARAMETER;
	const wil::unique_handle mapping(reinterpret_cast<HANDLE>(UINT_PTR(handle)));
	const wil::unique_mapview_ptr<const SourceAppearanceReceipt> receipt(
		static_cast<const SourceAppearanceReceipt*>(MapViewOfFile(mapping.get(), FILE_MAP_READ, 0, 0, sizeof(SourceAppearanceReceipt))));
	if (!receipt || receipt->protocol != SourceAppearanceProtocol || !SameImage(receipt->owner)) return ERROR_ACCESS_DENIED;
	if (!SetEvent(receipt->ready)) return GetLastError();
	const HANDLE waits[]{receipt->owner, receipt->done};
	const DWORD result = WaitForMultipleObjects(ARRAYSIZE(waits), waits, FALSE, INFINITE);
	if (result != WAIT_OBJECT_0 && result != WAIT_OBJECT_0 + 1) return ERROR_INVALID_HANDLE;
	RestoreSourceAppearance(*receipt);
	return ERROR_SUCCESS;
}

int RunVnDesktopCursorRefresh(const wchar_t* arguments) noexcept {
	const std::wstring_view command(arguments);
	if (!command.starts_with(DesktopCursorRefreshArgument)) return ERROR_ACCESS_DENIED;
	const wchar_t* value = arguments + DesktopCursorRefreshArgument.size();
	if (*value < L'0' || *value > L'9') return ERROR_INVALID_PARAMETER;
	wchar_t* end = nullptr;
	const auto handle = _wcstoui64(value, &end, 10);
	if (!handle || *end || handle != UINT_PTR(handle)) return ERROR_INVALID_PARAMETER;
	const wil::unique_handle permit(reinterpret_cast<HANDLE>(UINT_PTR(handle)));
	if (WaitForSingleObject(permit.get(), 0) != WAIT_OBJECT_0) return ERROR_CANCELLED;

	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	CURSORINFO cursor{sizeof(cursor)};
	if (GetCursorInfo(&cursor) && (cursor.flags & CURSOR_SHOWING) &&
		!(cursor.flags & CURSOR_SUPPRESSED) && cursor.hCursor &&
		WaitForSingleObject(permit.get(), 0) == WAIT_OBJECT_0) {
		// Refresh the existing shape in a process with no magnifier client.
		// Windows can leave the capture cursor hidden in the original client.
		SetCursor(nullptr);
		SetCursor(cursor.hCursor);
	}
	return ERROR_SUCCESS;
}

int RunVnPointerSupervisor() noexcept {
	try {
		wchar_t aumid[APPLICATION_USER_MODEL_ID_MAX_LENGTH]{};
		UINT32 length = ARRAYSIZE(aumid);
		if (GetCurrentApplicationUserModelId(&length, aumid) != ERROR_SUCCESS) return ERROR_ACCESS_DENIED;
		constexpr std::wstring_view entry = L"!Player";
		const std::wstring_view ownId(aumid);
		if (!ownId.ends_with(entry)) return ERROR_ACCESS_DENIED;

		SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
		winrt::init_apartment(winrt::apartment_type::single_threaded);
		const auto uninitialize = wil::scope_exit([] { winrt::uninit_apartment(); });
		const auto activator = winrt::create_instance<IApplicationActivationManager>(CLSID_ApplicationActivationManager);
		const auto isolated = std::wstring(ownId.substr(0, ownId.size() - entry.size())) + L"!IsolatedPlayer";
		DWORD uiPid = 0;
		const HRESULT result = activator->ActivateApplication(isolated.c_str(), nullptr, AO_NONE, &uiPid);
		if (FAILED(result) || !uiPid) return int(result);
		wil::unique_handle ui(OpenProcess(SYNCHRONIZE, FALSE, uiPid));
		if (!ui) return GetLastError();

		auto instanceName = fmt::format(L"Local\\VNUpscaler.PointerSupervisor.{}", uiPid);
		wil::unique_handle instance(CreateMutexW(nullptr, FALSE, instanceName.c_str()));
		if (!instance) return GetLastError();
		if (GetLastError() == ERROR_ALREADY_EXISTS) return ERROR_SUCCESS;

		const auto shortcutAppearance = WatchVnShortcutAppearance(ui.get(), ownId);

		struct Match { DWORD client; HWND picture{}; DWORD pid{}; HANDLE map{}, wake{}, hover{}; };
		while (WaitForSingleObject(ui.get(), 45) == WAIT_TIMEOUT) {
			Match match{uiPid};
			EnumWindows([](HWND window, LPARAM opaque) -> BOOL {
				auto& match = *reinterpret_cast<Match*>(opaque);
				if (UINT_PTR(GetPropW(window, RelayOwner)) != match.client || GetPropW(window, RelayStartupError)) return TRUE;
				const HANDLE mapping = GetPropW(window, RelayMemory), wake = GetPropW(window, RelayWake);
				const HANDLE hover = GetPropW(window, RelayHoverWake);
				if (!mapping || !wake || !hover || !GetWindowThreadProcessId(window, &match.pid)) return TRUE;
				match.picture = window;
				match.map = mapping;
				match.wake = wake;
				match.hover = hover;
				return FALSE;
			}, reinterpret_cast<LPARAM>(&match));
			if (match.picture) {
				const int status = RunRelay(match.picture, match.pid, match.map, match.wake, match.hover, ui.get());
				if (status != ERROR_SUCCESS && IsWindow(match.picture))
					SetPropW(match.picture, RelayStartupError, reinterpret_cast<HANDLE>(UINT_PTR(uint32_t(status))));
			}
		}
		return ERROR_SUCCESS;
	} catch (const winrt::hresult_error& error) {
		return error.code().value;
	} catch (...) {
		return ERROR_UNHANDLED_EXCEPTION;
	}
}
}
