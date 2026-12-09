#include "StreamingInput.h"

#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <iterator>
#include <string_view>

namespace {

bool MatchesFixture(HWND hwnd, DWORD pid, HANDLE process, const wchar_t* expectedPath) {
	DWORD actualPid = 0;
	if (GetWindowThreadProcessId(hwnd, &actualPid) == 0 || actualPid != pid ||
		WaitForSingleObject(process, 0) != WAIT_TIMEOUT || !IsWindowVisible(hwnd)) {
		return false;
	}
	wchar_t cls[64]{};
	wchar_t caption[96]{};
	wchar_t executable[32768]{};
	DWORD length = DWORD(std::size(executable));
	return GetClassNameW(hwnd, cls, int(std::size(cls))) && std::wcscmp(cls, L"GLFW30") == 0 &&
		GetWindowTextW(hwnd, caption, int(std::size(caption))) && std::wcscmp(caption, L"VN Engine Fixture [Axmol]") == 0 &&
		QueryFullProcessImageNameW(process, 0, executable, &length) && _wcsicmp(executable, expectedPath) == 0;
}

bool PressAt(HWND source, POINT target, HWND foreground, POINT cursor) {
	constexpr RECT viewport{ -12000, 10, -10400, 1210 };
	RECT sourceClient{};
	POINT origin{};
	if (!GetClientRect(source, &sourceClient) || sourceClient.right != 800 || sourceClient.bottom != 600 ||
		!ClientToScreen(source, &origin)) {
		return false;
	}
	const RECT sourceBounds{ origin.x, origin.y, origin.x + sourceClient.right, origin.y + sourceClient.bottom };
	auto mapped = Magpie::StreamingGeometry::MapPoint({ origin.x + target.x, origin.y + target.y }, sourceBounds, viewport);
	if (!mapped) {
		return false;
	}

	HWND preview = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"", WS_POPUP | WS_VISIBLE,
		viewport.left, viewport.top, 1600, 1200, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
	if (!preview) {
		return false;
	}
	Magpie::StreamingInput route;
	bool handled = false;
	if (GetForegroundWindow() == foreground && ScreenToClient(preview, &*mapped)) {
		const LPARAM position = MAKELPARAM(mapped->x, mapped->y);
		handled = route.HandleMessage(preview, source, viewport, sourceBounds, WM_LBUTTONDOWN, MK_LBUTTON, position) &&
			route.HandleMessage(preview, source, viewport, sourceBounds, WM_LBUTTONUP, 0, position) &&
			route.LastDispatchError() == ERROR_SUCCESS && GetCapture() == nullptr;
	}
	DestroyWindow(preview);
	POINT cursorAfter{};
	return handled && GetForegroundWindow() == foreground && GetPhysicalCursorPos(&cursorAfter) &&
		cursorAfter.x == cursor.x && cursorAfter.y == cursor.y;
}

}

int VerifyAxmolButtonOnly(const wchar_t* window, const wchar_t* processId, const wchar_t* path, std::wstring_view choice) {
	const std::filesystem::path original(path);
	if (!original.is_absolute() || _wcsicmp(original.root_name().c_str(), L"E:") != 0 ||
		original.filename() != L"VnAxmolFixture.exe" || original.parent_path().parent_path().filename() != L"axmol-fixture") {
		std::fputs("Expected a privately launched Axmol fixture executable on E.\n", stderr);
		return 2;
	}
	POINT point{};
	if (choice == L"1") {
		point = { 160, 120 };
	} else if (choice == L"5") {
		point = { 400, 300 };
	} else if (choice == L"9") {
		point = { 640, 480 };
	} else {
		return 2;
	}
	wchar_t* end = nullptr;
	const HWND source = reinterpret_cast<HWND>(std::wcstoull(window, &end, 10));
	if (!source || *end) {
		return 2;
	}
	const DWORD pid = std::wcstoul(processId, &end, 10);
	if (!pid || *end || !SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
		return 2;
	}
	const HWND foreground = GetForegroundWindow();
	POINT cursor{};
	if (!foreground || GetAsyncKeyState(VK_LBUTTON) < 0 || GetAsyncKeyState(VK_RBUTTON) < 0 ||
		!GetPhysicalCursorPos(&cursor)) {
		return 3;
	}
	const HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (!process) {
		return 3;
	}
	const bool passed = MatchesFixture(source, pid, process, path) && PressAt(source, point, foreground, cursor);
	CloseHandle(process);
	if (!passed) {
		std::fputs("Could not safely route a button-only event to the exact Axmol fixture.\n", stderr);
		return 4;
	}
	return 0;
}
