// SPDX-License-Identifier: GPL-3.0-only
#include "UiSession.h"
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace {
using namespace std::chrono_literals;
constexpr UINT Request = WM_APP + 77;

void Check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
struct Closer { void operator()(HANDLE value) const noexcept { CloseHandle(value); } };
using Handle = std::unique_ptr<void, Closer>;

struct Pipe {
	Handle read, write;
	Pipe() {
		HANDLE input{}, output{};
		Check(bool(CreatePipe(&input, &output, nullptr, 4096)), "create local pipe");
		read.reset(input);
		write.reset(output);
	}
	void Send(std::string_view bytes) const {
		DWORD written = 0;
		Check(WriteFile(write.get(), bytes.data(), DWORD(bytes.size()), &written, nullptr) && written == bytes.size(), "send test request");
	}
	DWORD Available() const {
		DWORD count = 0;
		Check(bool(PeekNamedPipe(read.get(), nullptr, 0, nullptr, &count, nullptr)), "inspect own reply pipe");
		return count;
	}
};

template<class Condition> void Until(Condition ready) {
	const auto deadline = std::chrono::steady_clock::now() + 2s;
	while (!ready()) {
		Check(std::chrono::steady_clock::now() < deadline, "timed out waiting for authored pipe event");
		MSG msg{};
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
		MsgWaitForMultipleObjectsEx(0, nullptr, 5, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
	}
}

struct Pair {
	Pipe input, output;
	std::unique_ptr<Vn::UiSession> session;
	std::vector<std::string> requests;
	bool ended = false;
	HWND panel = nullptr;

	static std::string Reply(HWND window, std::string_view request) {
		auto& state = *reinterpret_cast<Pair*>(GetWindowLongPtrW(window, GWLP_USERDATA));
		state.requests.emplace_back(request);
		if (request == "nested") SendMessageW(window, Request, 0, 0);
		if (request == "large-reply") return std::string(128 * 1024, 'z');
		return std::to_string(request.size());
	}
	static LRESULT CALLBACK Proc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
		if (msg == WM_NCCREATE) {
			auto params = reinterpret_cast<const CREATESTRUCTW*>(lp);
			SetWindowLongPtrW(window, GWLP_USERDATA, LONG_PTR(params->lpCreateParams));
		}
		if (msg == Request) {
			auto& self = *reinterpret_cast<Pair*>(GetWindowLongPtrW(window, GWLP_USERDATA));
			if (!self.session->Dispatch(window, Reply)) self.ended = true;
			return 0;
		}
		return DefWindowProcW(window, msg, wp, lp);
	}
	Pair() {
		const HANDLE oldIn = GetStdHandle(STD_INPUT_HANDLE), oldOut = GetStdHandle(STD_OUTPUT_HANDLE);
		Check(bool(SetStdHandle(STD_INPUT_HANDLE, input.read.get())), "redirect test input");
		const BOOL redirected = SetStdHandle(STD_OUTPUT_HANDLE, output.write.get());
		if (redirected) session = Vn::UiSession::Open();
		SetStdHandle(STD_INPUT_HANDLE, oldIn);
		SetStdHandle(STD_OUTPUT_HANDLE, oldOut);
		Check(redirected && session, "open own UI session");
		panel = CreateWindowW(L"VnLocalPipeTests", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), this);
		Check(panel && session->Start(panel, Request), "start local message-only session");
	}
	~Pair() {
		session->Stop();
		if (panel) DestroyWindow(panel);
	}
	void ExpectBytes(std::string_view expected) {
		Until([&] { return output.Available() >= expected.size(); });
		std::string bytes(expected.size(), '\0');
		DWORD count = 0;
		Check(ReadFile(output.read.get(), bytes.data(), DWORD(bytes.size()), &count, nullptr) && count == bytes.size() && bytes == expected,
			"responses did not preserve order and content");
	}
};
}

int main() {
	try {
		WNDCLASSW cls{};
		cls.lpfnWndProc = Pair::Proc;
		cls.hInstance = GetModuleHandleW(nullptr);
		cls.lpszClassName = L"VnLocalPipeTests";
		Check(bool(RegisterClassW(&cls)), "register test panel");
		{
			Pair pair;
			pair.input.Send("one\nne");
			pair.ExpectBytes("3\n");
			pair.input.Send("sted\nlast\n");
			pair.ExpectBytes("6\n4\n");
			Check(pair.requests == std::vector<std::string>{"one", "nested", "last"}, "nested loop repeated a request");
			pair.input.Send(std::string(16384, 'x') + "\n");
			pair.ExpectBytes("16384\n");
			pair.input.Send(std::string(16385, 'y') + "\n");
			Until([&] { return pair.ended; });
			Check(pair.requests.size() == 4, "overlength request reached the handler");
		}
		{
			Pair pair;
			pair.input.write.reset();
			Until([&] { return pair.ended; });
			Check(pair.requests.empty(), "EOF was processed as a request");
		}
		{
			Pair pair;
			pair.input.Send("large-reply\n");
			Until([&] { return !pair.requests.empty() && pair.output.Available() > 0; });
			pair.session->Stop(); // The peer keeps both pipes open and never reads the full reply.
		}
		{
			Pair pair;
			pair.input.Send("pending\n");
			MSG posted{};
			Check(MsgWaitForMultipleObjectsEx(0, nullptr, 1000, QS_POSTMESSAGE, MWMO_INPUTAVAILABLE) != WAIT_TIMEOUT &&
				PeekMessageW(&posted, pair.panel, Request, Request, PM_NOREMOVE), "peer request was not posted");
			pair.session->Stop(); // The GUI can close without dispatching a queued request.
		}
		{ Pair pair; pair.session->Stop(); } // Cancel a blocking read from a live peer.
		std::puts("{\"status\":\"pass\",\"cases\":[\"split-and-coalesced\",\"nested\",\"limits\",\"EOF\",\"blocked-write\",\"pending-request\",\"blocked-read\"]}");
		return 0;
	} catch (const std::exception& ex) {
		std::fprintf(stderr, "%s\n", ex.what());
		return 1;
	}
}
