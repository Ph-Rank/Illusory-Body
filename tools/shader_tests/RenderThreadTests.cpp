// SPDX-License-Identifier: GPL-3.0-only
// Standalone Windows test. No visible window, GPU, or live game required.
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <thread>
#include "RenderThreadLink.h"

using namespace Magpie::Graphics;

static void Check(bool ok, const char* reason) {
	if (!ok) {
		std::fprintf(stderr, "FAIL: %s (error %lu)\n", reason, GetLastError());
		std::exit(1);
	}
}

static void TestStartupAndResize() {
	RenderThreadLink link;
	Check(link.Initialize(), "create link");
	wil::unique_event_nothrow begin;
	Check(begin.try_create(wil::EventOptions::None, nullptr), "create begin");
	constexpr unsigned replies = 5000;
	unsigned metadata = 0;
	std::thread worker([&] {
		link.Publish(nullptr); // Detached, no local preview
		for (unsigned n = 1; n <= replies; ++n) {
			Check(WaitForSingleObject(begin.get(), 5000) == WAIT_OBJECT_0, "request did not arrive");
			metadata = n;
			link.Publish(reinterpret_cast<HANDLE>(UINT_PTR(n)));
		}
		Check(WaitForSingleObject(begin.get(), 5000) == WAIT_OBJECT_0, "final request");
		link.Publish(std::nullopt);
	});
	HANDLE texture = INVALID_HANDLE_VALUE;
	Check(link.Receive(worker.native_handle(), 5000, texture) == S_OK && !texture, "detached startup");
	for (unsigned n = 1; n <= replies; ++n) {
		SetEvent(begin.get());
		Check(link.Receive(worker.native_handle(), 5000, texture) == S_OK &&
			UINT_PTR(texture) == n && metadata == n, "stale texture or metadata");
	}
	SetEvent(begin.get());
	Check(link.Receive(worker.native_handle(), 5000, texture) == E_FAIL && !texture, "explicit failure");
	worker.join();
}

static void TestTermination() {
	{
		RenderThreadLink link;
		Check(link.Initialize(), "create link");
		std::thread worker([] {});
		HANDLE texture{};
		Check(link.Receive(worker.native_handle(), 2000, texture) == E_ABORT && link.Stopping(),
			"exit before publication");
		worker.join();
	}
	{
		RenderThreadLink link;
		Check(link.Initialize(), "create link");
		std::thread worker([&] {
			Check(WaitForSingleObject(link.StopEvent(), 2000) == WAIT_OBJECT_0, "timeout did not cancel");
			link.Publish(reinterpret_cast<HANDLE>(UINT_PTR(99)));
		});
		HANDLE texture{};
		Check(link.Receive(worker.native_handle(), 5, texture) == HRESULT_FROM_WIN32(ERROR_TIMEOUT) &&
			!texture && link.Stopping(), "work stalled");
		Check(WaitForSingleObject(worker.native_handle(), 2000) == WAIT_OBJECT_0, "late worker");
		Check(link.Receive(worker.native_handle(), 0, texture) == E_ABORT && !texture, "late reply reused");
		worker.join();
	}
	{
		RenderThreadLink link;
		Check(link.Initialize(), "create link");
		HANDLE texture{};
		Check(FAILED(link.Receive(nullptr, 0, texture)) && !texture && link.Stopping(), "invalid wait");
	}
}

static void TestWakes() {
	RenderThreadLink link;
	wil::unique_event_nothrow read, timer;
	Check(link.Initialize() && read.try_create(wil::EventOptions::None, nullptr) &&
		timer.try_create(wil::EventOptions::None, nullptr), "create wake events");
	MSG msg{};
	while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {}
	const auto wait = [&](HANDLE r, HANDLE t) { return WaitForFrame(link.StopEvent(), r, t, 50); };
	Check(wait(nullptr, nullptr) == FrameWake::Deadline, "idle timeout");
	Check(PostThreadMessageW(GetCurrentThreadId(), WM_APP + 1, 0, 0) != 0, "post old message");
	Check(PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE) && msg.message == WM_APP + 1, "peek");
	Check(wait(nullptr, nullptr) == FrameWake::Message, "already observed message");
	PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE);
	SetEvent(timer.get());
	Check(wait(nullptr, timer.get()) == FrameWake::Deadline, "timer alone");
	SetEvent(timer.get());
	SetEvent(read.get());
	Check(wait(read.get(), timer.get()) == FrameWake::External, "external wins timer race");
	Check(wait(read.get(), timer.get()) == FrameWake::Deadline, "timer preserved");
	SetEvent(read.get());
	Check(wait(read.get(), nullptr) == FrameWake::External, "external alone");
	Check(WaitForFrame(nullptr, nullptr, nullptr, 0) == FrameWake::Failure, "invalid stop event");
	SetEvent(read.get());
	SetEvent(timer.get());
	link.Stop();
	Check(wait(read.get(), timer.get()) == FrameWake::Stop &&
		wait(nullptr, nullptr) == FrameWake::Stop, "stop priority and persistence");

	RenderThreadLink sleeping;
	Check(sleeping.Initialize(), "create sleeping link");
	std::thread worker([&] {
		FrameWake reason;
		do {
			reason = WaitForFrame(sleeping.StopEvent(), nullptr, nullptr, 2000);
			while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {}
		} while (reason == FrameWake::Message);
		Check(reason == FrameWake::Stop, "no first captured frame");
	});
	sleeping.Stop();
	worker.join();
}

static void TestJobs() {
	RenderJobs jobs;
	Check(jobs.Begin() && jobs.Pending(), "reserve queued screenshot");
	std::atomic_uint started = 0;
	std::thread contenders[4];
	for (auto& t : contenders) {
		t = std::thread([&] {
			Check(jobs.Begin(), "admit while open");
			started.fetch_add(1);
			while (started.load() < 4) std::this_thread::yield();
			jobs.Finish();
			for (unsigned n = 0; n < 10000 && jobs.Begin(); ++n) jobs.Finish();
		});
	}
	while (started.load() < 4) std::this_thread::yield();
	jobs.Close();
	for (auto& t : contenders) t.join();
	Check(!jobs.Begin() && jobs.Pending(), "deny after close and retain accepted work");
	jobs.Finish();
	Check(!jobs.Pending() && !jobs.Begin(), "empty closed worker");
}

int main() {
	TestJobs();
	TestStartupAndResize();
	TestTermination();
	TestWakes();
	std::puts("PASS: 5000 texture exchanges, detached, exit, late reply, invalid waits, timer, input, read, stop, concurrent close");
}
