// SPDX-License-Identifier: GPL-3.0-only
#include "StaDispatcher.h"
#include "include/ScalingThreadLink.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>

using namespace Magpie;
using winrt::Windows::System::DispatcherQueue;
#define REQUIRE(expression) do { if (!(expression)) { \
	std::fprintf(stderr, "FAILED %s (%d), win32=%lu\n", #expression, __LINE__, GetLastError()); \
	std::exit(1); \
} } while (false)

static void TestCloseDuringInitialization() {
	ScalingThreadLink link;
	REQUIRE(link.Initialize());
	std::thread worker([&] {
		REQUIRE(link.Wait(5000) == ScalingWake::Stop);
		REQUIRE(!link.Publish());
	});
	REQUIRE(!link.Ready(worker.native_handle(), 0));
	link.Close();
	link.Close();
	REQUIRE(!link.Ready(worker.native_handle(), INFINITE));
	REQUIRE(WaitForScalingThread(worker.native_handle()));
	worker.join();

	ScalingThreadLink failed;
	REQUIRE(failed.Initialize());
	std::thread exited([] {});
	REQUIRE(!failed.Ready(exited.native_handle(), 5000));
	exited.join();
}

static void TestWakeOrder() {
	ScalingThreadLink link;
	REQUIRE(link.Initialize());
	wil::unique_event_nothrow timer, relay;
	REQUIRE(timer.try_create(wil::EventOptions::None, nullptr));
	REQUIRE(relay.try_create(wil::EventOptions::None, nullptr));
	REQUIRE(link.Wait(0) == ScalingWake::Timeout);
	REQUIRE(SetEvent(timer.get()));
	REQUIRE(SetEvent(relay.get()));
	REQUIRE(link.Wait(0, timer.get(), relay.get()) == ScalingWake::Timer);
	REQUIRE(link.Wait(0, timer.get(), relay.get()) == ScalingWake::Relay);
	REQUIRE(SetEvent(relay.get()));
	REQUIRE(link.Wait(0, nullptr, relay.get()) == ScalingWake::Relay);
	REQUIRE(SetEvent(timer.get()));
	REQUIRE(link.Wait(0, timer.get()) == ScalingWake::Timer);
	REQUIRE(PostThreadMessageW(GetCurrentThreadId(), WM_APP, 0, 0));
	REQUIRE(link.Wait(0) == ScalingWake::Message);
	MSG msg{};
	REQUIRE(PeekMessageW(&msg, nullptr, WM_APP, WM_APP, PM_REMOVE));
	link.Close();
	REQUIRE(SetEvent(timer.get()));
	REQUIRE(link.Wait(1, timer.get()) == ScalingWake::Stop);
	REQUIRE(link.Wait(0) == ScalingWake::Stop);
}

static void TestOwnerQuit() {
	wil::unique_event_nothrow called;
	REQUIRE(called.try_create(wil::EventOptions::None, nullptr));
	const DWORD owner = GetCurrentThreadId();
	std::thread worker([&] {
		REQUIRE(PostThreadMessageW(owner, WM_QUIT, 93, 0));
		REQUIRE(SetEvent(called.get()));
		Sleep(25);
	});
	REQUIRE(WaitForSingleObject(called.get(), 5000) == WAIT_OBJECT_0);
	REQUIRE(WaitForScalingThread(worker.native_handle()));
	worker.join();
	MSG msg{};
	REQUIRE(PeekMessageW(&msg, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE));
	REQUIRE(msg.message == WM_QUIT && msg.wParam == 93);
}

static void TestApartmentConflict() {
	std::thread worker([] {
		REQUIRE(SUCCEEDED(RoInitialize(RO_INIT_MULTITHREADED)));
		DispatcherQueue queue{ nullptr };
		{
			StaDispatcher d;
			REQUIRE(d.Start(queue) == RPC_E_CHANGED_MODE);
			REQUIRE(!queue);
			REQUIRE(d.Shutdown() == S_FALSE);
		}
		RoUninitialize();
	});
	worker.join();
}

static void TestShutdown(bool explicitShutdown) {
	ScalingThreadLink link;
	REQUIRE(link.Initialize());
	wil::unique_event_nothrow submitted;
	REQUIRE(submitted.try_create(wil::EventOptions::None, nullptr));
	DispatcherQueue published{ nullptr };
	unsigned callbacks = 0;
	std::thread worker([&] {
		StaDispatcher dispatcher;
		REQUIRE(dispatcher.Start(published) == S_OK);
		REQUIRE(dispatcher.Start(published) == E_UNEXPECTED);
		REQUIRE(link.Publish());
		// Hold the queue until the owner has submitted a backlog and closed.
		REQUIRE(WaitForSingleObject(submitted.get(), 5000) == WAIT_OBJECT_0);
		REQUIRE(link.Wait(0) == ScalingWake::Stop);
		if (explicitShutdown) {
			REQUIRE(dispatcher.Shutdown() == S_OK);
			REQUIRE(dispatcher.Shutdown() == S_FALSE);
		}
	});
	REQUIRE(link.Ready(worker.native_handle(), 5000));
	REQUIRE(link.Ready(worker.native_handle(), 0));
	REQUIRE(!link.Publish());
	const auto tid = GetThreadId(worker.native_handle());
	for (unsigned i = 0; i < 64; ++i) {
		REQUIRE(published.TryEnqueue([&, i] {
			REQUIRE(tid == GetCurrentThreadId());
			REQUIRE(callbacks++ == i);
		}));
	}
	link.Close();
	REQUIRE(SetEvent(submitted.get()));
	REQUIRE(!link.Ready(worker.native_handle(), 0));
	REQUIRE(WaitForSingleObject(worker.native_handle(), 5000) == WAIT_OBJECT_0);
	worker.join();
	REQUIRE(callbacks == 64);
	REQUIRE(!published.TryEnqueue([] { REQUIRE(false); }));
}

int main() {
	TestCloseDuringInitialization();
	TestWakeOrder();
	TestOwnerQuit();
	TestApartmentConflict();
	for (unsigned i = 0; i < 8; ++i) TestShutdown(i % 2 == 0);
	DWORD before, after;
	REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &before));
	for (unsigned i = 0; i < 128; ++i) TestShutdown(i % 2 == 0);
	REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &after));
	std::printf("128 STA shutdowns, 8192 queued callbacks, handles %lu -> %lu\n", before, after);
	REQUIRE(after <= before + 8);
}
