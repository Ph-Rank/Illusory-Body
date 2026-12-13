// SPDX-License-Identifier: GPL-3.0-only
#include "VnInputCore.h"
#include "VnCursorMask.h"
#include "VnGameCursor.h"
#include "VnContactPath.h"
#include "VnGestureQueue.h"
#include "VnRelaySession.h"
#include "VnReleaseProgress.h"
#include <chrono>
#include <semaphore>
#include "VnPointerHandoff.h"
#include "VnPressHits.h"
#include "PlaybackSession.h"
#include "include/ScalingFeedback.h"
#include "VnInputQueue.h"
#include "VnRelayIntent.h"
#include "VnRelayViews.h"
#include "VnNativeDelivery.h"
#include "VnProjection.h"
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace {
using namespace Magpie::InputCore;

void Check(bool ok, const char* message) {
	if (ok) return;
	std::fprintf(stderr, "FAIL: %s\n", message);
	std::exit(1);
}

Report Event(UINT message, LONG n) {
	return { .position = {n, -n}, .message = message, .physicalSequence = 1, .layout = 9,
		.enqueuedAt = ULONGLONG(n), .localMouse = true, .unroutedHardwareSequence = 1 };
}

void TestLocalDisplay() {
	ReportInbox queue;
	Check(!queue.LatestLocalPoint(), "empty display");
	for (int i=0; i<100; ++i) {
		Check(queue.Push(Event(WM_MOUSEMOVE, i), false), "wrap display");
		queue.pop_front();
	}
	const auto first = Event(WM_LBUTTONDOWN, 20);
	const auto next = Event(WM_MOUSEMOVE, 40);
	for (int barrier=0; barrier<7; ++barrier) {
		queue.clear();
		auto changed = Event(WM_MOUSEMOVE, 50);
		switch (barrier) {
		case 0: changed.localMouse = false; break;
		case 1: changed.originalButton = true; changed.message = WM_LBUTTONDOWN; break;
		case 2: ++changed.layout; break;
		case 3: ++changed.physicalSequence; break;
		case 4: ++changed.unroutedHardwareSequence; break;
		case 5: changed.message = WM_MOUSELEAVE; break;
		case 6: changed.message = WM_MOUSEWHEEL; break;
		}
		Check(queue.Push(first,false), "enqueue visible press");
		const auto head = queue.Peek();
		Check(queue.Push(Event(WM_LBUTTONUP,20),false) && queue.Push(next,false) &&
			queue.Push(Event(WM_RBUTTONDOWN,40),false) && queue.Push(changed,false) &&
			queue.Push(Event(WM_LBUTTONUP,60),false), "queue display barrier");
		const auto image = queue.LatestLocalPoint();
		Check(image && image->x == 40 && image->y == -40, "artwork observes only its own local run");
		Check(head && head->report.position.x == 20 && queue.Consume(*head) &&
			queue.front().message == WM_LBUTTONUP && queue.front().position.x == 20, "artwork cannot retarget a press");
	}
}

void TestGestureQueue() {
	struct Example {
		ContactPath path;
		int remaining;
	};
	GestureQueue<Example, 3> queue;
	const Example initial{ ContactPath({ 10, 20 }), 240 };
	Check(queue.Push(initial), "enqueue gesture");
	const auto observed = queue.HeadVersion();
	{
		auto active = queue.Begin();
		active->remaining -= 120;
		Check(queue.front().remaining == 120 && queue.back().remaining == 120, "visible progress during callback");
		Check(queue.Push(initial), "a callback can enqueue unrelated input");
		Check(queue.back().remaining == 240 && active.Current(), "appending preserves the current gesture");
		bool rejected = false;
		try { auto nested = queue.Begin(); (void)nested; }
		catch (const InteractionCanceled&) { rejected = true; }
		Check(rejected, "a gesture cannot dispatch itself recursively");
	}
	queue.CheckHead(observed);
	Check(queue.front().remaining == 120, "commit partial wheel progress");
	{
		auto active = queue.Begin();
		auto& retained = active.Get();
		queue.clear();
		for (int n = 0; n < 3; ++n) Check(queue.Push(initial), "replace canceled gesture after wrap");
		Check(!queue.Push(initial) && queue.size() == 3, "bounded gesture queue");
		retained.remaining = 0;
		retained.path.Append({ 100, 100 });
		Check(!active.Current() && queue.front().path.size() == 1, "retired references remain private");
		bool rejected = false;
		try { active.Consume(); }
		catch (const InteractionCanceled&) { rejected = true; }
		Check(rejected, "a late completion cannot pop the replacement");
		rejected = false;
		try { queue.CheckHead(observed); }
		catch (const InteractionCanceled&) { rejected = true; }
		Check(rejected, "a late hover handoff cannot erase another gesture");
	}
	Check(queue.size() == 3 && queue.front().remaining == 240, "late progress cannot overwrite a new head");
	{
		auto active = queue.Begin();
		active->remaining = 0;
		active.Consume();
		Check(queue.size() == 2 && !active.Current() && queue.front().remaining == 240, "detach before injection");
	}
	for (int i = 0; i < 1024; ++i) {
		auto active = queue.Begin();
		Check(queue.Push(initial), "reuse free gesture storage");
		active.Consume();
	}
	Check(queue.size() == 2 && queue.front().remaining == 240, "gesture queue wraparound");
}

void TestContactPath() {
	ContactPath path({ -91, -17 });
	path.Append({ -91, -17 });
	path.Append({ -90, -14 });
	const auto copy = path;
	path.Append({ -89, -11 });
	Check(path.size() == 2 && path.AtOrLast(1).y == -11 && copy.AtOrLast(1).y == -14, "gesture owns its path");
	for (LONG i = 0; i < 512; ++i) path.Append({ i, 35 * (i & 1) });
	Check(path.size() == 32 && path.front().x == -91 && path.AtOrLast(31).x == 511 &&
		path.AtOrLast(32).y == 35, "first down and last drag point survive pressure");
}

void TestPointerHandoff() {
	using D = HandoffDecision;
	constexpr uint64_t base = 1ull << 36;
	constexpr CursorStamp owner{13, 27, 0xffffffffu};
	constexpr CursorAnchor target{{-1771, -231}, owner}, native{{-968, 83}, owner};
	PointerHandoff handoff;
	Check(!handoff.Tracking() && !handoff.Settling() && !handoff.Retire(base, target), "idle takeover");
	handoff.Begin(base);
	Check(handoff.Tracking() && handoff.Committed(base+19, true, false) == D::Wait &&
		handoff.Committed(base+20, true, false) == D::FollowActual &&
		handoff.Committed(base+21, true, true) == D::FollowCommitted, "deferred physical ownership");
	Check(handoff.HeldAtOrigin(base+25) == D::Wait && handoff.Delay() == 2 &&
		handoff.HeldAtOrigin(base+26) == D::Cancel, "takeover held past release budget");
	handoff.Reset();
	handoff.Begin(base);
	Check(handoff.Desktop(base+80, false, false) == D::FollowCommitted &&
		handoff.Desktop(base+93, true, false) == D::FollowActual &&
		handoff.Desktop(base+94, true, false) == D::Present && !handoff.Tracking(), "desktop presentation delay");
	handoff.Begin(base);
	Check(handoff.Desktop(base, false, false) == D::FollowCommitted &&
		handoff.Desktop(base+38, false, false) == D::Present, "desktop presentation ceiling");
	for (auto stamp : { CursorStamp{14, 27, owner.hardware}, CursorStamp{13, 28, owner.hardware}, CursorStamp{13, 27, 0} }) {
		handoff.Begin(base);
		Check(handoff.Retire(base, target) && handoff.Settling() &&
			handoff.Anchor().point.x == -1771 && handoff.Anchor().stamp == owner, "own original projection");
		handoff.EndTracking();
		Check(handoff.Observe(base+1, {native.point,stamp}, true, true) == D::Superseded &&
			!handoff.Settling() && handoff.Observe(base+2, native, true, true) == D::Ignore,
			"change of layout, owner or hardware revokes correction");
	}
	handoff.Begin(base);
	Check(handoff.Retire(base, target) && handoff.Observe(base+6, native, true, true) == D::Correct &&
		handoff.Remaining() == 12 && handoff.Delay() == 1, "one correction with original deadline");
	Check(handoff.Observe(base+7, native, true, true) == D::Wait && handoff.Delay() == 11 &&
		handoff.Observe(base+18, target, false, true) == D::Settled, "confirmed final cursor pixel");
	handoff.Begin(base);
	Check(handoff.Retire(base, target) && handoff.Observe(base+18, native, true, true) == D::Superseded,
		"late promotion cannot move cursor");
	handoff.Begin(base);
	Check(handoff.Retire(base, target) && handoff.Incoming() == D::Superseded &&
		!handoff.Settling(), "a queued remote report owns the next point");
}

void TestPressHits() {
	PressHits hits;
	const RECT picture{-90, -10, 10, 10};
	const auto pixels = [&](uint64_t now, LONG radius = -1) {
		return hits.ExtraPixels(picture, {0, 0}, radius, now);
	};
	const PressHits::Shape empty{};
	hits.Remember({0, 0}, 40);
	Check(pixels(0, 0) == empty, "open pixel is not an extra hit");
	hits.Remember({0, 0}, 41);
	Check(pixels(40, 0) == empty && pixels(40) != empty && pixels(41) == empty, "renewed lease");
	hits.Remember({1, -1}, 45);
	Check(pixels(0, 1) == empty && pixels(0, 0) != empty, "padding covers adjacent pixels only");
	const auto pair = pixels(0);
	hits.Remember({0, 0}, 46);
	hits.Remember({10, 0}, 47);
	hits.Remember({1, 10}, 48);
	Check(pixels(0) == pair, "order and hits outside the picture do not change the region");
	hits.Clear();
	Check(pixels(0) == empty, "layout invalidation drops retained pixels");
	for (LONG x = 0; x != 8; ++x) hits.Remember({x, 0}, 50 + x);
	hits.Remember({0, 0}, 60);
	hits.Remember({8, 0}, 70);
	const auto bounded = pixels(0);
	Check(bounded.end() - bounded.begin() == 8 && bounded.begin()->x == 2, "replace oldest without exposing a gap");
	Check(hits.OpenPixels(picture, POINT{3, 0}, 0) == bounded &&
		hits.OpenPixels(picture, POINT{8, 0}, 0) == bounded, "revisiting exact hits keeps the same region");
	Check(hits.OpenPixels(picture, std::nullopt, 0) == bounded &&
		hits.OpenPixels(picture, POINT{10, 0}, 0) == bounded, "unrequested and out of bounds pixels stay closed");
	const auto withNewTarget = hits.OpenPixels(picture, POINT{-2, 0}, 0);
	Check(withNewTarget.end() - withNewTarget.begin() == 9 &&
		(withNewTarget.end() - 1)->x == -2, "one exact target plus all eight leases");
	const auto only = hits.OpenPixels(picture, POINT{1, 0}, 70);
	Check(only.end() - only.begin() == 1 && only.begin()->x == 1, "expiry preserves the current target only");
	Check(pixels(57) != empty && pixels(70) == empty, "expiry without new input");
	hits.Remember({-90, -10}, 74);
	const auto edge = hits.ExtraPixels(picture, {LONG_MAX, LONG_MIN}, 1, 70);
	Check(edge != empty && edge.begin()->x == -90, "left and top are inclusive at negative origins");
}

void TestFeedback() {
	using Magpie::ScalingFeedback;
	using Magpie::ScalingError;
	const HWND source = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE,
		nullptr, GetModuleHandleW(nullptr), nullptr);
	Check(source != nullptr, "private message-only test window");
	static std::atomic<uint64_t> lastNotice{0};
	static std::atomic<uint32_t> wakeups{0};
	lastNotice = wakeups = 0;
	const auto notify = [](uint64_t ticket) noexcept { lastNotice = ticket; ++wakeups; };
	const auto process = GetCurrentProcessId(), thread = GetCurrentThreadId();
	const uint64_t ticket = (uint64_t(1) << 42) + 123;
	ScalingFeedback feedback(ticket, source, process, thread, notify);
	Check(feedback.MatchesSource(source) && !feedback.MatchesSource(nullptr), "bind to the source instance");
	Check(!ScalingFeedback(ticket, source, process + 1, thread, notify).MatchesSource(source) &&
		!ScalingFeedback(ticket, source, process, thread + 1, notify).MatchesSource(source), "reject wrong PID or thread");

	const auto error = static_cast<ScalingError>(7);
	std::atomic<bool> complete = false;
	std::thread worker([&] {
		feedback.Bind(source);
		feedback.Presented(source);
		Check(!feedback.Read().presented, "a hidden output cannot start playback");
		feedback.DetachedReady();
		feedback.DetachedReady();
		feedback.Bind(nullptr);
		feedback.Bind(source);
		feedback.Failed(error);
		feedback.Failed(static_cast<ScalingError>(8));
		feedback.Finished();
		complete.store(true, std::memory_order_release);
	});
	while (!complete.load(std::memory_order_acquire)) {
		const auto view = feedback.Read();
		Check(!view.finished || (!view.output && view.presented && view.failure == error), "coherent final observation");
		std::this_thread::yield();
	}
	worker.join();
	const auto result = feedback.Read();
	Check(result.finished && result.presented && !result.output && result.failure == error, "preserve first failure");
	Check(lastNotice == ticket && wakeups == 3, "one full-width notification per lifecycle edge");
	ScalingFeedback next(ticket + 1, source, process, thread, notify);
	next.Cancel();
	next.DetachedReady();
	Check(!next.Read().presented, "a cancelled worker cannot present");
	next.Failed(error);
	next.Finished();
	Check(next.Cancelled() && lastNotice == ticket && wakeups == 3, "retired queue item cannot wake the next owner");
	ScalingFeedback failed(ticket + 2, source, process, thread, notify);
	failed.Failed(error);
	failed.DetachedReady();
	failed.Finished();
	failed.Finished();
	failed.Bind(source);
	Check(!failed.Read().presented && !failed.Read().output && wakeups == 5, "fault and finish are terminal");
	DestroyWindow(source);
	Check(!feedback.MatchesSource(source), "closed source cannot start a queued run");
}

void TestPlayback() {
	using Action = Vn::PlaybackSession::Action;
	using Phase = Vn::Detail::PlaybackPhase;
	constexpr uint64_t highTicket = (1ull << 55) + 37;
	auto invalid = Vn::Detail::ib_run_transition(highTicket, UINT32_MAX, highTicket, 1, 0);
	Check(invalid.generation == highTicket && invalid.phase == Phase::Idle && invalid.action == Action::Fail,
		"unknown controller phase cannot launch a worker");
	auto malformed = Vn::Detail::ib_run_transition(highTicket, uint32_t(Phase::Starting), highTicket, 2, UINT32_MAX);
	Check(malformed.generation == highTicket && malformed.phase == Phase::Starting && malformed.action == Action::Ignore,
		"unrecognized flags cannot present a frame");
	Vn::PlaybackSession run;
	Check(!run.Active() && !run.Presented(0), "idle run cannot present");
	Check(run.Begin(true), "start automatic high-performance attempt");
	const auto first = run.Ticket();
	Check(run.Failed(first, true, true) == Action::RetryOnDisplay, "prefer display to capture retry");
	const auto display = run.Ticket();
	Check(!run.Presented(first) && run.Starting() && run.Matches(display), "stale first frame cannot activate retry");
	Check(run.Failed(display, true, true) == Action::RetryWithGdi, "capture retry is last");
	Check(run.Failed(display, false, true) == Action::Ignore && run.Starting(), "late error cannot fail fallback");
	Check(run.Failed(run.Ticket(), true, true) == Action::Fail && !run.Active(), "never loop over fallbacks");
	Check(run.Begin(false), "new start after failure");
	const auto next = run.Ticket();
	Check(next > display && run.Presented(next) && run.Playing(), "presentation belongs to current attempt");
	Check(!run.Presented(next) && run.Playing(), "one activation per run");
	Check(run.Failed(next, true, true) == Action::Fail, "runtime error cannot restart a playing session");
	Check(run.Begin(true), "new source");
	const auto cancel = run.Ticket();
	run.Stop();
	Check(run.Begin(false) && !run.Presented(cancel) && run.Starting(), "late ready after stop and restart");
	Check(run.Failed(cancel, true, true) == Action::Ignore, "old error cannot retry newer run");
	run.Stop();
	Check(!run.Active() && !run.Matches(run.Ticket()), "retired generation cannot accept messages");
}

struct CursorAdapter {
	bool ready = true, hidden = false, published = false, permit = true;
	unsigned hides = 0, shows = 0;
	bool Hide() noexcept {
		Check(!hidden && !permit, "only one hide operation, no competing refresh");
		if (!ready) return false;
		hidden = true;
		++hides;
		return true;
	}
	void Show() noexcept {
		Check(hidden, "a show must match a successful hide");
		hidden = false;
		++shows;
	}
	void PublishLocal(bool mask) noexcept { published = mask; }
	void CancelRefresh() noexcept { permit = false; }
	void Trace(uint32_t) noexcept {}
};

void TestCursorWatch() {
	const CursorAnchor origin{{-45, 73}, {2, 4, 9}};
	const auto hit = reinterpret_cast<HWND>(UINT_PTR(17));
	CursorWatch watch;
	Check(!watch, "no passive read without a settled target");
	watch.Observe(origin, hit, 1000);
	Check(!watch.Poll(origin.stamp, origin.point, 1001) &&
		watch.Poll(origin.stamp, origin.point, 1016) == hit && !watch.Poll(origin.stamp, origin.point, 1016),
		"no repeated shape read in the same frame");
	Check(watch.Poll(origin.stamp, origin.point, 1560) == hit, "can see a late system cursor");
	for (const auto other : {CursorStamp{3, 4, 9}, CursorStamp{2, 5, 9}, CursorStamp{2, 4, 10}}) {
		watch.Observe(origin, hit, 1000);
		Check(!watch.Poll(other, origin.point, 1001) && !watch.Poll(origin.stamp, origin.point, 1100),
			"any revision change ends the old observation even between polls");
	}
	watch.Observe(origin, hit, 1000);
	Check(!watch.Poll(origin.stamp, POINT{-46, 73}, 1050) && !watch, "another pixel ends observation");
	watch.Observe(origin, hit, 1000);
	watch.Reset();
	Check(!watch.Poll(origin.stamp, origin.point, 1100), "detaching ends observation");

	watch.Observe(origin, hit, 1200);
	Check(!watch.Moving(1202) && !watch, "a move invalidates the stationary point immediately");
	Check(!watch.Poll(origin.stamp, origin.point, 1216), "a moving sample grants no stationary access");
	Check(watch.Moving(1216) && !watch.Moving(1217) && watch.Moving(1232),
		"a continuous sweep can observe changing shapes without a pause or a new timer");
	watch.Reset();
	Check(watch.Moving(1233), "a fresh session does not inherit the motion delay");
}

void TestGameCursor() {
	const auto arrow = LoadCursorW(nullptr, IDC_ARROW);
	const auto cross = LoadCursorW(nullptr, IDC_CROSS);
	const auto blank = LoadCursorW(nullptr, IDC_WAIT);
	Check(arrow && cross && blank, "available system shapes");
	GameCursor icon;
	Check(!icon.Known() && !icon.Hidden() && icon.OrArrow() == arrow && icon.Or(cross) == cross,
		"unknown cursor inherits the requested default");
	Check(icon.Update(cross) && icon.Matches(cross) && icon.Image() && icon.Image() != cross,
		"owns an independent cursor copy");
	const auto original = icon.Image();
	Check(!icon.Update(cross) && icon.Image() == original, "stationary shape needs no copy");
	icon.Forget();
	Check(!icon.Matches(cross) && icon.Image() == original && icon.OrArrow() == arrow,
		"ending a gesture retains the last image until replacement");
	Check(icon.Update(nullptr) && icon.Hidden() && !icon.OrArrow() && !icon.Or(arrow),
		"null selection overrides the arrow fallback");
	Check(icon.Update(cross) && !icon.Hidden(), "can switch back from the hidden cursor");

	const GameCursorReading local{false, false, true, blank};
	const GameCursorReading touch{true, false, false, blank};
	const GameCursorReading sample{true, true, false, blank};
	CURSORINFO c{sizeof(c), CURSOR_SHOWING, cross};
	Check(local.Resolve(c) == cross && touch.Resolve(c) == cross, "use visible game image");
	c.hCursor = blank;
	for (DWORD flags : { DWORD(0), DWORD(CURSOR_SHOWING), DWORD(CURSOR_SUPPRESSED) }) {
		c.flags = flags;
		Check(!local.Resolve(c) && !touch.Resolve(c) && !sample.Resolve(c),
			"our blank remains distinct from an intentional game hide across a handoff");
	}
	c.flags = CURSOR_SUPPRESSED;
	c.hCursor = cross;
	Check(!local.Resolve(c) && touch.Resolve(c) == cross && sample.Resolve(c) == cross,
		"touch contact can carry a suppressed image");
	c.flags = 0;
	Check(!local.Resolve(c) && touch.Resolve(c) == cross && sample.Resolve(c) == nullptr,
		"desktop masking withholds evidence");
	c.hCursor = nullptr;
	Check(local.Resolve(c) == nullptr && !touch.Resolve(c) && sample.Resolve(c) == nullptr,
		"explicit null differs from a missing contact image");

	const auto game = reinterpret_cast<HWND>(UINT_PTR(17));
	const auto child = reinterpret_cast<HWND>(UINT_PTR(19));
	auto accept = [&](HCURSOR next, ULONGLONG tick) {
		return icon.Accept(next, arrow, game, true, tick);
	};
	Check(accept(nullptr, 90), "a local mouse alone can always hide");
	icon.ResumeMouse(100);
	Check(icon.Observing() && !accept(nullptr, 100) && !accept(nullptr, 144) &&
		icon.Matches(cross), "a temporary null keeps only the confirmed game image");
	Check(accept(nullptr, 145) && !icon.Observing() && icon.Update(nullptr),
		"repeated reads cannot postpone a persistent hide");
	icon.ResumeMouse(200);
	Check(!icon.Observing() && !accept(nullptr, 201) && icon.Hidden(),
		"never manufacture a pointer for a hidden game");
	Check(accept(cross, 202) && icon.Update(cross), "game may switch its pointer back on");
	icon.ResumeMouse(300);
	Check(!accept(cross, 301) && accept(nullptr, 302),
		"even the same image validates subsequent hides immediately");
	icon.ResumeMouse(400);
	Check(!accept(arrow, 401) && !accept(cross, 410) && !icon.Observing() && icon.Matches(cross),
		"a brief default arrow cannot replace an existing custom cursor");
	Check(!accept(arrow, 430) && !icon.Accept(arrow, arrow, child, true, 450) &&
		!accept(arrow, 470) && accept(arrow, 490) && icon.Update(arrow),
		"a real default arrow is accepted across reads from the same game window only");
	Check(accept(cross, 510) && icon.Update(cross), "custom shapes do not wait");
	Check(!accept(arrow, 520) && icon.Accept(arrow, arrow, game, false, 521) && !icon.Observing(),
		"non-projected pointers never wait for the game");
	icon.ResumeMouse(530);
	icon.Forget();
	icon.ResumeMouse(531);
	Check(!icon.Observing() && !icon.Known() && accept(arrow, 532),
		"first shape of a new session does not require confirmation");
}

void TestCursorMask() {
	CursorAdapter os;
	{
		CursorMask mask(os);
		os.ready = false;
		mask.ClaimRemote();
		Check(!mask.Remote() && !mask.ClaimLocal(40) && !os.hidden, "failed hide leaves the desktop visible");
		os.ready = true;
		mask.ClaimRemote();
		Check(mask.Remote() && !mask.ClaimLocal(35) && !os.published, "an unverified takeover cannot claim a remote cursor");
		Check(mask.RequestRestore(true, 90) && !mask.RequestRestore(true, 97), "first raw report owns the deadline");
		mask.FinishRemote(10000, 97, true);
		Check(mask.Remote() && mask.LimitWait(10000, 70) == 2, "raw-first report leaves time for the hook");
		mask.FinishRemote(10000, 98, true);
		Check(!os.hidden && !mask.MayRouteLocal() && mask.LimitWait(10001, 70) == 19, "bounded remote return");
		Check(!mask.TakeRefresh(10019) && mask.AdoptLocal(10100), "validated endpoints cancel a late refresh");
		Check(!mask.TakeRefresh(10020) && mask.LocalExpired(10100) && !mask.LocalExpired(10099), "local lease on view clock");
		mask.ClaimRemote();
		Check(mask.RequestRestore(true, 101) && mask.RequestRestore(false, 102), "hook ends raw wait");
		Check(mask.AdoptLocal(10400) && os.hides == 2 && os.shows == 1, "no intermediate show during ownership transfer");
		mask.FinishLocal(10401, true);
		Check(mask.MayRouteLocal() && !mask.TakeRefresh(10420) && mask.TakeRefresh(10421) &&
			!mask.TakeRefresh(10422), "desktop refresh is single use");
		os.permit = true;
		mask.ClaimRemote();
		Check(mask.RequestRestore(true, 310), "raw input before focus switch");
		mask.FinishRemote(10500, 310, false);
		Check(!os.hidden && !mask.Remote(), "focus loss skips the grace interval");
		mask.ClaimRemote();
	}
	Check(!os.hidden && !os.published && os.hides == os.shows, "destruction always restores the image");

	// Short sessions with arbitrary ownership changes, failed acquisition,
	// focus loss, refresh and shutdown must never show twice or leak a mask.
	for (unsigned code = 0; code < 100000; ++code) {
		CursorAdapter adapter;
		{
			CursorMask mask(adapter);
			unsigned remaining = code;
			for (unsigned n = 1; n <= 5; ++n, remaining /= 10) {
				const uint64_t now = n * 11;
				switch (remaining % 10) {
				case 0: mask.ClaimRemote(); break;
				case 1: mask.ClaimLocal(now + 18); break;
				case 2: mask.AdoptLocal(now + 18); break;
				case 3: mask.RequestRestore(true, now); break;
				case 4: mask.RequestRestore(false, now); break;
				case 5: mask.FinishRemote(now, now, true); break;
				case 6: mask.FinishLocal(now, true); break;
				case 7: if (mask.TakeRefresh(now)) adapter.permit = true; break;
				case 8: mask.Close(); break;
				case 9: adapter.ready = !adapter.ready; break;
				}
				Check((mask.Local() || mask.Remote()) == adapter.hidden &&
					mask.Local() == adapter.published && !(mask.Local() && mask.Remote()) &&
					mask.LimitWait(now, 23) <= 23, "cursor ownership and published visibility agree");
			}
		}
		Check(!adapter.hidden && !adapter.published && !adapter.permit &&
			adapter.hides == adapter.shows, "cursor resource released once");
	}
}

void TestRelativeHint() {
	const auto linear = []() noexcept { return true; };
	const auto enhanced = []() noexcept { return false; };
	const POINT counts{-4,2};
	const auto identity = RelativeHint(counts, 96, linear);
	const auto unknown = RelativeHint(counts, 0, linear);
	const auto custom = RelativeHint(counts, 192, enhanced);
	Check(identity.x == -4 && identity.y == 2 && unknown.x == -4 && custom.x == -4 && custom.y == 2,
		"leave baseline, unknown and accelerated devices unchanged");
	const auto fractional = RelativeHint({-2,2}, 120, linear);
	const auto limit = RelativeHint({LONG_MIN,LONG_MAX}, 192, linear);
	Check(fractional.x == -3 && fractional.y == 3 && limit.x == LONG_MIN && limit.y == LONG_MAX,
		"symmetric pixel hints without signed overflow");

	// A delayed raw packet from the previous leg of a fast turn should
	// not override the newer 16,-6 hook displacement at 200 percent.
	const Sample third{{459,357},{443,363}};
	const auto hint = RelativeHint(counts, 192, linear);
	Check(hint.x == -8 && hint.y == 4, "compare linear reports in physical pixels");
	PointerStream stream;
	const Stamp stamp{110,100,{7,5,3}};
	stream.Motion(stamp, third);
	const auto turn = stream.Raw(stamp, hint, false, {});
	Check(turn.movement == Movement::Relative && turn.position.x == 16 && turn.position.y == -6,
		"preserve a scaled reversal on an adjacent raw packet");
	Sample crossing{{435,367},{441,357}};
	crossing.SetConcurrentOrigin({443,363}, true);
	const auto corrected = crossing.RelativeDelta(hint);
	Check(corrected.x == -8 && corrected.y == 4, "validate a scaled alternate origin on both axes");
}

void TestAbi() {
	Check(Detail::ib_takeover_progress(0, false) == ReleaseWait::LetQueueRun &&
		Detail::ib_takeover_progress(4, false) == ReleaseWait::Current &&
		Detail::ib_takeover_progress(31, true) == ReleaseWait::LetQueueRun &&
		Detail::ib_takeover_progress(32, true) == ReleaseWait::Skip, "drag release has one bounded deadline");
	PointerStream stream;
	const Stamp stamp{110, 100, {7, 5, 3}};
	const Edge up{WM_LBUTTONUP, 0, {125, 125}};
	Sample motion{{128, 125}, {977, 570}};
	motion.SetOrigin<2>({125, 125});
	Check(motion.RelativeDelta().x == 3 && motion.RelativeDelta({1, 0}).x == 3, "projection warp");
	stream.Motion(stamp, motion);
	Check(stream.Button(stamp, up, ButtonOrder::HeldUp).route == Route::Consumed, "hook before raw");
	const auto commands = stream.Raw(stamp, {1, 0}, false, up);
	Check(commands.movement == Movement::Relative && commands.position.x == 3 &&
		commands.before.y == 570 && commands.time == 100 && !commands.deadline &&
		commands.priorEdge.message == up.message && commands.priorEdge.physical.y == 125, "motion then release");
	stream.Raw(stamp, {}, false, up);
	stream.Motion(stamp, motion);
	Check(stream.Button(stamp, up, ButtonOrder::HeldUp).route == Route::ReleaseFirst, "raw before hook");
	Check(stream.Advance({130, 120, stamp.epoch}).position.x == 3, "release then motion");
	stream.Motion(stamp, motion);
	Check(stream.Advance({150, 125, {8, 5, 3}}).movement == Movement::None, "invalidate pending motion");
	stream.Reset();
	Check(!stream.Deadline(), "no residual deadline");
	const Edge down{WM_LBUTTONDOWN, 0, {128, 125}};
	Check(stream.Motion(stamp, motion).deadline == 118, "motion keeps original budget");
	Check(stream.Button(stamp, down, ButtonOrder::Press).route == Route::Consumed, "press waits for motion");
	const auto click = stream.Raw(stamp, {128, 125}, true, {});
	Check(click.movement == Movement::Absolute && click.position.x == 128 &&
		click.priorEdge.message == down.message && !stream.Deadline(), "tablet packet before pending press");
	Check(stream.Button(stamp, up, ButtonOrder::HeldUp).route == Route::Continue, "press committed only once");
	stream.Motion(stamp, motion);
	stream.Button(stamp, down, ButtonOrder::Press);
	const auto prior = stream.Motion(stamp, motion);
	Check(prior.movement == Movement::Relative && prior.position.x == 3 &&
		prior.priorEdge.message == down.message && stream.Deadline() == 118, "motion cannot overtake press");
}

void TestLayout() {
	const Magpie::VnProjection view{{-2100, 100, -1100, 800}, {501, 222, 1001, 572}, nullptr};
	const auto end = view.ToGame({-1101, 799});
	Check(end && end->x == 1000 && end->y == 571, "last physical pixel");
	Check(!view.ToGame({-1100, 720}) && !view.ToGame({-2000, 99}), "bars and exclusive edge");
	const auto drag = view.ToGame({-3000, 1400}, true);
	Check(drag && drag->x == 501 && drag->y == 571, "captured drag outside picture");
	Check(!view.Aligned() && view.Matches(view) && !view.Matches({view.source, view.picture, nullptr}), "layout identity");
	Check(!view.Matches({view.picture, view.source, HWND_MESSAGE}), "changed child");
	Check(Magpie::VnProjection{view.source, view.source, nullptr}.Aligned(), "aligned native input");
}

void TestBacklog() {
	ReportChannel channel;
	const auto initial = channel.ReadTicket();
	Check(!channel.IsSettled(0) && channel.IsSettled(initial), "direct press requires a published view");
	for (int i = 1; i <= 100000; ++i)
		Check(channel.Push(Event(WM_MOUSEMOVE, i), false, true), "hover backlog");
	Check(channel.Waiting() == 2, "retain entry and newest hover");
	Check(!channel.IsSettled(initial), "motion invalidates a direct press ticket");
	Check(channel.Push(Event(WM_LBUTTONDOWN, 100000), false, false), "press admitted");
	Check(channel.Push(Event(WM_LBUTTONUP, 100000), true, false), "release admitted");
	Report event{};
	Check(channel.Read(event) && event.position.x == 1, "entry was preserved");
	Check(channel.Read(event) && event.position.x == 100000, "latest hover");
	Check(channel.Read(event) && event.message == WM_LBUTTONDOWN, "press after motion");
	Check(channel.Read(event) && event.message == WM_LBUTTONUP && !channel.Read(event), "exactly one release");
	Check(!channel.IsSettled(initial) && channel.IsSettled(channel.ReadTicket()),
		"an empty channel cannot validate a stale hover");

	for (unsigned i = 0; i < ReportChannel::Capacity - ReportChannel::ReleaseSlots; ++i)
		Check(channel.Push(Event(WM_MOUSEWHEEL, 5), false, false), "ordered wheel");
	Check(!channel.Push(Event(WM_MOUSEMOVE, 6), false, true), "motion cannot consume release reserve");
	for (unsigned i = 0; i < ReportChannel::ReleaseSlots; ++i)
		Check(channel.Push(Event(WM_LBUTTONUP, 5), true, false), "reserve for all mouse buttons");
	Check(!channel.Push(Event(WM_LBUTTONUP, 6), true, false), "explicit full case");

	ReportInbox inbox;
	auto hover = Event(WM_MOUSEMOVE, 1);
	Check(inbox.Push(hover, false), "first hover");
	hover.localMouse = false;
	Check(inbox.Push(hover, false), "remote hover");
	++hover.unroutedHardwareSequence;
	Check(inbox.Push(hover, false) && inbox.front().localMouse, "ownership boundary");
	inbox.pop_front();
	Check(!inbox.front().localMouse && inbox.front().unroutedHardwareSequence == 1, "remote boundary");
	inbox.pop_front();
	Check(inbox.front().unroutedHardwareSequence == 2, "physical boundary");
	inbox.clear();
	for (unsigned i = 0; i < ReportChannel::Capacity; ++i)
		Check(inbox.Push(Event(i == 7 ? WM_MOUSEMOVE : WM_MOUSEWHEEL, LONG(i)), false), "fill inbox");
	Check(inbox.Push(Event(WM_LBUTTONUP, 64), false), "evict motion before an edge");
	Check(!inbox.Push(Event(WM_LBUTTONDOWN, 65), false), "never silently erase previous button or wheel");
	for (int i = 0; i <= 64; ++i) {
		if (i == 7) continue;
		Check(inbox.front().position.x == i, "inbox order");
		inbox.pop_front();
	}
	Check(inbox.empty(), "inbox drained");
}

// Losing a move must not turn a drag that returned to its starting
// pixel into a buffered tap. Exercise both sides of the handoff.
void TestBacklogTapBoundary() {
	constexpr auto limit = ReportChannel::Capacity - ReportChannel::ReleaseSlots;
	enum class Path { Tap, ProducerRejectsMotion, ConsumerEvictsMotion };
	for (const auto path : { Path::Tap, Path::ProducerRejectsMotion, Path::ConsumerEvictsMotion }) {
		ReportChannel channel;
		ReportInbox inbox;
		const auto send = [&](UINT msg) {
			return channel.Push(Event(msg, msg == WM_MOUSEMOVE ? 101 : 100), msg == WM_LBUTTONUP, false);
		};
		const auto drain = [&] {
			Report e;
			while (channel.Read(e)) Check(inbox.Push(e, false), "transfer burst");
		};
		if (path == Path::ProducerRejectsMotion) {
			// Press takes the last ordinary slot, the up takes a reserved one.
			for (unsigned i = 1; i < limit; ++i) Check(send(WM_MOUSEWHEEL), "prime channel");
		}
		Check(send(WM_LBUTTONDOWN), "admit drag");
		if (path != Path::Tap)
			Check(send(WM_MOUSEMOVE) == (path == Path::ConsumerEvictsMotion), "producer saturation");
		Check(send(WM_LBUTTONUP), "admit release");
		drain();
		if (path == Path::ProducerRejectsMotion) {
			for (unsigned i = 1; i < limit; ++i) inbox.pop_front();
		} else if (path == Path::ConsumerEvictsMotion) {
			// The consumer keeps the edges but evicts the intervening move.
			for (unsigned i = 2; i < ReportChannel::Capacity; ++i) {
				Check(send(WM_MOUSEWHEEL), "saturate inbox");
				drain();
			}
		}
		Check(inbox.front().message == WM_LBUTTONDOWN, "oldest pending press");
		const auto release = inbox.FrontTiming(true).pairedRelease;
		if (path == Path::Tap) Check(release == inbox.front().ordinal + 1u, "pair the exact release");
		else Check(!release, path == Path::ProducerRejectsMotion ?
			"rejected movement breaks tap" : "evicted movement breaks tap");
		inbox.pop_front();
		Check(inbox.front().message == WM_LBUTTONUP, "preserve button order");
	}
}

void TestReentrantReports() {
	ReportInbox inbox, other;
	const auto move = Event(WM_MOUSEMOVE, 11);
	const auto down = Event(WM_LBUTTONDOWN, 11);
	auto up = down;
	up.message = WM_LBUTTONUP;
	up.enqueuedAt += 22;
	up.ordinal = down.ordinal + 1;
	Check(!inbox.Peek() && inbox.Push(move, false) && other.Push(move, false), "capture pending report");
	const auto first = inbox.Peek();
	Check(first && !other.Consume(*first), "a ticket belongs to its session");
	inbox.clear();
	Check(!inbox.Consume(*first) && inbox.empty(), "cancel during a sent window message");
	Check(inbox.Push(move, false) && !inbox.Consume(*first), "a requeued identical report is new work");
	const auto stale = inbox.Peek();
	Check(stale && inbox.Push(move, false) && !inbox.Consume(*stale), "coalescing invalidates the old motion");
	const auto entered = inbox.Peek();
	Check(entered && inbox.Push(move, true) && inbox.Consume(*entered) && !inbox.Consume(*entered),
		"keep a pending entry while a second move arrives");
	const auto crowded = inbox.Peek();
	for (unsigned i = 1; i < ReportChannel::Capacity; ++i)
		Check(inbox.Push(down, false), "fill behind a pending hover");
	Check(crowded && inbox.Push(up, false) && !inbox.Consume(*crowded) &&
		inbox.front().message == WM_LBUTTONDOWN, "eviction must not steal the following edge");
	inbox.clear();
	Check(inbox.Push(down, false), "queue a delayed press");
	const auto tap = inbox.Peek();
	Check(tap && !inbox.Consume(*tap, up.ordinal) && inbox.Push(up, false) &&
		!inbox.Consume(*tap, up.ordinal + 1) && inbox.Consume(*tap, up.ordinal) && inbox.empty(),
		"only a complete matching pair can be withdrawn together");
}

void TestInterruptedEdges() {
	WithheldPresses pending;
	for (const auto& button : TrackableButtons) {
		Check(!pending.Take(button, button.up, 110), "a normal desktop up has no owner");
		pending.Remember(button, 290);
	}
	for (const auto& button : TrackableButtons) {
		Check(pending.Take(button, button.up, 290) && !pending.Take(button, button.up, 290),
			"consume a matching interrupted up once, including separate X buttons");
		pending.Remember(button, 290);
		Check(!pending.Take(button, button.down, 150) && !pending.Take(button, button.up, 160),
			"a subsequent down retires the earlier projection");
		pending.Remember(button, 290);
		Check(!pending.Take(button, button.up, 291), "an old press cannot swallow a later release");
	}
}

void TestNativeTapMotion() {
	ReportInbox queue;
	auto move = Event(WM_MOUSEMOVE, 91);
	auto down = Event(WM_LBUTTONDOWN, 91);
	auto up = Event(WM_LBUTTONUP, 91);
	move.ordinal = UINT32_MAX;
	up.ordinal = 1;
	up.enqueuedAt += 11;
	Check(!queue.FoldNativeTapMotion(101), "empty motion prefix");
	Check(queue.Push(move, false) && queue.Push(down, false) && !queue.FoldNativeTapMotion(101),
		"no prefix reduction on an open drag");
	const auto old = queue.Peek();
	Check(old && queue.Push(up, false) && queue.FoldNativeTapMotion(111) &&
		!queue.Consume(*old) && queue.front().message == WM_LBUTTONDOWN &&
		queue.FrontTiming(true).pairedRelease == up.ordinal && !queue.FoldNativeTapMotion(111),
		"fold a same-point move once across ordinal wrap, keeping both button edges");
	const auto press = queue.Peek();
	Check(press && queue.Consume(*press) && queue.front().message == WM_LBUTTONUP,
		"the matching release remains queued");
	const auto retain = [&](Report a, Report b, Report c, ULONGLONG now = 111) {
		queue.clear();
		Check(queue.Push(a, false) && queue.Push(b, false) && queue.Push(c, false),
			"set up distinct movement");
		const auto before = queue.Peek();
		Check(before && !queue.FoldNativeTapMotion(now) && queue.Current(*before),
			"independent movement keeps its original ticket");
	};
	auto other = move;
	++other.layout; retain(other, down, up);
	other = move; ++other.physicalSequence; retain(other, down, up);
	other = move; ++other.unroutedHardwareSequence; retain(other, down, up);
	other = move; other.originalButton = true; retain(other, down, up);
	other = move; other.localMouse = false; retain(other, down, up);
	other = move; ++other.position.y; retain(other, down, up);
	other = move; --other.ordinal; retain(other, down, up);
	other = move; ++other.enqueuedAt; retain(other, down, up);
	other = move; other.message = WM_MOUSEWHEEL; retain(other, down, up);
	other = up; ++other.position.x; retain(move, down, other);
	other = up; other.message = WM_RBUTTONUP; retain(move, down, other);
	other = down; other.originalButton = true; retain(move, other, up);
	retain(move, down, up, 91 + Magpie::VnPointerRelay::LocalTapBudget - Magpie::VnPointerRelay::LocalAckGrace + 1);
}

void TestBurstTail() {
	ReportInbox queue;
	const auto tap = [&](LONG start, uint32_t id) {
		auto down = Event(WM_LBUTTONDOWN, start);
		auto up = down;
		up.message = WM_LBUTTONUP;
		down.ordinal = id;
		up.ordinal = id + 1;
		++up.enqueuedAt;
		Check(queue.Push(down, false) && queue.Push(up, false), "append known tap");
	};
	for (int i = 0; i < 8; ++i) {
		Check(queue.Push(Event(WM_MOUSEMOVE, 300 + i * 25), false), "leading move");
		tap(301 + i * 25, 3 * i + 1);
	}
	Check(queue.DrainPressure(500) == 8, "observe complete burst");
	for (int i = 0; i < 21; ++i) queue.pop_front();
	Check(queue.QueuedTaps() == 1 && queue.DrainPressure(650) == 1, "young tail keeps normal wait");
	Check(queue.DrainPressure(700) == 8, "old tail still belongs to the observed burst");
	tap(501, 90);
	Check(queue.DrainPressure(710) == 8, "new taps do not move a larger cohort boundary");
	queue.pop_front();
	queue.pop_front();
	Check(queue.DrainPressure(710) == 0, "an up alone cannot shorten a wait");
	queue.pop_front();
	Check(queue.DrainPressure(710) == 1, "no pressure beyond the observed release");
	queue.clear();
	Check(queue.DrainPressure(710) == 0, "flush pressure on clear");

	// Eviction of the oldest motion under pressure shifts the final up
	// one slot closer. A late click behind this group must not inherit it.
	const uint32_t pairs = ReportChannel::Capacity / 2 - 1;
	Check(queue.Push(Event(WM_MOUSEMOVE, 400), false), "one discardable motion");
	for (uint32_t i = 0; i < pairs; ++i) tap(410, i * 2);
	Check(queue.DrainPressure(500) == pairs, "oldest motion precedes a burst");
	tap(501, 99);
	for (uint32_t i = 0; i < 2 * pairs; ++i) queue.pop_front();
	Check(queue.QueuedTaps() == 1 && queue.DrainPressure(710) == 1, "eviction preserves release boundary");
}

void TestReleaseProgress() {
	RelaySession pointer;
	ReportInbox queue;
	Check(queue.QueuedTaps() == 0 && queue.Push(Event(WM_MOUSEMOVE, 300), false) &&
		queue.QueuedTaps() == 0, "an old move does not put pressure on a release");
	for (uint32_t i = 0; i < 6; ++i) {
		auto down = Event(WM_LBUTTONDOWN, 320 + i * 30);
		down.ordinal = i * 3 + 1;
		auto up = down;
		up.message = WM_LBUTTONUP;
		++up.ordinal;
		up.enqueuedAt += 10;
		Check(queue.Push(down, false) && queue.QueuedTaps() == i &&
			queue.Push(up, false) && queue.Push(Event(WM_MOUSEMOVE, 340 + i * 30), false) &&
			queue.QueuedTaps() == i + 1, "only completed adjacent taps count toward a backlog");
	}
	queue.clear();
	for (uint32_t i = 0; i + 1 < ReportChannel::Capacity; ++i) {
		Check(queue.Push(Event(WM_MOUSEMOVE, i), false), "advance the ring");
		queue.pop_front();
	}
	const auto start = Event(WM_LBUTTONDOWN, 300);
	auto finish = start;
	finish.message = WM_LBUTTONUP;
	++finish.ordinal;
	for (uint32_t i = 1; i <= ReportChannel::Capacity / 2; ++i) {
		Check(queue.Push(start, false) && queue.Push(finish, false) && queue.QueuedTaps() == i,
			"count complete pairs even across a ring wrap");
	}
	for (int scenario = 0; scenario < 5; ++scenario) {
		queue.clear();
		const auto down = Event(WM_LBUTTONDOWN, 320);
		auto up = down;
		up.message = WM_LBUTTONUP;
		++up.ordinal;
		switch (scenario) {
		case 0: ++up.ordinal; break;
		case 1: ++up.position.x; break;
		case 2: up.originalButton = true; break;
		case 3: up.enqueuedAt += Magpie::VnPointerRelay::LocalMaxPressAge + 1; break;
		case 4: ++up.layout; break;
		}
		const auto tail = Event(WM_LBUTTONDOWN, 620);
		auto end = tail;
		end.message = WM_LBUTTONUP;
		++end.ordinal;
		Check(queue.Push(down, false) && queue.Push(up, false) && queue.Push(tail, false) &&
			queue.Push(end, false) && queue.QueuedTaps() == 0, "a tap cannot cross a broken gesture");
	}
	for (int scenario = 0; scenario < 6; ++scenario) {
		queue.clear();
		auto next = Event(WM_LBUTTONDOWN, 420);
		switch (scenario) {
		case 0: next.message = WM_LBUTTONUP; break;
		case 1: next.message = WM_MOUSEWHEEL; break;
		case 2: next.originalButton = true; break;
		case 3: next.localMouse = false; break;
		case 4: ++next.layout; break;
		case 5: ++next.unroutedHardwareSequence; break;
		}
		auto up = next;
		up.message = WM_LBUTTONUP;
		++up.ordinal;
		const auto tail = Event(WM_LBUTTONDOWN, 450);
		auto end = tail;
		end.message = WM_LBUTTONUP;
		++end.ordinal;
		Check(queue.Push(Event(WM_MOUSEMOVE, 410), false) && queue.Push(next, false) &&
			queue.Push(up, false) && queue.Push(tail, false) && queue.Push(end, false) && queue.QueuedTaps() == 0,
			"do not look past a different operation or owner");
	}
	for (const uint32_t depth : { 0u, 3u, 4u, 8u }) {
		RelaySession burst;
		Check(burst.Select(true, true) && burst.BeginPress(false) && burst.ConfirmPress() &&
			burst.BeginRelease(false) && burst.ConfirmRelease(false, 300), "prepare native release");
		const auto expected = depth < 4 ? ReleaseWait::Skip :
			depth < 8 ? ReleaseWait::Current : ReleaseWait::Previous;
		Check(burst.Progress(301, depth) == ReleaseWait::Skip && burst.Progress(302, depth) == expected,
			"the first poll requires a full burst");
		burst.Observe(false, 302, depth);
		Check(burst.Draining() == (depth < 4), "progress and observation use the same queue depth");
	}
	Check(pointer.Progress(0, 0) == ReleaseWait::Skip && pointer.Select(true, true) &&
		pointer.BeginPress(false) && pointer.ConfirmPress() &&
		pointer.BeginRelease(true) && pointer.ConfirmRelease(false, 300), "capture ended before up");
	Check(pointer.Progress(299, 0) == ReleaseWait::Skip && pointer.Progress(303, 0) == ReleaseWait::Skip &&
		pointer.Progress(304, 4) == ReleaseWait::Current && pointer.Progress(307, 4) == ReleaseWait::Current &&
		pointer.Progress(308, 4) == ReleaseWait::Previous && pointer.Progress(331, 3) == ReleaseWait::Current &&
		pointer.Progress(332, 0) == ReleaseWait::Skip, "bound native pump checks and avoid accumulating a backlog");
	Check(pointer.Progress(308, 8, 304) == ReleaseWait::LetQueueRun &&
		pointer.Progress(312, 8, 304) == ReleaseWait::Previous &&
		pointer.Progress(332, 8, 331) == ReleaseWait::Skip, "a late reply is bounded by the original deadline");
	pointer.Invalidate();
	Check(pointer.Progress(304, 0) == ReleaseWait::Skip, "invalidation clears a native pump request");
}

// Message-only windows exercise real asynchronous replies without touching
// the foreground, a physical device, or another process's queue.
void TestReleaseReplies() {
	using namespace std::chrono_literals;
	std::binary_semaphore step{0}, ready{0};
	HWND receiver{};
	std::thread target([&] {
		receiver = CreateWindowExW(0, L"STATIC", nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
		ready.release();
		for (int i = 0; i < 2; ++i) {
			Check(step.try_acquire_for(5s), "waiting for permission to process the next probe");
			MSG msg{};
			PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);
			ready.release();
		}
		Check(step.try_acquire_for(5s), "target shutdown");
		DestroyWindow(receiver);
	});
	Check(ready.try_acquire_for(5s) && receiver, "message-only target");
	const DWORD queue = GetWindowThreadProcessId(receiver, nullptr);
	Check(queue && queue != GetCurrentThreadId(), "probe uses an independent receiver");
	ReleaseProgress progress;
	Check(!progress.Pending(ReleaseWait::Current), "empty progress check");
	progress.Arm(receiver, GetCurrentThreadId());
	Check(!progress.Pending(ReleaseWait::Current), "do not synchronously send to the current queue");
	{
		ReleaseProgress prior;
		prior.Arm(receiver, queue);
		Check(!prior.Pending(ReleaseWait::Skip) && prior.Pending(ReleaseWait::Current),
			"failed to request first completion");
		Check(!prior.Pending(ReleaseWait::Previous), "an aged report may overlap one handler");
	}
	progress.Arm(receiver, queue);
	Check(progress.Pending(ReleaseWait::Previous) && !progress.TakeReply(), "preserve the limit across owner destruction");
	auto next = [&] {
		step.release();
		Check(ready.try_acquire_for(5s), "target did not pump a message");
	};
	auto reply = [&](ReleaseWait request) {
		const auto until = std::chrono::steady_clock::now() + 3s;
		for (;;) {
			MSG msg{};
			PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);
			if (progress.TakeReply()) {
				Check(!progress.TakeReply(), "a notification must only wake the sender once");
				if (request == ReleaseWait::Previous) {
					Check(progress.PreviousReply() != 0 && progress.Pending(ReleaseWait::LetQueueRun) &&
						!progress.TakeReply(), "a late reply gives the queue a turn without rearming the wakeup");
				}
				Check(!progress.Pending(request) && !progress.PreviousReply(),
					"a current turn cannot see its own reply as a previous completion");
				return;
			}
			Check(std::chrono::steady_clock::now() < until, "late or missing progress notification");
			std::this_thread::sleep_for(1ms);
		}
	};
	next();
	reply(ReleaseWait::Previous);
	Check(progress.Pending(ReleaseWait::Current), "the earlier reply cannot authorize a newer movement");
	next();
	reply(ReleaseWait::Current);
	step.release();
	target.join();
	progress.Arm(receiver, queue);
	Check(!progress.Pending(ReleaseWait::Current) && !progress.TakeReply(), "never wait for a destroyed target");
}

void TestTapDeadlines() {
	using Relay = Magpie::VnPointerRelay;
	auto down = Event(WM_LBUTTONDOWN, 1234);
	auto up = down;
	up.message = WM_LBUTTONUP;
	up.enqueuedAt += 22;
	up.ordinal = down.ordinal + 1;
	const auto ordinary = down.enqueuedAt + Relay::LocalMaxPressAge;
	const auto extended = down.enqueuedAt + Relay::LocalTapBudget;
	ReportInbox queue;
	// Put the two records on opposite sides of the ring boundary.
	for (unsigned i = 1; i < ReportChannel::Capacity; ++i) {
		Check(queue.Push(down, false), "prime tap ring");
		queue.pop_front();
	}
	Check(queue.Push(down, false) && queue.FrontTiming(true).deadline == ordinary, "open press retains its deadline");
	Check(queue.Push(up, false) && queue.FrontTiming(true).deadline == extended &&
		queue.FrontTiming(false).deadline == ordinary, "only a stable owner can drain a late completed tap");
	queue.pop_front();
	Check(queue.FrontTiming(true).deadline == up.enqueuedAt + Relay::LocalMaxPressAge, "release has no extra budget");

	auto deadline = [&](Report press, Report release) {
		queue.clear();
		Check(queue.Push(press, false) && queue.Push(release, false), "enqueue tap policy inputs");
		return queue.FrontTiming(true).deadline;
	};
	auto wrapped = down;
	wrapped.ordinal = UINT32_MAX;
	auto wrappedUp = up;
	wrappedUp.ordinal = 0;
	Check(deadline(wrapped, wrappedUp) == extended && deadline(wrapped, up) == ordinary,
		"ordinal rollover admits only consecutive edges");
	for (const auto& a : TrackableButtons) {
		for (const auto& b : TrackableButtons) {
			Report start = down, finish = up;
			start.message = a.down;
			start.data = MAKELONG(0, a.data);
			finish.message = b.up;
			finish.data = MAKELONG(0, b.data);
			Check(deadline(start, finish) == (&a == &b ? extended : ordinary), "pair only identical physical buttons");
		}
	}
	for (int k = 0; k < 10; ++k) {
		auto altered = up;
		switch (k) {
		case 0: ++altered.layout; break;
		case 1: ++altered.physicalSequence; break;
		case 2: ++altered.unroutedHardwareSequence; break;
		case 3: ++altered.position.x; break;
		case 4: ++altered.position.y; break;
		case 5: altered.localMouse = false; break;
		case 6: altered.originalButton = true; break;
		case 7: altered.message = WM_RBUTTONUP; break;
		case 8: altered.enqueuedAt = ordinary + 1; break;
		case 9: altered.enqueuedAt = down.enqueuedAt - 1; break;
		}
		Check(deadline(down, altered) == ordinary, "reject a broken local tap");
	}
	Relay::DeliveryRequest request{};
	request.pairedRelease = up.ordinal;
	request.layout = down.layout;
	request.physicalSequence = down.physicalSequence;
	request.unroutedHardwareSequence = down.unroutedHardwareSequence;
	request.message = down.message;
	request.visual = down.position;
	for (unsigned i = 0; i < 12; ++i) {
		auto altered = request;
		switch (i) {
		case 0: ++altered.layout; break;
		case 1: ++altered.physicalSequence; break;
		case 2: ++*altered.unroutedHardwareSequence; break;
		case 3: ++altered.visual.x; break;
		case 4: ++altered.visual.y; break;
		case 5: altered.pairedRelease.reset(); break;
		case 6: altered.message = WM_MOUSEMOVE; break;
		case 7: altered.message = WM_RBUTTONDOWN; break;
		case 8: altered.buttonData = XBUTTON1; break;
		case 9: altered.unroutedHardwareSequence.reset(); break;
		case 10: altered.message = WM_LBUTTONUP; break;
		case 11: ++*altered.pairedRelease; break;
		}
		queue.clear();
		Check(queue.Push(up, false) && queue.Push(down, false), "pending tap and next press");
		Check(!queue.WithdrawRelease(altered) && queue.front().message == up.message, "reject unrelated withdrawal");
		Check(queue.WithdrawRelease(request) && !queue.WithdrawRelease(request) && queue.front().message == down.message,
			"withdraw exactly the paired release");
	}
	queue.clear();
	request.pairedRelease = wrappedUp.ordinal;
	Check(queue.Push(wrappedUp, false) && queue.WithdrawRelease(request) && queue.empty(),
		"a real ordinal zero can be withdrawn");

	// Queueing a younger tap must neither refresh the older one nor
	// cause a failed delivery slot to discard the younger one.
	const auto cutoff = extended - Relay::LocalAckGrace;
	Check(deadline(down, up) == extended && !queue.DiscardExpiredTap(cutoff), "ack budget inclusive");
	auto later = down;
	later.enqueuedAt += 140;
	later.ordinal = up.ordinal + 1;
	auto laterUp = later;
	laterUp.message = WM_LBUTTONUP;
	laterUp.ordinal = later.ordinal + 1;
	Check(queue.Push(later, false) && queue.Push(laterUp, false) &&
		queue.DiscardExpiredTap(cutoff + 1) && !queue.empty() && queue.front().enqueuedAt == later.enqueuedAt &&
		!queue.DiscardExpiredTap(cutoff + 1) && queue.FrontTiming(true).pairedRelease, "expire only the older tap");
	Check(queue.DiscardExpiredTap(extended + 141) && queue.empty(), "no orphan release");
	auto movement = up;
	movement.message = WM_MOUSEMOVE;
	Check(deadline(down, movement) == ordinary && queue.Push(up, false) &&
		queue.FrontTiming(true).deadline == ordinary, "motion is a drag boundary");
	down.originalButton = true;
	Check(deadline(down, up) == ordinary, "direct down cannot become a replay");
	down.originalButton = false;
	down.localMouse = up.localMouse = false;
	Check(deadline(down, up) == down.enqueuedAt + Relay::MaxPressAge, "remote age unchanged");
	down.localMouse = up.localMouse = true;
	down.message = WM_XBUTTONDOWN;
	up.message = WM_XBUTTONUP;
	down.data = up.data = MAKELONG(0, XBUTTON1);
	Check(deadline(down, up) == extended, "matching X button");
	up.data = MAKELONG(0, XBUTTON2);
	Check(deadline(down, up) == ordinary, "distinct X buttons");
}

void TestRelayIntent() {
	using Kind = RelayIntent::Kind;
	for (const auto& active : TrackableButtons) {
		const DWORD held = MAKELONG(active.down, active.data);
		for (const auto& incoming : TrackableButtons) {
			for (bool original : {false, true}) {
				auto e = Event(incoming.down, 9);
				e.data = MAKELONG(0, incoming.data);
				e.originalButton = original;
				const auto first = RelayIntent::Classify(e, 0);
				Check(first.button == &incoming && first.StartsPress() && !first.EndsPress() &&
					first.CanCarryMotion() != original &&
					first.kind == (original ? Kind::OriginalPress : Kind::Press), "press has one owner");
				Check(RelayIntent::Classify(e, held).kind == (original ? Kind::Invalid : Kind::Ignore),
					"another press cannot replace the held button");

				e.message = incoming.up;
				Check(RelayIntent::Classify(e, 0).kind == Kind::Ignore, "an unpaired up does nothing");
				const auto last = RelayIntent::Classify(e, held);
				if (&incoming == &active) {
					Check(last.button == &active && last.EndsPress() && !last.StartsPress() &&
						last.CanCarryMotion() != original &&
						last.kind == (original ? Kind::OriginalRelease : Kind::Release), "ordered up has one owner");
				} else {
					Check(last.kind == Kind::Ignore && !last.CanCarryMotion() && !last.EndsPress(),
						"a different button cannot settle the gesture");
				}
			}
		}
		const auto move = RelayIntent::Classify(Event(WM_MOUSEMOVE, 2), held);
		Check(move.kind == Kind::Motion && move.CanCarryMotion() && !move.button, "motion in a drag");
		for (UINT wheel : {WM_MOUSEWHEEL, WM_MOUSEHWHEEL}) {
			const auto action = RelayIntent::Classify(Event(wheel, 3), held);
			Check(action.kind == Kind::Wheel && !action.CanCarryMotion() && !action.button, "independent wheel");
		}
	}
	for (UINT bad : {WM_XBUTTONUP, WM_XBUTTONDOWN, WM_MOUSELEAVE, WM_KEYDOWN})
		Check(RelayIntent::Classify(Event(bad, 7), 0).kind == Kind::Invalid, "reject invalid dispatch");
}

void TestDeliveryShape() {
	using Request = Magpie::VnPointerRelay::DeliveryRequest;
	for (const auto& button : TrackableButtons) {
		for (const bool down : {false, true}) {
			for (uint32_t flags = 0; flags < 16u; ++flags) {
				Request r{ .message = down ? button.down : button.up, .buttonData = button.data };
				const bool original = (flags & 1u) != 0;
				const bool local = (flags & 2u) != 0;
				const bool moving = (flags & 4u) != 0;
				const bool paired = (flags & 8u) != 0;
				r.originalRelease = original;
				if (local) r.unroutedHardwareSequence = 0;
				if (moving) r.moveFrom = POINT{1, 2};
				if (paired) r.pairedRelease = 0;
				Check(r.Press() == down && r.Release() != down, "button direction follows its message");
				Check(r.Valid() == ((!original || !down) && (!moving || (local && !original)) &&
					(!paired || (local && down))), "reject contradictory delivery metadata");
			}
		}
	}
	for (UINT msg : {WM_MOUSELEAVE, WM_MOUSEMOVE, WM_MOUSEWHEEL, WM_MOUSEHWHEEL,
			WM_XBUTTONUP, WM_XBUTTONDOWN, WM_KEYDOWN}) {
		Request r{ .message = msg };
		Check(r.Valid() == (msg == WM_MOUSELEAVE || msg == WM_MOUSEMOVE), "only pointer events enter the broker");
		Check(!r.Press() && !r.Release() && !NativeDelivery{r, 0}.CanSendRelease(0),
			"unrecognized input cannot generate a button");
		r.pairedRelease = 0;
		Check(!r.Valid(), "a non-button cannot own a tap");
		r.pairedRelease.reset();
		r.originalRelease = true;
		Check(!r.Valid(), "only a release can pass through");
	}
}

void TestSubmissionRace() {
	RelaySession pointer;
	Check(pointer.Select(true, true) && !pointer.ConfirmWithdrawal(), "no press to withdraw");
	pointer.Arrive();
	Check(pointer.BeginPress(false) && pointer.ConfirmWithdrawal() && !pointer.Hovering() &&
		!pointer.Pressed() && !pointer.ConfirmPress(), "withdraw only before acceptance");
	Check(pointer.BeginPress(false) && pointer.ConfirmPress() && !pointer.ConfirmWithdrawal() &&
		pointer.BeginRelease(false), "an accepted press still owes its release");

	TapSubmission tap;
	std::atomic<unsigned> ready{}, done{};
	bool submitted = false;
	constexpr unsigned rounds = 20000;
	std::thread sender([&] {
		for (unsigned i = 1; i <= rounds; ++i) {
			while (ready.load(std::memory_order_acquire) != i) std::this_thread::yield();
			submitted = tap.Claim();
			done.store(i, std::memory_order_release);
		}
	});
	for (unsigned i = 1; i <= rounds; ++i) {
		tap.Prepare();
		ready.store(i, std::memory_order_release);
		if (i % 2 == 0) std::this_thread::yield();
		const bool withdrawn = tap.Claim();
		while (done.load(std::memory_order_acquire) != i) std::this_thread::yield();
		Check(withdrawn != submitted && !tap.Claim(), "single submission or withdrawal");
	}
	sender.join();
}

void TestNativePlacement() {
	const Stamp at{5000, 0xfffffffau, {3, 7, 12}};
	const NativePlacement placement{at, {586,445}, {591,447}};
	const Stamp now{5016, 8, at.epoch};
	auto first = placement.OtherOrigin(now, placement.from);
	auto second = placement.OtherOrigin(now, placement.to);
	Check(first && first->x == 591 && first->y == 447, "placement target before publication");
	Check(second && second->x == 586 && second->y == 445, "placement origin after publication");
	Check(!placement.OtherOrigin(now, {588,446}), "ignore external warp");
	Check(!placement.OtherOrigin({5016, 8, {3, 7, 13}}, placement.from), "ignore new input");
	Check(!placement.OtherOrigin({5017, 8, at.epoch}, placement.from), "ignore old placement");
	Check(!placement.OtherOrigin({5000, 12, at.epoch}, placement.to), "ignore unrelated report");
	Sample motion{{600,451}, placement.from};
	motion.SetConcurrentOrigin(placement.to, true);
	Check(motion.RelativeDelta().x == 14 && motion.RelativeDelta({9,4}).x == 9, "correct only an exact device delta");
	Check(motion.RelativeDelta({9,5}).x == 14, "keep gain without an exact device delta");

	// A queued report starts from the same remote anchor as its predecessor.
	// By the time we inspect it, the first move has reached the game pixel.
	const NativePlacement entry{at, {726,524}, {722,523}};
	const auto old = entry.OtherOrigin(now, entry.to);
	Check(old.has_value(), "first placement retains the remote anchor");
	Sample next{{718,522}, entry.to};
	next.SetConcurrentOrigin(*old, true);
	const auto confirmed = next.RelativeDelta({-8,-2});
	Check(confirmed.x == -8 && confirmed.y == -2 && next.RelativeDelta().x == -4,
		"raw device confirms the first placement raced a move");
	Check(next.RelativeDelta({-8,-3}).x == -4, "no partial axis reconstruction");

	// A direct guard opening and the next accepted hover start from
	// the same pixel. Only their brief overlap admits a third origin.
	const NativePlacement opening{at, {727,524}, {728,524}, true};
	const auto placed = NativePlacement::Hover({5006, 0, at.epoch}, opening.from, {732,524}, opening);
	const auto linear = []() noexcept { return true; };
	const auto accelerated = []() noexcept { return false; };
	Sample overlap{{739,524}, placed.to};
	placed.Describe(overlap, now, linear);
	Check(overlap.RelativeDelta().x == 7 && overlap.RelativeDelta({11,0}).x == 11 &&
		overlap.RelativeDelta({11,1}).x == 7 && overlap.RelativeDelta({12,0}).x == 12,
		"both placements require exact evidence");
	Sample expired{{739,524}, placed.to};
	placed.Describe(expired, {5017, 9, at.epoch}, linear);
	Check(expired.RelativeDelta({11,0}).x == 7 && expired.RelativeDelta({12,0}).x == 12,
		"the second placement cannot extend the first deadline");
	Sample gain{{739,524}, placed.to};
	placed.Describe(gain, placed.at, accelerated);
	Check(gain.RelativeDelta({11,0}).x == 7, "no initial correction on accelerated motion");
	const auto repeated = NativePlacement::Hover(now, placed.from, {735,524}, placed);
	Check(!repeated.landing && !NativePlacement::Hover(now, opening.to, {735,524}, opening).landing,
		"no shared opening on unrelated or repeated motion");
	const auto stale = NativePlacement::Hover({5010, 5, {3,7,13}}, opening.from, {732,524}, opening);
	Check(!stale.landing, "new input epoch rejects the intervening placement");

	Sample reverse{{714,522},{706,519}};
	reverse.SetConcurrentOrigin({722,524}, false);
	const auto projected = reverse.RelativeDelta({-8,-2});
	Check(projected.x == -8 && projected.y == -2, "placed cursor cannot invert both reported axes");
	Check(reverse.RelativeDelta({-8,-3}).x == 8, "do not guess a missing acceleration factor");
	Check(reverse.RelativeDelta().x == 8, "do not infer counts from a placement alone");
	Sample enhanced{{743,528}, {726,524}};
	enhanced.SetConcurrentOrigin({735,526}, false);
	Check(enhanced.RelativeDelta({8,2}).x == 17, "preserve acceleration even when counts match the other origin");
}

void TestNativeDelivery() {
	using Step = NativeDelivery::Step;
	NativeDelivery::Request request;
	request.position = {-17, 117};
	request.moveFrom = POINT{-21, 116};
	request.unroutedHardwareSequence = 0;
	Check(NativeDelivery::MatchesPixel(request, *request.moveFrom, true, true), "pending move at origin");
	Check(!NativeDelivery::MatchesPixel(request, *request.moveFrom, false, true), "edge cannot use origin");
	Check(NativeDelivery::MatchesPixel(request, request.position, false, true), "edge at exact target");
	Check(!NativeDelivery::MatchesPixel(request, request.position, true, false), "mask retired");
	Check(!NativeDelivery::MatchesPixel(request, {-18,117}, true, true), "unrelated mouse movement");
	request.unroutedHardwareSequence.reset();
	Check(!NativeDelivery::MatchesPixel(request, request.position, true, true), "remote cannot order a masked move");
	request.unroutedHardwareSequence = 17;
	NativeDelivery motion{request, 0, 1};
	Check(motion.Inspect(1, WM_MOUSEMOVE, 0) == Step::Complete, "moving without a click");
	Check(!motion.CanSendRelease(10), "motion is never a release");

	request.message = WM_XBUTTONDOWN;
	request.buttonData = XBUTTON2;
	const DWORD activity = MAKELONG(WM_XBUTTONDOWN, XBUTTON2);
	NativeDelivery down{request, activity, 2};
	const auto from = *request.moveFrom, to = request.position;
	Check(!down.OwnsTransition(from, to, true), "an unconfirmed prefix cannot explain pointer movement");
	auto moving = down;
	moving.Applied(Step::MoveBeforeEdge);
	Check(moving.OwnsTransition(from, to, true) && !moving.OwnsTransition(to, from, true)
		&& !moving.OwnsTransition(from, {to.x + 1, to.y}, true) && !moving.OwnsTransition({from.x, from.y + 1}, to, true)
		&& !moving.OwnsTransition(from, to, false), "only this forward masked placement can cross validation");
	moving.request.unroutedHardwareSequence.reset();
	Check(!moving.OwnsTransition(from, to, true), "remote edges cannot reuse the local prefix");
	Check(motion.request.AcknowledgeBy() > motion.request.deadline && down.request.AcknowledgeBy() > down.request.deadline &&
		moving.request.AcknowledgeBy() == moving.request.deadline, "acknowledgement grace only for tagged local packets");
	Check(down.Inspect(2, WM_MOUSEMOVE, 0) == Step::MoveBeforeEdge, "prefix does not acknowledge down");
	Check(down.Inspect(2, WM_XBUTTONDOWN, XBUTTON1) == Step::Reject, "different button rejected");
	Check(down.Inspect(2, WM_XBUTTONDOWN, XBUTTON2) == Step::Complete, "press received");
	auto delayed = down;
	delayed.request.pairedRelease = 0;
	const auto limit = delayed.request.deadline;
	delayed.Refused(Step::Reject, limit + 1);
	delayed.Refused(Step::MoveBeforeEdge, limit + 1);
	delayed.Refused(Step::Complete, limit);
	Check(!delayed.DeniedTap() && !delayed.Accepted(), "only a tagged and expired edge can be retired");
	delayed.Applied(Step::MoveBeforeEdge);
	delayed.Refused(delayed.Inspect(2, WM_XBUTTONDOWN, XBUTTON2), limit + 1);
	delayed.Applied(Step::Complete);
	Check(delayed.DeniedTap() && !delayed.Accepted() && delayed.Inspect(2, WM_XBUTTONDOWN, XBUTTON2) == Step::Reject,
		"an expired down blocked by the hook cannot be replayed");
	down.Refused(Step::Complete, down.request.deadline + 1);
	Check(!down.DeniedTap(), "an open press cannot be withdrawn");
	down.Applied(Step::Complete);
	down.request.pairedRelease = 0;
	down.Refused(Step::Complete, down.request.deadline + 1);
	Check(down.Accepted() && !down.DeniedTap(), "an accepted down stays an obligation");
	Check(down.Inspect(2, WM_XBUTTONDOWN, XBUTTON2) == Step::Reject && !down.CanSendRelease(30), "no duplicate press");

	request.message = WM_XBUTTONUP;
	NativeDelivery up{request, activity};
	Check(up.CanSendRelease(1) && up.Inspect(0, WM_XBUTTONUP, XBUTTON2) == Step::Reject, "unarmed release");
	up.SubmittedRelease(3, 1);
	Check(!up.CanSendRelease(10) && up.CanSendRelease(11), "wait for original up");
	up.Applied(Step::MoveBeforeEdge);
	up.SubmittedRelease(4, 11);
	Check(!up.prefixAccepted, "a retry has to validate its own prefix");
	Check(!up.CanSendRelease(90) && up.Inspect(3, WM_XBUTTONUP, XBUTTON2) == Step::Reject, "retired first tag");
	Check(up.Inspect(4, WM_XBUTTONUP, XBUTTON2) == Step::Complete, "retried up");
	request.originalRelease = true;
	Check(!NativeDelivery{request, activity}.CanSendRelease(1), "no second up after a physical release");

	// Equal intended pixels do not imply that a move has arrived.
	ReportInbox inbox;
	for (UINT edge : {WM_LBUTTONDOWN, WM_LBUTTONUP, WM_XBUTTONDOWN, WM_XBUTTONUP}) {
		Check(inbox.Push(Event(WM_MOUSEMOVE, 9), false) && inbox.Push(Event(edge, 9), false),
			"queue same-pixel reports");
		Check(inbox.front().message == WM_MOUSEMOVE, "position must be established first");
		inbox.pop_front();
		Check(!inbox.empty() && inbox.front().message == edge, "retain same-pixel edge");
		inbox.pop_front();
		Check(inbox.empty(), "no duplicate edge");
	}
}

void TestRelayViews() {
	RelayViews views;
	Check(!views.Current().active && !views.Current().Allows(0), "empty publication is inactive");
	const auto frame = [](LONG n) noexcept {
		const DWORD layout = 0x80000000u + DWORD(n / 8);
		RelayView v{{-n, 2, 8, n}, {0, n, n + 7, 8}, HWND(UINT_PTR(n)), HWND(UINT_PTR(n + 3)),
			2 * ULONGLONG(n), layout, (n & 8) == 0, {}};
		if (n % 3) v.parked = Magpie::VnPointerRelay::ParkedPosition{
			{n, -n}, {-n, n + 1}, (n & 1) != 0, 0xFFFFFFFF00000000ULL + uint64_t(n), HWND(UINT_PTR(n + 6))};
		return v;
	};
	const auto validate = [frame](const RelayView& view) {
		const LONG n = LONG(view.time / 2);
		const auto expect = frame(n);
		Check(n > 0 && view.picture.left == -n && view.picture.bottom == n &&
			view.revealArea.top == n && view.revealArea.right == n + 7 &&
			view.guard == expect.guard && view.toolbar == expect.toolbar &&
			view.layout == expect.layout && view.active == expect.active &&
			bool(view.parked) == bool(expect.parked), "snapshot belongs to its own heartbeat and layout");
		if (view.parked) {
			const auto& a = *view.parked;
			const auto& b = *expect.parked;
			Check(a.native.x == n && a.native.y == -n && a.visual.x == -n && a.visual.y == n + 1 &&
				a.dragging == b.dragging && a.nativeEdgeTicket == b.nativeEdgeTicket &&
				a.sampledHit == b.sampledHit, "parked positions and hit share a publication");
		}
	};
	const POINT native{-726, 485}, visual{-834, 503};
	RelayView hover{};
	hover.time = 1000;
	hover.active = true;
	Check(!hover.ConfirmsHover(native, visual, 1000), "pending hover cannot transfer");
	hover.parked = Magpie::VnPointerRelay::ParkedPosition{native, visual};
	Check(hover.ConfirmsHover(native, visual, 1000 + RelayView::Lifetime) &&
		hover.ConfirmsHover(native, visual, 999), "handoff uses the confirmed pair on a fresh publication");
	Check(!hover.ConfirmsHover(native, visual, 1001 + RelayView::Lifetime) &&
		!hover.ConfirmsHover({-725, 485}, visual, 1000) &&
		!hover.ConfirmsHover(native, {-834, 504}, 1000), "stale or moved endpoint invalidates the pair");
	hover.parked->dragging = true;
	Check(!hover.ConfirmsHover(native, visual, 1000), "remote drag retains its own release");
	hover.layout = 3;
	const ReleasedHover released{native, visual, 3, 9, 72, WM_LBUTTONDOWN, 1000};
	Check(released.Confirms(hover, native, visual, 9, 72, WM_LBUTTONDOWN, 1002) &&
		released.Confirms(hover, native, visual, 9, 72, 0, 1002), "original up can precede its view publication");
	Check(!released.Confirms(hover, native, visual, 9, 73, 0, 1002) &&
		!released.Confirms(hover, native, visual, 10, 72, 0, 1002) &&
		!released.Confirms(hover, native, visual, 9, 72, WM_RBUTTONDOWN, 1002) &&
		!released.Confirms(hover, native, visual, 9, 72, 0, 999), "another report or ownership change revokes the receipt");
	hover.parked->native.x++;
	Check(!released.Confirms(hover, native, visual, 9, 72, 0, 1002), "newer publication at another point wins");
	hover.parked.reset();
	hover.time = 1090;
	Check(released.Confirms(hover, native, visual, 9, 72, 0, 1090) &&
		!released.Confirms(hover, native, visual, 9, 72, 0, 1111), "a view heartbeat never renews an up");
	hover.layout++;
	Check(!released.Confirms(hover, native, visual, 9, 72, 0, 1090), "new layout revokes original up");
	hover.layout--;
	hover.active = false;
	Check(!released.Confirms(hover, native, visual, 9, 72, 0, 1090), "inactive view revokes original up");
	hover.parked = Magpie::VnPointerRelay::ParkedPosition{native, visual};
	Check(!hover.ConfirmsHover(native, visual, 1000), "inactive view cannot transfer");
	views.Publish(frame(1));
	views.Refresh(3);
	const auto first = views.Read();
	Check(first && first->time == 3 && first->IsFresh(113) && !first->IsFresh(114) &&
		views.Current().Allows(first->layout) && !views.Current().Allows(first->layout + 1), "view heartbeat lease");
	validate(*first);
	constexpr LONG Last = 200001;
	std::atomic<bool> start{}, done{};
	std::thread publisher([&] {
		start.wait(false);
		for (LONG i = 2; i <= Last; ++i) {
			views.Publish(frame(i));
			views.Refresh(2 * ULONGLONG(i) + 1);
			if ((i & 1023) == 0) std::this_thread::yield();
		}
		done.store(true, std::memory_order_release);
	});
	start.store(true);
	start.notify_one();
	do {
		if (const auto v = views.Read()) validate(*v);
	} while (!done.load(std::memory_order_acquire));
	publisher.join();
	const auto last = views.Read();
	Check(last && last->time == 2 * ULONGLONG(Last) + 1 && views.Current().Allows(last->layout),
		"newest view is readable after publication stops");
	validate(*last);
	views.Deactivate();
	const auto stopped = views.Read();
	Check(stopped && !stopped->active && !views.Current().Allows(last->layout) &&
		last->layout == stopped->layout, "stopping revokes the published view");
}

void TestConcurrentChannel() {
	ReportChannel channel;
	constexpr int groups = 20000;
	constexpr int moves = 32;
	std::thread producer([&] {
		for (int i = 0; i < groups; ++i) {
			const auto push = [&](UINT msg, int n) {
				while (!channel.Push(Event(msg, n), msg == WM_LBUTTONUP, msg == WM_MOUSEMOVE))
					std::this_thread::yield();
			};
			for (int j = 1; j <= moves; ++j) push(WM_MOUSEMOVE, i * moves + j);
			push(WM_LBUTTONDOWN, (i + 1) * moves);
			push(WM_LBUTTONUP, (i + 1) * moves);
		}
	});
	bool down = false;
	int last = 0;
	for (int count = 0; count < groups;) {
		Report e;
		if (!channel.Read(e)) { std::this_thread::yield(); continue; }
		const auto n = e.position.x;
		Check(e.position.y == -n && e.enqueuedAt == ULONGLONG(n), "untorn motion");
		if (e.message == WM_MOUSEMOVE) {
			Check(!down && n > last, "strict movement order");
			last = n;
		} else {
			Check(last == n && n == (count + 1) * moves, "button follows latest position");
			Check(e.message == UINT(down ? WM_LBUTTONUP : WM_LBUTTONDOWN), "exact button order");
			if (down) ++count;
			down = !down;
		}
	}
	producer.join();
	Check(!channel.Waiting(), "no trailing input");
}
}

void TestInputCore() {
	TestCursorWatch();
	TestGameCursor();
	TestCursorMask();
	TestRelativeHint();
	TestAbi();
	TestPlayback();
	TestFeedback();
	TestPressHits();
	TestLocalDisplay();
	TestContactPath();
	TestGestureQueue();
	TestPointerHandoff();
	RelaySession pointer;
	Check(!pointer.IsLocal() && !pointer.Hovering() && !pointer.Pressed(), "idle input adapter");
	Check(!pointer.BeginPress(false) && pointer.Select(true, true), "source required");
	pointer.Arrive();
	Check(!pointer.ConfirmSample() && pointer.ConfirmMotion() && !pointer.NativeEdgeReady(), "motion alone is not a sample");
	pointer.Arrive();
	Check(!pointer.ConfirmSample() && pointer.ConfirmMotion() && pointer.ConfirmSample() && pointer.SampledHover() &&
		pointer.NativeEdgeReady(), "stable motion followed by its stationary sample may use a physical edge");
	pointer.Invalidate();
	Check(!pointer.SampledHover() && !pointer.NativeEdgeReady() && !pointer.ConfirmSample(), "revoke the sample on invalidation");
	pointer.Arrive();
	Check(pointer.IsNative() && pointer.Hovering() && !pointer.NativeEdgeReady(), "positioning alone cannot order a press");
	Check(pointer.BeginPress(false) && pointer.AwaitingPress() && pointer.Pressed() &&
		!pointer.NativeEdgeReady(), "unconfirmed press cannot pass an up");
	Check(!pointer.Select(false, false) && pointer.ConfirmPress() && !pointer.ConfirmPress(), "exclusive owner");
	Check(pointer.NativeEdgeReady(), "held native button may pass its matching up");
	Check(pointer.BeginRelease(true) && pointer.AwaitingRelease() && !pointer.NativeEdgeReady() &&
		pointer.ConfirmRelease(true, 42) && !pointer.NativeEdgeReady(), "release and drain close direct path");
	Check(!pointer.Pressed() && pointer.Draining() && !pointer.BeginRelease(true), "up cannot replay");
	pointer.Observe(true, 43);
	Check(pointer.Draining() && !pointer.Select(true, true), "release handler still has capture");
	pointer.Observe(false, 43);
	Check(pointer.Draining() && !pointer.NativeEdgeReady(), "short capture is not dispatch confirmation");
	pointer.Observe(false, 46);
	Check(!pointer.Draining() && pointer.NativeEdgeReady(), "ordered position permits a repeat click");
	pointer.Arrive();
	Check(!pointer.NativeEdgeReady(), "movement invalidates the previous ordered pixel");
	Check(!pointer.Draining() && pointer.Select(false, false) && !pointer.Hovering() && !pointer.NativeEdgeReady(), "handoff after capture");
	Check(pointer.BeginPress(false) && pointer.ConfirmPress() && pointer.BeginRelease(true) &&
		pointer.ConfirmRelease(true, 45) && !pointer.Draining(), "remote does not inherit capture fence");
	Check(pointer.Select(true, false) && !pointer.IsNative() && pointer.BeginPress(true) &&
		pointer.ConfirmPress() && pointer.BeginRelease(true) && pointer.ConfirmRelease(true, 50) &&
		!pointer.Draining(), "preexisting capture does not delay the next press");
	Check(pointer.Select(true, true) && pointer.BeginPress(false) && pointer.ConfirmPress() &&
		pointer.BeginRelease(false) && pointer.ConfirmRelease(false, 55) && pointer.Draining(), "coalesced native pair");
	pointer.Observe(true, 57);
	pointer.Observe(true, 62);
	Check(pointer.Draining() && !pointer.Pressed(), "late capture delays movement without replay");
	pointer.Observe(false, 63);
	Check(!pointer.Draining(), "late capture clears immediately");
	pointer.Reset();
	Check(!pointer.Pressed() && !pointer.Hovering() && !pointer.IsLocal(), "adapter reset");
	TestLayout();
	TestBacklog();
	TestBacklogTapBoundary();
	TestInterruptedEdges();
	TestNativeTapMotion();
	TestBurstTail();
	TestReleaseProgress();
	TestReleaseReplies();
	TestTapDeadlines();
	TestReentrantReports();
	TestRelayIntent();
	TestDeliveryShape();
	TestSubmissionRace();
	TestNativePlacement();
	TestNativeDelivery();
	TestRelayViews();
	TestConcurrentChannel();
	std::puts("PASS: Rust ABI, playback, worker notifications, hit regions, projection, asynchronous replies, native deliveries, 200000 view changes, channel saturation and 20000 concurrent press/release pairs");
}
