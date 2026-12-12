// SPDX-License-Identifier: GPL-3.0-only
#include <cstdlib>
#include <cstdio>
#include "CaptureRetirement.h"

static void Check(bool valid, const char* text) {
	if (!valid) {
		std::fprintf(stderr, "FAIL: %s (error %lu)\n", text, GetLastError());
		std::exit(1);
	}
}
struct FakeCapture {
	std::atomic<unsigned> steps{0};
	HANDLE block = nullptr;
	bool throwing = false;
};
struct Resource {
	FakeCapture* capture;
	unsigned phase;
	Resource(std::nullptr_t) noexcept : capture(nullptr), phase(0) {}
	Resource(FakeCapture& owner, unsigned step) noexcept : capture(&owner), phase(step) {}
	Resource& operator=(Resource&& other) noexcept {
		capture = std::exchange(other.capture, nullptr);
		phase = other.phase;
		return *this;
	}
	explicit operator bool() const noexcept { return capture != nullptr; }
	void Close() const {
		Check(capture->steps.fetch_add(1) == phase, "close once in session, pool order");
		if (!phase && capture->block)
			Check(WaitForSingleObject(capture->block, 5000) == WAIT_OBJECT_0, "closure was released");
		if (!phase && capture->throwing) throw winrt::hresult_error(E_ABORT);
	}
};

using Retirement = Magpie::Graphics::CaptureRetirement<Resource, Resource>;

static void WaitForCount(unsigned count) {
	const auto start = GetTickCount64();
	while (Retirement::Outstanding() != count && GetTickCount64() - start < 5000) Sleep(1);
	Check(Retirement::Outstanding() == count, "all slots returned");
}

int main() {
	{
		auto unused = Retirement::Reserve();
		Check(unused && Retirement::Outstanding() == 1, "reserve before capture");
	}
	auto noSession = Retirement::Reserve();
	Retirement::Submit(std::move(noSession), nullptr, nullptr);
	Check(Retirement::Outstanding() == 0, "start failure resets reservation");
	FakeCapture stuck;
	stuck.block = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	Check(stuck.block != nullptr, "create gate");
	auto first = Retirement::Reserve();
	Resource session(stuck, 0), pool(stuck, 1);
	Retirement::Submit(std::move(first), std::move(session), std::move(pool));
	Check(!session && !pool && !first, "sole ownership transferred");
	auto second = Retirement::Reserve();
	Check(second && !Retirement::Reserve(), "bounded admission");
	const auto start = GetTickCount64();
	while (!stuck.steps.load() && GetTickCount64() - start < 2000) Sleep(1);
	Check(stuck.steps == 1, "a blocked session cannot close its pool");
	Check(SetEvent(stuck.block) != FALSE, "release closure");
	WaitForCount(1);
	Check(stuck.steps == 2 && Retirement::TakeFailure() == S_OK, "both resources released");
	CloseHandle(stuck.block);
	FakeCapture failed;
	failed.throwing = true;
	Retirement::Submit(std::move(second), Resource(failed, 0), Resource(failed, 1));
	WaitForCount(0);
	Check(failed.steps == 2 && Retirement::TakeFailure() == E_ABORT &&
		Retirement::TakeFailure() == S_OK, "session failure recorded once, pool still closed");
	for (unsigned n = 0; n != 128; ++n) {
		FakeCapture ok;
		auto slot = Retirement::Reserve();
		Check(bool(slot), "reserve repeatedly");
		Retirement::Submit(std::move(slot), Resource(ok, 0), Resource(ok, 1));
		WaitForCount(0);
		Check(ok.steps == 2 && Retirement::TakeFailure() == S_OK, "repeat shutdown");
	}
	std::puts("PASS: stalled and failed capture close, bounded admission, 128 session restarts");
}
