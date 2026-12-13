// SPDX-License-Identifier: GPL-3.0-only
#include "CompositionQueue.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <semaphore>

using namespace Magpie::Graphics;
using namespace std::chrono_literals;

namespace {

void Check(bool condition) {
	if (!condition) std::abort();
}

CompositionRequest Frame(LONG n) {
	return { { -n, n, n * 2, n * 3 }, { -n + 1, n + 2, n * 2 - 3, n * 3 - 4 }, uint64_t(n) };
}

void Verify(const CompositionRequest& frame) {
	const auto n = static_cast<LONG>(frame.publication);
	const auto ref = Frame(n);
	Check(EqualRect(&frame.canvas, &ref.canvas) && EqualRect(&frame.content, &ref.content));
}

void LatestOnly() {
	const auto producer = GetCurrentThreadId();
	std::binary_semaphore entered(0), allow(0);
	uint64_t seen[2]{};
	size_t count = 0;
	CompositionQueue queue;
	Check(!queue.Enabled() && !queue.Submit(Frame(1)));
	const auto receive = [&](const CompositionRequest& frame) noexcept {
		Check(GetCurrentThreadId() != producer);
		Check(count < 2);
		Verify(frame);
		seen[count++] = frame.publication;
		if (count == 1) {
			entered.release();
			Check(allow.try_acquire_for(5s));
		}
	};
	Check(queue.Start(receive) && !queue.Start(receive));
	Check(queue.Submit(Frame(1)));
	Check(entered.try_acquire_for(5s));
	// Hold the driver for the whole burst. Submission must not wait for it.
	for (LONG i = 2; i <= 100000; ++i) Check(queue.Submit(Frame(i)));
	allow.release();
	queue.Drain();
	Check(count == 2 && seen[0] == 1 && seen[1] == 100000);
	queue.Stop();
	Check(!queue.Submit(Frame(9)));
	queue.Stop();
}

void HandoffAndRebind() {
	uint64_t previous = 0;
	CompositionQueue queue;
	for (int session = 0; session < 8; ++session) {
		Check(queue.Start([&](const CompositionRequest& frame) noexcept {
			Verify(frame);
			Check(frame.publication > previous);
			previous = frame.publication;
		}));
		for (int size = 0; size < 64; ++size) {
			previous = 0;
			for (LONG n = 9; n <= 512; ++n) Check(queue.Submit(Frame(n)));
			queue.Drain();
			Check(previous == 512);
		}
		queue.Stop();
	}
}

void ScopeExit() {
	for (int i = 0; i < 24; ++i) {
		std::binary_semaphore entered(0);
		std::atomic<unsigned> returned = 0;
		{
			CompositionQueue queue;
			Check(queue.Start([&](const CompositionRequest& r) noexcept {
				Verify(r);
				entered.release();
				std::this_thread::yield();
				++returned;
			}));
			Check(queue.Submit(Frame(99)));
			Check(entered.try_acquire_for(5s));
		}
		Check(returned == 1);
	}
}

} // namespace

int main() {
	LatestOnly();
	HandoffAndRebind();
	ScopeExit();
	std::puts("PASS composition queue: latest of 100000, 512 rebinds, 24 active shutdowns");
}
