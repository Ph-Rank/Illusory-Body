#include "StreamingInput.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <iterator>
#include <limits>
#include <string_view>
#include <type_traits>

namespace {

template<class Integer>
bool ParseDecimal(const wchar_t* text, Integer& output) {
	wchar_t* end = nullptr;
	errno = 0;
	if constexpr (std::is_signed_v<Integer>) {
		const auto parsed = std::wcstoll(text, &end, 10);
		if (parsed < (std::numeric_limits<Integer>::min)() || parsed > (std::numeric_limits<Integer>::max)()) {
			return false;
		}
		output = static_cast<Integer>(parsed);
	} else {
		const auto parsed = std::wcstoull(text, &end, 10);
		if (*text == L'-' || parsed > (std::numeric_limits<Integer>::max)()) {
			return false;
		}
		output = static_cast<Integer>(parsed);
	}
	return errno != ERANGE && end != text && !*end;
}

bool HasClass(HWND hwnd, const wchar_t* expected) {
	wchar_t cls[64]{};
	return GetClassNameW(hwnd, cls, int(std::size(cls))) && std::wcscmp(cls, expected) == 0;
}

bool MatchesFixture(HWND root, HWND content, DWORD pid, const std::filesystem::path& expectedPath) {
	const auto runtime = expectedPath.parent_path();
	if (!expectedPath.is_absolute() || _wcsicmp(expectedPath.root_name().c_str(), L"E:") != 0 ||
		expectedPath.filename() != L"nw.exe" || runtime.filename() != L"nwjs-v0.121.0-win-x64" ||
		runtime.parent_path().filename() != L"nwjs-sdk" || GetAncestor(content, GA_ROOT) != root ||
		!IsWindowVisible(root) || !IsWindowVisible(content) ||
		!HasClass(root, L"Chrome_WidgetWin_1") || !HasClass(content, L"Chrome_RenderWidgetHostHWND")) {
		return false;
	}

	DWORD actualRoot = 0;
	DWORD actualContent = 0;
	GetWindowThreadProcessId(root, &actualRoot);
	GetWindowThreadProcessId(content, &actualContent);
	wchar_t caption[96]{};
	if (actualRoot != pid || actualContent != pid ||
		!GetWindowTextW(root, caption, int(std::size(caption))) ||
		std::wcscmp(caption, L"VN Engine Fixture [RPG Maker MV]") != 0) {
		return false;
	}

	const HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (!process) {
		return false;
	}
	wchar_t executable[32768]{};
	DWORD length = DWORD(std::size(executable));
	const bool matched = WaitForSingleObject(process, 0) == WAIT_TIMEOUT &&
		QueryFullProcessImageNameW(process, 0, executable, &length) && _wcsicmp(executable, expectedPath.c_str()) == 0;
	CloseHandle(process);
	return matched;
}

bool PointMatchesContent(HWND root, HWND content, RECT capture, POINT target) {
	RECT rootBounds{};
	RECT childClient{};
	POINT local = target;
	return GetWindowRect(root, &rootBounds) &&
		capture.left >= rootBounds.left && capture.top >= rootBounds.top &&
		capture.right <= rootBounds.right && capture.bottom <= rootBounds.bottom &&
		PtInRect(&capture, target) && GetClientRect(content, &childClient) &&
		ScreenToClient(content, &local) && PtInRect(&childClient, local);
}

bool PressAt(HWND root, RECT capture, POINT target, bool rightClick) {
	const HWND foreground = GetForegroundWindow();
	POINT before{};
	if (!foreground || GetAsyncKeyState(VK_LBUTTON) < 0 || GetAsyncKeyState(VK_RBUTTON) < 0 ||
		!GetPhysicalCursorPos(&before)) {
		return false;
	}
	const RECT viewport = Magpie::StreamingGeometry::AspectFit(
		{ capture.right - capture.left, capture.bottom - capture.top }, { -12000, 20, -10400, 1100 });
	auto mapped = Magpie::StreamingGeometry::MapPoint(target, capture, viewport);
	if (!mapped) {
		return false;
	}

	HWND preview = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"", WS_POPUP | WS_VISIBLE,
		viewport.left, viewport.top, viewport.right - viewport.left, viewport.bottom - viewport.top,
		nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
	if (!preview) {
		return false;
	}
	Magpie::StreamingInput route;
	bool handled = false;
	if (GetForegroundWindow() == foreground && ScreenToClient(preview, &*mapped)) {
		const LPARAM position = MAKELPARAM(mapped->x, mapped->y);
		const UINT down = rightClick ? WM_RBUTTONDOWN : WM_LBUTTONDOWN;
		const UINT up = rightClick ? WM_RBUTTONUP : WM_LBUTTONUP;
		const WPARAM flag = rightClick ? MK_RBUTTON : MK_LBUTTON;
		handled = route.HandleMessage(preview, root, viewport, capture, down, flag, position) &&
			route.HandleMessage(preview, root, viewport, capture, up, 0, position) &&
			route.LastDispatchError() == ERROR_SUCCESS && GetCapture() == nullptr;
	}
	DestroyWindow(preview);
	POINT after{};
	return handled && GetForegroundWindow() == foreground && GetPhysicalCursorPos(&after) &&
		after.x == before.x && after.y == before.y;
}

}

int VerifyRpgMakerMvButtonOnly(wchar_t** args) {
	UINT_PTR rootValue = 0;
	UINT_PTR contentValue = 0;
	DWORD pid = 0;
	POINT target{};
	RECT capture{};
	const std::wstring_view button(args[10]);
	if (!ParseDecimal(args[0], rootValue) || !ParseDecimal(args[1], pid) ||
		!ParseDecimal(args[3], contentValue) || !ParseDecimal(args[4], target.x) ||
		!ParseDecimal(args[5], target.y) || !ParseDecimal(args[6], capture.left) || !ParseDecimal(args[7], capture.top) ||
		!ParseDecimal(args[8], capture.right) || !ParseDecimal(args[9], capture.bottom) ||
		!rootValue || !contentValue || !pid || (button != L"left" && button != L"right") ||
		!SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
		return 2;
	}
	const auto root = reinterpret_cast<HWND>(rootValue);
	const auto content = reinterpret_cast<HWND>(contentValue);
	if (!MatchesFixture(root, content, pid, args[2]) || !PointMatchesContent(root, content, capture, target) ||
		!PressAt(root, capture, target, button == L"right")) {
		std::fputs("Could not safely route a button to the verified original RPG Maker MV fixture.\n", stderr);
		return 4;
	}
	return 0;
}
