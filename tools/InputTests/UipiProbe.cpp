#include "StreamingInput.h"
#include "UipiVisualCapture.h"

#include <windowsx.h>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr auto TargetClass = L"VnUpscalerUipiOriginalFixture";
constexpr auto TargetCaption = L"VN Upscaler Original UIPI Test";
constexpr POINT ContentPoint = { 96, 64 };
constexpr DWORD FirstWgcDenialExitCode = 100;

struct CloseHandleDeleter {
	void operator()(void* handle) const noexcept { CloseHandle(handle); }
};
using Handle = std::unique_ptr<void, CloseHandleDeleter>;

DWORD IntegrityLevel(HANDLE process) {
	HANDLE rawToken = nullptr;
	if (!OpenProcessToken(process, TOKEN_QUERY, &rawToken)) {
		return 0;
	}
	const Handle token(rawToken);
	DWORD bytes = 0;
	GetTokenInformation(token.get(), TokenIntegrityLevel, nullptr, 0, &bytes);
	if (!bytes) {
		return 0;
	}
	std::vector<unsigned char> data(bytes);
	if (!GetTokenInformation(token.get(), TokenIntegrityLevel, data.data(), bytes, &bytes)) {
		return 0;
	}
	PSID sid = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(data.data())->Label.Sid;
	if (!IsValidSid(sid) || !*GetSidSubAuthorityCount(sid)) {
		return 0;
	}
	return *GetSidSubAuthority(sid, *GetSidSubAuthorityCount(sid) - 1);
}

std::wstring OwnExecutable() {
	wchar_t path[32768]{};
	const DWORD length = GetModuleFileNameW(nullptr, path, DWORD(std::size(path)));
	return length && length < std::size(path) ? std::wstring(path, length) : std::wstring{};
}

bool IsOwnTestExecutable(std::wstring_view path) {
	const std::filesystem::path file(path);
	return file.is_absolute() && _wcsicmp(file.root_name().c_str(), L"E:") == 0 &&
		file.filename() == L"InputTests.exe" && file.parent_path().filename() == L"input-tests";
}

LRESULT CALLBACK TargetProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) noexcept {
	if (message == WM_PAINT) {
		PAINTSTRUCT paint{};
		const HDC dc = BeginPaint(window, &paint);
		constexpr LONG count = LONG(UipiFixture::Colors.size());
		for (LONG bar = 0; bar < count; ++bar) {
			const RECT region{ bar * UipiFixture::Width / count, 0,
				(bar + 1) * UipiFixture::Width / count, UipiFixture::Height };
			const HBRUSH brush = CreateSolidBrush(UipiFixture::Colors[size_t(bar)]);
			FillRect(dc, &region, brush);
			DeleteObject(brush);
		}
		EndPaint(window, &paint);
		return 0;
	}
	if (message == WM_MOUSEMOVE || message == WM_LBUTTONDOWN || message == WM_LBUTTONUP) {
		auto* recorded = reinterpret_cast<std::vector<UINT>*>(GetWindowLongPtrW(window, GWLP_USERDATA));
		if (recorded && GET_X_LPARAM(lParam) == ContentPoint.x && GET_Y_LPARAM(lParam) == ContentPoint.y) {
			recorded->push_back(message);
			return 0;
		}
	}
	return DefWindowProcW(window, message, wParam, lParam);
}

RECT OffscreenRect(int slot) noexcept {
	const int x = GetSystemMetrics(SM_XVIRTUALSCREEN) - 1100 - slot * 320;
	const int y = GetSystemMetrics(SM_YVIRTUALSCREEN) + 30;
	return { x, y, x + UipiFixture::Width, y + UipiFixture::Height };
}

RECT VisibleRect(HWND foreground) noexcept {
	const HMONITOR monitor = MonitorFromWindow(foreground, MONITOR_DEFAULTTOPRIMARY);
	MONITORINFO info = { sizeof(info) };
	if (!GetMonitorInfoW(monitor, &info)) {
		return {};
	}
	const LONG x = info.rcWork.right - UipiFixture::Width - 96;
	const LONG y = info.rcWork.bottom - UipiFixture::Height - 96;
	return { x, y, x + UipiFixture::Width, y + UipiFixture::Height };
}

HWND CreateFixtureWindow(const wchar_t* cls, const wchar_t* title, RECT bounds) noexcept {
	return CreateWindowExW(WS_EX_NOACTIVATE, cls, title, WS_POPUP | WS_VISIBLE, bounds.left, bounds.top,
		bounds.right - bounds.left, bounds.bottom - bounds.top, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
}

DWORD RouteButton(HWND target) noexcept {
	POINT sourceTop{};
	if (!ClientToScreen(target, &sourceTop) || GetAsyncKeyState(VK_LBUTTON) < 0 || GetAsyncKeyState(VK_RBUTTON) < 0) {
		return ERROR_INVALID_STATE;
	}
	const RECT source = { sourceTop.x, sourceTop.y, sourceTop.x + UipiFixture::Width, sourceTop.y + UipiFixture::Height };
	const RECT viewport = OffscreenRect(1);
	const HWND preview = CreateFixtureWindow(L"STATIC", L"", viewport);
	if (!preview) {
		return GetLastError();
	}
	const HWND foreground = GetForegroundWindow();
	POINT before{};
	POINT after{};
	DWORD error = ERROR_INVALID_STATE;
	if (foreground && GetPhysicalCursorPos(&before)) {
		const LPARAM coordinates = MAKELPARAM(ContentPoint.x, ContentPoint.y);
		Magpie::StreamingInput route;
		const bool handled = route.HandleMessage(preview, target, viewport, source, WM_LBUTTONDOWN, MK_LBUTTON, coordinates) &&
			route.HandleMessage(preview, target, viewport, source, WM_LBUTTONUP, 0, coordinates);
		if (handled && GetCapture() == nullptr && foreground == GetForegroundWindow() &&
			GetPhysicalCursorPos(&after) && before.x == after.x && before.y == after.y) {
			error = route.LastDispatchError();
		}
	}
	DestroyWindow(preview);
	return error;
}

void PumpTarget(HWND target) noexcept {
	MSG message{};
	while (PeekMessageW(&message, target, WM_MOUSEFIRST, WM_MOUSELAST, PM_REMOVE)) {
		DispatchMessageW(&message);
	}
}

Handle LowToken() {
	HANDLE token = nullptr;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ASSIGN_PRIMARY | TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ADJUST_DEFAULT, &token)) {
		return {};
	}
	const Handle primary(token);
	HANDLE rawReduced = nullptr;
	if (!CreateRestrictedToken(primary.get(), DISABLE_MAX_PRIVILEGE, 0, nullptr, 0, nullptr, 0, nullptr, &rawReduced)) {
		return {};
	}
	Handle reduced(rawReduced);
	SID_IDENTIFIER_AUTHORITY authority = SECURITY_MANDATORY_LABEL_AUTHORITY;
	PSID low = nullptr;
	if (!AllocateAndInitializeSid(&authority, 1, SECURITY_MANDATORY_LOW_RID, 0, 0, 0, 0, 0, 0, 0, &low)) {
		return {};
	}
	TOKEN_MANDATORY_LABEL label = { { low, SE_GROUP_INTEGRITY } };
	const BOOL lowered = SetTokenInformation(reduced.get(), TokenIntegrityLevel, &label, DWORD(sizeof(label)) + GetLengthSid(low));
	const DWORD error = GetLastError();
	FreeSid(low);
	if (!lowered) {
		SetLastError(error);
		return {};
	}
	return reduced;
}

bool ExactParentTarget(HWND target, DWORD pid, std::wstring_view executable) {
	DWORD owner = 0;
	wchar_t cls[96]{};
	wchar_t title[96]{};
	if (!GetWindowThreadProcessId(target, &owner) || owner != pid ||
		!GetClassNameW(target, cls, int(std::size(cls))) || std::wcscmp(cls, TargetClass) != 0 ||
		!GetWindowTextW(target, title, int(std::size(title))) || std::wcscmp(title, TargetCaption) != 0 ||
		!IsWindowVisible(target) || !IsOwnTestExecutable(executable)) {
		return false;
	}
	const Handle parent(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid));
	if (!parent || WaitForSingleObject(parent.get(), 0) != WAIT_TIMEOUT) {
		return false;
	}
	wchar_t image[32768]{};
	DWORD length = DWORD(std::size(image));
	const DWORD parentLevel = IntegrityLevel(parent.get());
	return parentLevel >= SECURITY_MANDATORY_MEDIUM_RID && parentLevel < SECURITY_MANDATORY_HIGH_RID &&
		QueryFullProcessImageNameW(parent.get(), 0, image, &length) &&
		CompareStringOrdinal(image, int(length), executable.data(), int(executable.size()), TRUE) == CSTR_EQUAL;
}

DWORD WaitForSender(HANDLE sender, HWND target, bool visual) noexcept {
	if (!visual) {
		return WaitForSingleObject(sender, 5000);
	}
	const ULONGLONG deadline = GetTickCount64() + 8000;
	while (GetTickCount64() < deadline) {
		if (const DWORD waited = WaitForSingleObject(sender, 20); waited != WAIT_TIMEOUT) {
			return waited;
		}
		MSG message{};
		while (PeekMessageW(&message, target, 0, 0, PM_REMOVE)) {
			DispatchMessageW(&message);
		}
	}
	return WAIT_TIMEOUT;
}

}

int RunUipiSender(const wchar_t* window, const wchar_t* owner, bool visual) {
	wchar_t* end = nullptr;
	const auto hwnd = reinterpret_cast<HWND>(std::wcstoull(window, &end, 10));
	if (!hwnd || *end) {
		return 10;
	}
	const DWORD pid = std::wcstoul(owner, &end, 10);
	if (!pid || *end || IntegrityLevel(GetCurrentProcess()) != SECURITY_MANDATORY_LOW_RID) {
		return 11;
	}
	if (!SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) ||
		!ExactParentTarget(hwnd, pid, OwnExecutable())) {
		return 12;
	}
	if (RouteButton(hwnd) != ERROR_ACCESS_DENIED) {
		return 13;
	}
	if (!visual) {
		return 0;
	}
	UipiFixture::CaptureStage stage{};
	const HRESULT capture = UipiFixture::ReadMarkerWithWgc(hwnd, stage);
	if (capture == E_ACCESSDENIED) {
		return int(FirstWgcDenialExitCode + DWORD(stage));
	}
	return int(capture);
}

int RunUipiProbe(bool visual) {
	const DWORD level = IntegrityLevel(GetCurrentProcess());
	const auto executable = OwnExecutable();
	if (level < SECURITY_MANDATORY_MEDIUM_RID || level >= SECURITY_MANDATORY_HIGH_RID ||
		!IsOwnTestExecutable(executable) || !SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
		std::fputs("Use the original InputTests.exe on E with the ordinary medium-integrity desktop token.\n", stderr);
		return 2;
	}
	WNDCLASSW cls{};
	cls.lpfnWndProc = TargetProc;
	cls.hInstance = GetModuleHandleW(nullptr);
	cls.lpszClassName = TargetClass;
	if (!RegisterClassW(&cls)) {
		return 3;
	}
	const HWND foreground = GetForegroundWindow();
	POINT cursorBefore{};
	if (!foreground || !GetPhysicalCursorPos(&cursorBefore)) {
		return 3;
	}
	const RECT bounds = visual ? VisibleRect(foreground) : OffscreenRect(0);
	if (bounds.right <= bounds.left || bounds.bottom <= bounds.top) {
		return 3;
	}
	const HWND target = CreateFixtureWindow(TargetClass, TargetCaption, bounds);
	if (!target) {
		return 3;
	}
	std::vector<UINT> recorded;
	SetWindowLongPtrW(target, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&recorded));
	UpdateWindow(target);
	const DWORD control = RouteButton(target);
	PumpTarget(target);
	if (control != ERROR_SUCCESS || recorded != std::vector<UINT>{ WM_MOUSEMOVE, WM_LBUTTONDOWN, WM_LBUTTONUP }) {
		DestroyWindow(target);
		std::fprintf(stderr, "Same-integrity control failed, error=%lu, events=%zu.\n", control, recorded.size());
		return 4;
	}
	recorded.clear();
	if (visual) {
		UipiFixture::CaptureStage stage{};
		const HRESULT capture = UipiFixture::ReadMarkerWithWgc(target, stage);
		if (FAILED(capture)) {
			DestroyWindow(target);
			std::fprintf(stderr, "Same-integrity WGC control could not read the original marker at %s, HRESULT=0x%08lx.\n",
				UipiFixture::CaptureStageName(stage), static_cast<unsigned long>(capture));
			return 8;
		}
		std::puts("Medium WGC control matched nine original RGB pixels and the 256x192 fixture extent.");
		std::fflush(stdout);
	}
	const Handle reduced = LowToken();
	if (!reduced) {
		const DWORD error = GetLastError();
		DestroyWindow(target);
		std::fprintf(stderr, "Could not create the reduced fixture token, error=%lu.\n", error);
		return 5;
	}
	const auto argument = visual ? L" --uipi-wgc-sender " : L" --uipi-sender ";
	std::wstring command = L"\"" + executable + L"\"" + argument +
		std::to_wstring(reinterpret_cast<UINT_PTR>(target)) + L" " + std::to_wstring(GetCurrentProcessId());
	STARTUPINFOW startup = { sizeof(startup) };
	PROCESS_INFORMATION process{};
	if (!CreateProcessAsUserW(reduced.get(), executable.c_str(), command.data(), nullptr, nullptr, FALSE,
		CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
		const DWORD error = GetLastError();
		DestroyWindow(target);
		std::fprintf(stderr, "The OS did not start the reduced-integrity fixture, error=%lu.\n", error);
		return 6;
	}
	const Handle child(process.hProcess);
	const Handle thread(process.hThread);
	const DWORD waited = WaitForSender(child.get(), target, visual);
	DWORD status = 99;
	if (waited != WAIT_OBJECT_0) {
		TerminateProcess(child.get(), 99);
		WaitForSingleObject(child.get(), 2000);
	} else {
		GetExitCodeProcess(child.get(), &status);
	}
	PumpTarget(target);
	DestroyWindow(target);
	POINT cursorAfter{};
	const bool captureDenied = visual && status >= FirstWgcDenialExitCode &&
		status - FirstWgcDenialExitCode < DWORD(UipiFixture::CaptureStage::Count);
	if ((status && !captureDenied) || !recorded.empty() || foreground != GetForegroundWindow() ||
		!GetPhysicalCursorPos(&cursorAfter) || cursorBefore.x != cursorAfter.x || cursorBefore.y != cursorAfter.y) {
		std::fprintf(stderr, "Reduced sender status=0x%08lx, delivered events=%zu.\n", status, recorded.size());
		return 7;
	}
	std::printf("PASS: medium %lu control delivered move/down/up; low %lu received access denied (5), "
		"delivered no mouse input, focus and pointer unchanged.\n", level, DWORD(SECURITY_MANDATORY_LOW_RID));
	if (visual) {
		if (captureDenied) {
			const auto stage = UipiFixture::CaptureStage(status - FirstWgcDenialExitCode);
			std::printf("Observed WGC result: Windows denied the reduced capture at %s (0x80070005).\n",
				UipiFixture::CaptureStageName(stage));
		} else {
			std::puts("Observed WGC result: reduced capture matched the same nine original RGB pixels and fixture extent.");
		}
	}
	return 0;
}
