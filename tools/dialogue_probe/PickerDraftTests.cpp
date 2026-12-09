// SPDX-License-Identifier: GPL-3.0-only
// Compile the real picker procedure in this test translation unit. The test creates
// an HWND_MESSAGE window and never invokes OpenDialoguePicker or shows any window.
#include "../../src/VnUpscaler/DialoguePicker.cpp"

#include <cwchar>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {

using Bounds = std::array<float, 4>;
constexpr Bounds Previous{ .215f, .455f, .821f, .929f };

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

int Number(const wchar_t* word, int minimum, int maximum) {
    wchar_t* end = nullptr;
    const auto value = std::wcstol(word, &end, 10);
    Require(word != end && !*end && value >= minimum && value <= maximum, "Invalid fixture dimension or coordinate");
    return int(value);
}

struct InputState {
    HWND foreground;
    POINT cursor;
    RECT clip;
};

InputState ReadInputState() {
    InputState current{ .foreground = GetForegroundWindow() };
    Require(GetCursorPos(&current.cursor) && GetClipCursor(&current.clip), "Could not read existing desktop state");
    return current;
}

void WaitFor(const std::function<bool()>& condition, const char* timeout) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!condition()) {
        Require(std::chrono::steady_clock::now() < deadline, timeout);
        Sleep(2);
    }
}

}

int wmain(int argc, wchar_t** argv) {
    if (argc != 7 && argc != 11) {
        std::cerr << "Usage: PickerDraftTests <input.bgra|-> <width> <height> <light|dark> "
                     "<single|ambiguous|absent|unsupported> <enter|escape|immediate|repeat> [l t r b]\n";
        return 2;
    }
    try {
        const InputState before = ReadInputState();
        const int width = Number(argv[2], 1, 4096), height = Number(argv[3], 1, 4096);
        const std::wstring_view mode = argv[4], outcome = argv[5], action = argv[6];
        Require(mode == L"light" || mode == L"dark", "Unknown keyboard polarity");
        Require(outcome == L"single" || outcome == L"ambiguous" || outcome == L"absent" || outcome == L"unsupported",
            "Unknown expected outcome");
        Require(action == L"enter" || action == L"escape" || action == L"immediate" || action == L"repeat",
            "Unknown test action");

        auto frame = std::make_shared<Magpie::CaptureSnapshot>();
        frame->width = uint32_t(width);
        frame->height = uint32_t(height);
        if (outcome != L"unsupported") {
            frame->bgra.resize(size_t(width) * height);
            std::ifstream input(std::filesystem::path(argv[1]), std::ios::binary);
            Require(bool(input.read(reinterpret_cast<char*>(frame->bgra.data()),
                std::streamsize(frame->bgra.size() * sizeof(uint32_t)))), "Could not read exact selected frame");
        }
        Bounds expected = Previous;
        if (outcome == L"single" && action != L"immediate" && action != L"repeat") {
            Require(argc == 11, "Expected source rectangle is missing");
            expected = {float(Number(argv[7], 0, width)) / float(width), float(Number(argv[8], 0, height)) / float(height),
                float(Number(argv[9], 0, width)) / float(width), float(Number(argv[10], 0, height)) / float(height)};
        }
        Bounds applied{};
        unsigned calls = 0;
        auto picker = std::make_unique<Vn::Picker>(Vn::Picker{frame, Previous,
            [&](Bounds value) { applied = value; ++calls; }, false});
        constexpr wchar_t className[] = L"VN_Research_MessageOnlyPicker";
        const auto instance = GetModuleHandleW(nullptr);
        const WNDCLASSW cls{ .lpfnWndProc = Vn::PickerProc, .hInstance = instance, .lpszClassName = className };
        Require(RegisterClassW(&cls) != 0, "Could not register isolated window procedure");
        const HWND window = CreateWindowExW(0, className, nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, &picker);
        Require(window && !IsWindowVisible(window), "Could not create an invisible message-only picker");
        const auto cleanup = wil::scope_exit([&] { if (IsWindow(window)) DestroyWindow(window); });
        auto* draft = reinterpret_cast<Vn::Picker*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        Require(draft && !picker && draft->selection == Previous, "Initial draft is unavailable");

        // Shift is scoped to the queue of this console test thread. Only our own
        // message-only HWND receives the test key message.
        std::array<BYTE, 256> keys{};
        Require(GetKeyboardState(keys.data()) != 0, "Could not read private thread keyboard state");
        auto edit = keys;
        edit[VK_SHIFT] = (mode == L"dark") ? 0x80 : 0;
        edit[VK_CONTROL] = 0;
        Require(SetKeyboardState(edit.data()) != 0, "Could not set private thread keyboard state");
        SendMessageW(window, WM_KEYDOWN, 'T', 1 | (action == L"repeat" ? (LPARAM(1) << 30) : 0));
        Require(SetKeyboardState(keys.data()) != 0, "Could not restore private thread keyboard state");

        auto pending = draft->pending;
        if (action == L"repeat") {
            Require(!pending && draft->advice == Vn::Advice::None, "Key repeat started an unexpected selection request");
        } else {
            Require(pending && pending->polarity == (mode == L"dark" ? VnDialogue::Polarity::Dark : VnDialogue::Polarity::Light),
                "Picker queued a different text polarity");
            Require(calls == 0, "Selecting T applied the draft directly");
            if (action != L"immediate") {
                WaitFor([&] {
                    MSG queued{};
                    if (PeekMessageW(&queued, window, WM_TIMER, WM_TIMER, PM_REMOVE)) DispatchMessageW(&queued);
                    return !draft->pending;
                }, "Picker did not poll its completed thread-pool request");
                const auto advice = outcome == L"single" ? Vn::Advice::DialogueFound
                    : outcome == L"ambiguous" ? Vn::Advice::Ambiguous
                    : outcome == L"unsupported" ? Vn::Advice::Unsupported : Vn::Advice::NoDialogue;
                Require(draft->advice == advice, "The picker displayed an unexpected suggestion outcome");
            }
        }
        Require(draft->selection == expected && calls == 0, "The draft changed prematurely or to an unexpected rectangle");
        SendMessageW(window, WM_KEYDOWN, action == L"escape" ? VK_ESCAPE : VK_RETURN, 1);
        Require(!IsWindow(window), "The message-only picker did not close");
        Require(action == L"escape" ? !calls : calls == 1 && applied == expected,
            "Enter/Escape changed the existing callback contract");
        if (pending) {
            WaitFor([&] { return pending->ready.load(std::memory_order_acquire); }, "Worker did not complete after picker closed");
        }
        const InputState after = ReadInputState();
        Require(before.foreground == after.foreground && before.cursor.x == after.cursor.x && before.cursor.y == after.cursor.y
            && EqualRect(&before.clip, &after.clip), "Existing desktop focus, cursor or clipping changed during test");
        std::cout << "{\"pass\":true,\"callbacks\":" << calls
                  << ",\"message_only\":true,\"foreground_cursor_clip_unchanged\":true}\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
