// SPDX-License-Identifier: GPL-3.0-only

#include "pch.h"
#include "BlackBorders.h"
#include "DialogueDetector.h"
#include "DialoguePicker.h"
#include "StreamingInput.h"
#include "UiLanguage.h"
#include <atomic>
#include <cmath>

namespace Vn {
namespace {

constexpr wchar_t ClassName[] = L"VN_Upscaler_DialoguePicker";
constexpr UINT_PTR SuggestionTimer = 1;

enum class Advice { None, CropFound, NoCrop, Checking, DialogueFound, Ambiguous, Unsupported, NoDialogue, Unavailable };

struct PendingSuggestion {
	std::shared_ptr<const Magpie::CaptureSnapshot> frame;
	VnDialogue::Polarity polarity;
	std::optional<VnDialogue::Proposal> proposal;
	std::atomic<bool> ready = false;
};

struct Picker {
	std::shared_ptr<const Magpie::CaptureSnapshot> frame;
	std::array<float, 4> selection;
	RegionCallback callback;
	bool captureCrop;
	Advice advice = Advice::None;
	std::optional<POINT> dragStart;
	POINT dragEnd{};
	std::shared_ptr<PendingSuggestion> pending;
	bool useSuggestion = false;
};

void CALLBACK AnalyzeDialogue(PTP_CALLBACK_INSTANCE, void* context) noexcept {
	const std::unique_ptr<std::shared_ptr<PendingSuggestion>> request(
		static_cast<std::shared_ptr<PendingSuggestion>*>(context));
	auto& pending = **request;
	try {
		const auto& frame = *pending.frame;
		const auto* pixels = reinterpret_cast<const uint8_t*>(frame.bgra.data());
		pending.proposal = VnDialogue::ProposeDialogueRegions(
			{pixels, frame.bgra.size() * sizeof(uint32_t)}, size_t(frame.width) * sizeof(uint32_t),
			int(frame.width), int(frame.height), pending.polarity);
	} catch (...) {
		// A suggestion is optional. The current draft remains usable.
	}
	pending.ready.store(true, std::memory_order_release);
}

void RequestDialogue(HWND window, Picker& picker, VnDialogue::Polarity polarity) noexcept {
	if (picker.pending) return;
	try {
		auto pending = std::make_shared<PendingSuggestion>();
		pending->frame = picker.frame;
		pending->polarity = polarity;
		auto request = std::make_unique<std::shared_ptr<PendingSuggestion>>(pending);
		if (SetTimer(window, SuggestionTimer, 25, nullptr)) {
			auto* context = request.release();
			if (TrySubmitThreadpoolCallback(AnalyzeDialogue, context, nullptr)) {
				picker.pending = std::move(pending);
				picker.useSuggestion = true;
				picker.advice = Advice::Checking;
				return;
			}
			delete context;
			KillTimer(window, SuggestionTimer);
		}
	} catch (...) {
		// The manual picker remains available when the worker cannot start.
	}
	picker.advice = Advice::Unavailable;
}

void FinishDialogue(HWND window, Picker& picker) noexcept {
	if (!picker.pending || !picker.pending->ready.load(std::memory_order_acquire)) return;
	KillTimer(window, SuggestionTimer);
	const auto pending = std::exchange(picker.pending, nullptr);
	if (!picker.useSuggestion) return;
	const auto& proposal = pending->proposal;
	if (!proposal) {
		picker.advice = Advice::Unavailable;
	} else if (proposal->outcome == VnDialogue::Outcome::Single && proposal->candidates.size() == 1) {
		const auto& box = proposal->candidates.front().sourcePixels;
		const float width = float(picker.frame->width), height = float(picker.frame->height);
		picker.selection = {float(box[0]) / width, float(box[1]) / height,
			float(box[2]) / width, float(box[3]) / height};
		picker.advice = Advice::DialogueFound;
	} else if (proposal->outcome == VnDialogue::Outcome::Ambiguous) {
		picker.advice = Advice::Ambiguous;
	} else if (proposal->outcome == VnDialogue::Outcome::UnsupportedGeometry) {
		picker.advice = Advice::Unsupported;
	} else {
		picker.advice = Advice::NoDialogue;
	}
	InvalidateRect(window, nullptr, FALSE);
}

std::wstring_view AdviceText(Advice advice) noexcept {
	switch (advice) {
	case Advice::CropFound:
		return UiText(L"Suggested crop shown. Drag to adjust.", L"已框出建议范围，可拖动调整。",
			L"已標示建議範圍，可拖曳調整。", L"提案した範囲を表示しています。ドラッグして調整できます。");
	case Advice::NoCrop:
		return UiText(L"No clear dark bars found. You can drag to crop.", L"未找到明确的黑边，可手动框选。",
			L"找不到明顯的黑邊，可手動選取。", L"はっきりした黒帯が見つかりませんでした。手動で範囲を選べます。");
	case Advice::Checking:
		return UiText(L"Looking for dialogue…", L"正在查找对白区域…", L"正在尋找對話區域…", L"セリフの範囲を探しています…");
	case Advice::DialogueFound:
		return UiText(L"Review the suggested area before applying.", L"已框出建议区域。请检查后确认。",
			L"已標示建議區域。請確認後套用。", L"提案した範囲を確認してから適用してください。");
	case Advice::Ambiguous:
		return UiText(L"Multiple text areas found. Drag to choose.", L"找到多个候选，请手动框选。",
			L"找到多處可能的文字區域，請手動選取。", L"文字の範囲が複数見つかりました。ドラッグして選んでください。");
	case Advice::Unsupported:
		return UiText(L"Suggestions need 200–1920 pixels per side. Drag to select.", L"建议功能支持每边 200–1920 像素，可手动框选。",
			L"建議功能支援每邊 200–1920 像素，可手動選取。", L"自動提案は縦横ともに 200～1920 ピクセルに対応します。手動で範囲を選べます。");
	case Advice::NoDialogue:
		return UiText(L"No clear dialogue area found. Drag to select.", L"未找到明确的对白区域，可手动框选。",
			L"找不到明顯的對話區域，可手動選取。", L"セリフの範囲が見つかりませんでした。手動で範囲を選べます。");
	case Advice::Unavailable:
		return UiText(L"Could not check this frame. Drag to select.", L"暂时无法分析这帧，可手动框选。",
			L"無法檢查目前畫面，可手動選取。", L"この画面を確認できませんでした。手動で範囲を選べます。");
	case Advice::None:
		return {};
	}
	return {};
}

RECT ImageRect(HWND window, const Picker& picker) noexcept {
	RECT client{};
	GetClientRect(window, &client);
	const int inset = MulDiv(12, GetDpiForWindow(window), USER_DEFAULT_SCREEN_DPI);
	client.left += inset;
	client.top += inset;
	client.right -= inset;
	client.bottom -= inset * 4;
	return Magpie::StreamingGeometry::AspectFit({ LONG(picker.frame->width), LONG(picker.frame->height) }, client);
}

POINT ClampToImage(POINT pt, const RECT& image) noexcept {
	return {
		std::clamp(pt.x, image.left, image.right - 1),
		std::clamp(pt.y, image.top, image.bottom - 1)
	};
}

RECT DragRect(const Picker& picker) noexcept {
	const POINT a = *picker.dragStart;
	const POINT b = picker.dragEnd;
	return { std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x) + 1, std::max(a.y, b.y) + 1 };
}

RECT SelectionRect(const Picker& picker, const RECT& image) noexcept {
	if (picker.dragStart) {
		return DragRect(picker);
	}

	const LONG width = image.right - image.left;
	const LONG height = image.bottom - image.top;
	return {
		image.left + std::lround(picker.selection[0] * float(width)),
		image.top + std::lround(picker.selection[1] * float(height)),
		image.left + std::lround(picker.selection[2] * float(width)),
		image.top + std::lround(picker.selection[3] * float(height))
	};
}

void Paint(HWND window, const Picker& picker) noexcept {
	PAINTSTRUCT ps{};
	HDC dc = BeginPaint(window, &ps);
	RECT client{};
	GetClientRect(window, &client);
	FillRect(dc, &client, HBRUSH(COLOR_WINDOW + 1));
	const RECT image = ImageRect(window, picker);
	if (image.right > image.left && image.bottom > image.top) {
		BITMAPINFO bitmap = {};
		bitmap.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
		bitmap.bmiHeader.biWidth = LONG(picker.frame->width);
		bitmap.bmiHeader.biHeight = -LONG(picker.frame->height);
		bitmap.bmiHeader.biPlanes = 1;
		bitmap.bmiHeader.biBitCount = 32;
		bitmap.bmiHeader.biCompression = BI_RGB;
		SetStretchBltMode(dc, HALFTONE);
		SetBrushOrgEx(dc, 0, 0, nullptr);
		StretchDIBits(dc, image.left, image.top, image.right - image.left, image.bottom - image.top,
			0, 0, int(picker.frame->width), int(picker.frame->height), picker.frame->bgra.data(),
			&bitmap, DIB_RGB_COLORS, SRCCOPY);

		const RECT rect = SelectionRect(picker, image);
		HBRUSH outer = CreateSolidBrush(RGB(28, 31, 35));
		HBRUSH inner = CreateSolidBrush(RGB(255, 215, 72));
		RECT inset{ rect.left + 1, rect.top + 1, rect.right - 1, rect.bottom - 1 };
		FrameRect(dc, &rect, outer);
		FrameRect(dc, &inset, inner);
		DeleteObject(inner);
		DeleteObject(outer);
	}

	const int margin = MulDiv(12, GetDpiForWindow(window), USER_DEFAULT_SCREEN_DPI);
	const std::wstring_view description = picker.captureCrop
		? UiText(L"Drag to crop. B suggests black borders, Enter applies, Esc closes.",
			L"拖动框选。B 建议去除黑边，回车确认，Esc 关闭。",
			L"拖曳選取。B 建議去除黑邊，Enter 套用，Esc 關閉。", L"ドラッグで選択。B で黒帯を検出、Enter で適用、Esc で閉じます。")
		: UiText(L"Drag to select. T light text, Shift+T dark text. Enter applies, Esc closes.",
			L"拖动框选。T 浅色字，Shift+T 深色字。回车确认，Esc 关闭。",
			L"拖曳選取。T 淺色字，Shift+T 深色字。Enter 套用，Esc 關閉。",
			L"ドラッグで選択。T は明るい文字、Shift+T は暗い文字。Enter で適用、Esc で閉じます。");
	SetBkMode(dc, TRANSPARENT);
	SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
	TextOutW(dc, margin, client.bottom - margin * 3, description.data(), int(description.size()));
	const std::wstring_view advice = AdviceText(picker.advice);
	if (!advice.empty()) {
		TextOutW(dc, margin, client.bottom - margin * 3 / 2, advice.data(), int(advice.size()));
	}
	EndPaint(window, &ps);
}

LRESULT CALLBACK PickerProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
	auto* picker = reinterpret_cast<Picker*>(GetWindowLongPtrW(window, GWLP_USERDATA));
	if (message == WM_NCCREATE) {
		const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
		auto& owner = *static_cast<std::unique_ptr<Picker>*>(create->lpCreateParams);
		SetWindowLongPtrW(window, GWLP_USERDATA, LONG_PTR(owner.release()));
		return DefWindowProcW(window, message, wParam, lParam);
	}
	if (!picker) {
		return DefWindowProcW(window, message, wParam, lParam);
	}

	switch (message) {
	case WM_PAINT:
		Paint(window, *picker);
		return 0;
	case WM_DPICHANGED: {
		const RECT& next = *reinterpret_cast<const RECT*>(lParam);
		SetWindowPos(window, nullptr, next.left, next.top, next.right - next.left, next.bottom - next.top,
			SWP_NOZORDER | SWP_NOACTIVATE);
		return 0;
	}
	case WM_SIZE:
		if (picker->dragStart && GetCapture() == window) {
			picker->dragStart.reset();
			ReleaseCapture();
		}
		InvalidateRect(window, nullptr, FALSE);
		return 0;
	case WM_LBUTTONDOWN: {
		const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
		const RECT image = ImageRect(window, *picker);
		if (PtInRect(&image, pt)) {
			picker->advice = Advice::None;
			picker->useSuggestion = false;
			picker->dragStart = picker->dragEnd = pt;
			SetCapture(window);
			InvalidateRect(window, nullptr, FALSE);
		}
		return 0;
	}
	case WM_MOUSEMOVE:
	case WM_LBUTTONUP: {
		if (!picker->dragStart) {
			return 0;
		}
		const RECT image = ImageRect(window, *picker);
		if (image.right <= image.left || image.bottom <= image.top) {
			picker->dragStart.reset();
			ReleaseCapture();
			return 0;
		}

		picker->dragEnd = ClampToImage({ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) }, image);
		if (message == WM_LBUTTONUP) {
			const RECT rect = DragRect(*picker);
			const float width = float(image.right - image.left);
			const float height = float(image.bottom - image.top);
			if (rect.right - rect.left >= 3 && rect.bottom - rect.top >= 3) {
				picker->selection = {
					float(rect.left - image.left) / width, float(rect.top - image.top) / height,
					float(rect.right - image.left) / width, float(rect.bottom - image.top) / height
				};
			}
			picker->dragStart.reset();
			ReleaseCapture();
		}
		InvalidateRect(window, nullptr, FALSE);
		return 0;
	}
	case WM_CAPTURECHANGED:
		picker->dragStart.reset();
		InvalidateRect(window, nullptr, FALSE);
		return 0;
	case WM_TIMER:
		if (wParam == SuggestionTimer) {
			FinishDialogue(window, *picker);
			return 0;
		}
		break;
	case WM_KEYDOWN:
		if (wParam == 'B' && picker->captureCrop && !picker->dragStart && !(lParam & (LPARAM(1) << 30))) {
			const auto& frame = *picker->frame;
			const auto suggested = SuggestBlackBorderCrop(frame.bgra, frame.width, frame.height);
			if (suggested) {
				picker->selection = *suggested;
			}
			picker->advice = suggested ? Advice::CropFound : Advice::NoCrop;
			InvalidateRect(window, nullptr, FALSE);
			return 0;
		}
		if (wParam == 'T' && !picker->captureCrop && !picker->dragStart && !(lParam & (LPARAM(1) << 30))
			&& !(GetKeyState(VK_CONTROL) & 0x8000)) {
			const auto polarity = (GetKeyState(VK_SHIFT) & 0x8000) ? VnDialogue::Polarity::Dark : VnDialogue::Polarity::Light;
			RequestDialogue(window, *picker, polarity);
			InvalidateRect(window, nullptr, FALSE);
			return 0;
		}
		if (wParam == VK_RETURN) {
			picker->callback(picker->selection);
			DestroyWindow(window);
			return 0;
		}
		if (wParam == VK_ESCAPE) {
			DestroyWindow(window);
			return 0;
		}
		break;
	case WM_NCDESTROY:
		KillTimer(window, SuggestionTimer);
		SetWindowLongPtrW(window, GWLP_USERDATA, 0);
		delete picker;
		break;
	}
	return DefWindowProcW(window, message, wParam, lParam);
}

}

bool OpenDialoguePicker(HWND owner, std::unique_ptr<Magpie::CaptureSnapshot> frame,
	std::array<float, 4> current, bool captureCrop, RegionCallback callback)
{
	WNDCLASSW cls{};
	cls.hInstance = GetModuleHandleW(nullptr);
	cls.lpfnWndProc = PickerProc;
	cls.lpszClassName = ClassName;
	cls.hCursor = LoadCursorW(nullptr, IDC_CROSS);
	if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
		return false;
	}

	MONITORINFO monitor{ .cbSize = sizeof(monitor) };
	if (!GetMonitorInfoW(MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST), &monitor)) {
		return false;
	}
	const RECT& area = monitor.rcWork;
	const int width = (area.right - area.left) * 3 / 5;
	const int height = (area.bottom - area.top) * 3 / 5;
	const wchar_t* title = captureCrop
		? UiText(L"Crop source image", L"裁剪源画面", L"裁切原畫面", L"元の画面を切り抜く")
		: UiText(L"Choose dialogue rectangle", L"框选对白区域", L"選取對話區域", L"セリフの範囲を選択");
	auto picker = std::make_unique<Picker>(Picker{ std::move(frame), current, std::move(callback), captureCrop });
	HWND window = CreateWindowW(ClassName, title, WS_OVERLAPPEDWINDOW,
		(area.left + area.right - width) / 2, (area.top + area.bottom - height) / 2,
		width, height, owner, nullptr, cls.hInstance, &picker);
	if (!window) {
		return false;
	}
	// Fullscreen scaling itself can be topmost. The explicitly requested
	// picker must be mouse-accessible above it until the user closes it.
	if (!SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW)) {
		DestroyWindow(window);
		return false;
	}
	SetFocus(window);
	return true;
}

}
