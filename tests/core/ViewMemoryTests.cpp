// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/ViewMemory.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

using tapeloop::FrameSize;
using tapeloop::Nanoseconds;
using tapeloop::ViewAnswer;
using tapeloop::ViewDoubt;
using tapeloop::ViewFailure;
using tapeloop::ViewHistory;
using tapeloop::viewMemoryCost;
using tapeloop::ViewMemoryGate;
using tapeloop::ViewRequest;
using tapeloop::ViewStart;
using namespace std::chrono_literals;

// Nothing here may throw or allocate: a failure that is not noted would be tried again at
// the next poll.
static_assert(std::is_trivially_copyable_v<ViewHistory>);
static_assert(noexcept(std::declval<ViewMemoryGate &>().failed(std::declval<ViewHistory &>(),
							       std::declval<const ViewRequest &>(),
							       ViewFailure::Rehearsal)));

namespace {

constexpr uint64_t kMiB = uint64_t{1} << 20;
constexpr uint64_t kGiB = uint64_t{1} << 30;
constexpr uint64_t kMaxBytes = std::numeric_limits<uint64_t>::max();
constexpr FrameSize kFullHd{1920, 1080};
constexpr FrameSize kUltraHd{3840, 2160};
constexpr auto kUnknown = std::nullopt;

bool is(const ViewAnswer &answer, ViewStart start, ViewDoubt doubt)
{
	return answer.start == start && answer.doubt == doubt && !answer.until;
}

bool waitsUntil(const ViewAnswer &answer, ViewDoubt doubt, Nanoseconds until)
{
	return answer.start == ViewStart::Wait && answer.doubt == doubt && answer.until == until;
}

ViewRequest request(uint64_t cost, std::optional<uint64_t> room, Nanoseconds now, uint64_t replaced = 0,
		    uint64_t ran = 0)
{
	return {.cost = cost, .replaced = replaced, .ran = ran, .room = room, .now = now};
}

// How the captures of a machine use the gate and what the machine tells them.
struct Setup {
	uint64_t memory = 0;
	// The memory left is reported, as it was this long ago.
	bool reported = false;
	Nanoseconds lag{0};
	// A capture asks only from the time its last answer gave, and not at every poll.
	bool patient = false;
};

// Captures that poll one gate once a second, in order. A rehearsal and a view fail when the
// memory left is less than they take.
class Machine {
public:
	Machine(Setup setup, std::initializer_list<uint64_t> costs) : setup_(setup)
	{
		for (const uint64_t cost : costs) {
			captures_.emplace_back().cost = cost;
		}
	}

	void run(Nanoseconds length)
	{
		for (const Nanoseconds end = now_ + length; now_ < end; now_ += 1s) {
			for (Capture &capture : captures_) {
				if (!capture.running && (!setup_.patient || now_ >= capture.askFrom)) {
					poll(capture, 0);
				}
			}
		}
	}
	void setMemory(uint64_t memory) { setup_.memory = memory; }
	// As a poll that finds another size: the view stops and the next one is tried at once.
	void resize(size_t index, uint64_t cost)
	{
		Capture &capture = captures_[index];
		const uint64_t replaced = capture.running ? capture.cost : 0;
		stop(capture);
		capture.cost = cost;
		poll(capture, replaced);
	}
	void restartBuffers(size_t index)
	{
		stop(captures_[index]);
		captures_[index].ran = 0;
		captures_[index].history.buffersStarted();
		poll(captures_[index], 0);
	}
	void restartAllBuffers()
	{
		for (Capture &capture : captures_) {
			stop(capture);
		}
		for (size_t i = 0; i < captures_.size(); ++i) {
			restartBuffers(i);
		}
	}
	void breakRehearsals(size_t index) { captures_[index].rehearsalsBroken = true; }
	void breakViews(size_t index) { captures_[index].viewsBroken = true; }

	bool running(size_t index) const { return captures_[index].running; }
	// How long after the start of the machine it last started.
	Nanoseconds startedAt(size_t index) const { return captures_[index].startedAt; }
	int failedRehearsals(size_t index) const { return captures_[index].failedRehearsals; }
	int failedViews(size_t index) const { return captures_[index].failedViews; }

private:
	struct Capture {
		uint64_t cost = 0;
		// What its last view took, if the buffers have not stopped since.
		uint64_t ran = 0;
		ViewHistory history;
		bool running = false;
		bool rehearsalsBroken = false;
		bool viewsBroken = false;
		int failedRehearsals = 0;
		int failedViews = 0;
		Nanoseconds askFrom{0};
		Nanoseconds startedAt{0};
	};
	// The memory all of them take from a time on.
	struct Use {
		Nanoseconds at{0};
		uint64_t bytes = 0;
	};

	void stop(Capture &capture)
	{
		if (capture.running) {
			capture.running = false;
			setUsed(used_ - capture.cost);
		}
	}

	void setUsed(uint64_t used)
	{
		used_ = used;
		uses_.push_back({.at = now_, .bytes = used});
	}

	uint64_t reportedRoom() const
	{
		uint64_t used = 0;
		for (const Use &use : uses_) {
			if (use.at + setup_.lag <= now_) {
				used = use.bytes;
			}
		}
		return setup_.memory > used ? setup_.memory - used : 0;
	}

	void poll(Capture &capture, uint64_t replaced)
	{
		std::optional<uint64_t> room;
		if (setup_.reported) {
			room = reportedRoom();
		}
		const ViewRequest asked = request(capture.cost, room, now_, replaced, capture.ran);
		const ViewAnswer answer = gate_.ask(capture.history, asked);
		if (answer.start == ViewStart::Wait) {
			capture.askFrom = answer.until.value_or(Nanoseconds::max());
			return;
		}
		capture.askFrom = now_;
		const bool fits = used_ + capture.cost <= setup_.memory;
		const bool rehearsed = answer.start == ViewStart::Rehearse;
		if (rehearsed && (!fits || capture.rehearsalsBroken)) {
			++capture.failedRehearsals;
			gate_.failed(capture.history, asked, ViewFailure::Rehearsal);
			return;
		}
		if (!fits || capture.rehearsalsBroken || capture.viewsBroken) {
			++capture.failedViews;
			gate_.failed(capture.history, asked,
				     rehearsed ? ViewFailure::RehearsedView : ViewFailure::PlainView);
			return;
		}
		capture.running = true;
		capture.ran = capture.cost;
		capture.startedAt = now_ - kStart;
		setUsed(used_ + capture.cost);
		capture.history.viewStarted();
	}

	static constexpr Nanoseconds kStart = 1h;

	Setup setup_;
	ViewMemoryGate gate_;
	std::vector<Capture> captures_;
	uint64_t used_ = 0;
	std::vector<Use> uses_;
	Nanoseconds now_ = kStart;
};

} // namespace

TEST_CASE("A view costs four bytes per source pixel and 28 per replay pixel")
{
	CHECK(viewMemoryCost({1, 1}, {}) == 4);
	CHECK(viewMemoryCost({}, {1, 1}) == 28);
	CHECK(viewMemoryCost(kFullHd, kFullHd) == 66'355'200);
	CHECK(viewMemoryCost(kUltraHd, kFullHd) == 91'238'400);
	CHECK(viewMemoryCost(kUltraHd, kUltraHd) == 265'420'800);
	CHECK(viewMemoryCost({8192, 8192}, {8192, 8192}) == 2'147'483'648);
}

TEST_CASE("A view costs 13 bytes per replay pixel when the encoder takes no textures")
{
	CHECK(viewMemoryCost({1, 1}, {}, false) == 4);
	CHECK(viewMemoryCost({}, {1, 1}, false) == 13);
	CHECK(viewMemoryCost(kUltraHd, kFullHd, false) == 60'134'400);
	// Without its queue, a view at 1440p is one of those never refused.
	constexpr FrameSize kQuadHd{2560, 1440};
	CHECK(viewMemoryCost(kQuadHd, kQuadHd, false) <= ViewMemoryGate::kFloor);
	CHECK(viewMemoryCost(kQuadHd, kQuadHd) > ViewMemoryGate::kFloor);
}

TEST_CASE("A view's cost past 64 bits stays at the most they hold")
{
	constexpr uint32_t kMost = std::numeric_limits<uint32_t>::max();
	CHECK(viewMemoryCost({kMost, kMost}, {}) == kMaxBytes);
	CHECK(viewMemoryCost({}, {kMost, kMost}) == kMaxBytes);
	// Each part fits here, but not the two together.
	CHECK(viewMemoryCost({kMost, 1u << 30}, {kMost, 1u << 27}) == kMaxBytes);
	CHECK(viewMemoryCost({1u << 31, 1u << 30}, {}) == uint64_t{1} << 63);
}

TEST_CASE("A view with room for it and the reserve starts")
{
	const ViewMemoryGate gate;
	const ViewHistory source;
	CHECK(is(gate.ask(source, request(300 * kMiB, 428 * kMiB, 1h)), ViewStart::Start, ViewDoubt::None));
	CHECK(waitsUntil(gate.ask(source, request(300 * kMiB, 428 * kMiB - 1, 1h)), ViewDoubt::LowMemory, 1h + 10s));
	CHECK(waitsUntil(gate.ask(source, request(300 * kMiB, 100 * kMiB, 1h)), ViewDoubt::LowMemory, 1h + 10s));
	CHECK(waitsUntil(gate.ask(source, request(300 * kMiB, 0, 1h)), ViewDoubt::LowMemory, 1h + 10s));
	CHECK(waitsUntil(gate.ask(source, request(kMaxBytes, kMaxBytes, 1h)), ViewDoubt::LowMemory, 1h + 10s));
}

TEST_CASE("A view of up to 96 MiB is rehearsed instead of refused")
{
	const ViewMemoryGate gate;
	const ViewHistory source;
	CHECK(is(gate.ask(source, request(96 * kMiB, 224 * kMiB, 1h)), ViewStart::Start, ViewDoubt::None));
	CHECK(is(gate.ask(source, request(96 * kMiB, 224 * kMiB - 1, 1h)), ViewStart::Rehearse, ViewDoubt::LowMemory));
	CHECK(is(gate.ask(source, request(96 * kMiB, 0, 1h)), ViewStart::Rehearse, ViewDoubt::LowMemory));
	CHECK(waitsUntil(gate.ask(source, request(96 * kMiB + 1, 224 * kMiB, 1h)), ViewDoubt::LowMemory, 1h + 10s));
	// A 4K source with replays in 1080p.
	const uint64_t cost = viewMemoryCost(kUltraHd, kFullHd);
	CHECK(is(gate.ask(source, request(cost, 0, 1h)), ViewStart::Rehearse, ViewDoubt::LowMemory));
}

TEST_CASE("The view that makes way for another counts as room for it")
{
	const ViewMemoryGate gate;
	const ViewHistory source;
	const auto asked = [&](uint64_t cost, uint64_t replaced, uint64_t room) {
		return gate.ask(source, request(cost, room, 1h, replaced));
	};
	CHECK(is(asked(300 * kMiB, 200 * kMiB, 228 * kMiB), ViewStart::Start, ViewDoubt::None));
	CHECK(waitsUntil(asked(300 * kMiB, 200 * kMiB, 228 * kMiB - 1), ViewDoubt::LowMemory, 1h + 10s));
	// The least it can lack still asks for the reserve.
	CHECK(is(asked(300 * kMiB, 300 * kMiB - 1, 128 * kMiB + 1), ViewStart::Start, ViewDoubt::None));
	CHECK(waitsUntil(asked(300 * kMiB, 300 * kMiB - 1, 128 * kMiB), ViewDoubt::LowMemory, 1h + 10s));
	// The floor goes by the whole view.
	CHECK(waitsUntil(asked(100 * kMiB, 90 * kMiB, 130 * kMiB), ViewDoubt::LowMemory, 1h + 10s));
}

TEST_CASE("A view that replaces one its own size or larger is not refused")
{
	const ViewMemoryGate gate;
	const ViewHistory source;
	for (const uint64_t cost : {64 * kMiB, 300 * kMiB}) {
		for (const uint64_t replaced : {cost, cost + 1, 900 * kMiB}) {
			CAPTURE(cost, replaced);
			CHECK(is(gate.ask(source, request(cost, 0, 1h, replaced)), ViewStart::Start, ViewDoubt::None));
		}
	}
	CHECK(is(gate.ask(source, request(64 * kMiB, 0, 1h, 64 * kMiB - 1)), ViewStart::Rehearse,
		 ViewDoubt::LowMemory));
}

TEST_CASE("A view that costs no more than the last one that ran is not refused")
{
	const ViewMemoryGate gate;
	const ViewHistory source;
	const auto asked = [&](uint64_t cost, uint64_t ran, uint64_t room) {
		return gate.ask(source, request(cost, room, 1h, 0, ran));
	};
	CHECK(is(asked(300 * kMiB, 300 * kMiB, 0), ViewStart::Rehearse, ViewDoubt::LowMemory));
	CHECK(is(asked(200 * kMiB, 300 * kMiB, 0), ViewStart::Rehearse, ViewDoubt::LowMemory));
	CHECK(waitsUntil(asked(300 * kMiB + 1, 300 * kMiB, 0), ViewDoubt::LowMemory, 1h + 10s));
	// It is no more room for a larger one, unlike the view that has just stopped.
	CHECK(waitsUntil(asked(301 * kMiB, 300 * kMiB, 428 * kMiB), ViewDoubt::LowMemory, 1h + 10s));
	// One that ran small does not lower the floor.
	CHECK(is(asked(96 * kMiB, 4 * kMiB, 0), ViewStart::Rehearse, ViewDoubt::LowMemory));
	CHECK(is(asked(300 * kMiB, 300 * kMiB, 428 * kMiB), ViewStart::Start, ViewDoubt::None));
}

TEST_CASE("A source that ran still waits when its view fails")
{
	ViewMemoryGate gate;
	ViewHistory source;
	const ViewRequest asked = request(300 * kMiB, 0, 1h, 0, 300 * kMiB);
	REQUIRE(is(gate.ask(source, asked), ViewStart::Rehearse, ViewDoubt::LowMemory));
	gate.failed(source, asked, ViewFailure::Rehearsal);
	CHECK(waitsUntil(gate.ask(source, asked), ViewDoubt::Failed, 1h + 10s));
}

TEST_CASE("A refused view starts as soon as it fits")
{
	const ViewMemoryGate gate;
	const ViewHistory source;
	const uint64_t cost = 300 * kMiB;
	CHECK(waitsUntil(gate.ask(source, request(cost, 427 * kMiB, 1h)), ViewDoubt::LowMemory, 1h + 10s));
	// The next look counts from the last one, however late it came.
	CHECK(waitsUntil(gate.ask(source, request(cost, 427 * kMiB, 1h + 13s)), ViewDoubt::LowMemory, 1h + 23s));
	CHECK(is(gate.ask(source, request(cost, 428 * kMiB, 1h + 23s)), ViewStart::Start, ViewDoubt::None));
}

TEST_CASE("Without a figure only failures hold a view back")
{
	ViewMemoryGate gate;
	ViewHistory source;
	CHECK(is(gate.ask(source, request(kMaxBytes, kUnknown, 1h)), ViewStart::Start, ViewDoubt::None));
	gate.failed(source, request(kMaxBytes, kUnknown, 1h), ViewFailure::PlainView);
	CHECK(waitsUntil(gate.ask(source, request(kMaxBytes, kUnknown, 1h)), ViewDoubt::Failed, 1h + 10s));
	CHECK(is(gate.ask(source, request(kMaxBytes, kUnknown, 1h + 10s)), ViewStart::Rehearse, ViewDoubt::Failed));
}

TEST_CASE("The wait after a failure doubles from 10 seconds to 5 minutes")
{
	ViewMemoryGate gate;
	ViewHistory source;
	Nanoseconds now = 1h;
	for (const Nanoseconds delay : {10s, 20s, 40s, 80s, 160s, 300s, 300s}) {
		gate.failed(source, request(kMiB, kUnknown, now), ViewFailure::Rehearsal);
		const Nanoseconds until = now + delay;
		CHECK(waitsUntil(gate.ask(source, request(kMiB, kUnknown, now)), ViewDoubt::Failed, until));
		CHECK(waitsUntil(gate.ask(source, request(kMiB, kUnknown, until - 1ns)), ViewDoubt::Failed, until));
		CHECK(is(gate.ask(source, request(kMiB, kUnknown, until)), ViewStart::Rehearse, ViewDoubt::Failed));
		now = until;
	}
}

TEST_CASE("A failure holds back no other source")
{
	ViewMemoryGate gate;
	ViewHistory source;
	const ViewHistory other;
	gate.failed(source, request(64 * kMiB, 0, 1h), ViewFailure::PlainView);
	for (const uint64_t cost : {4 * kMiB, 64 * kMiB, 900 * kMiB}) {
		CHECK(is(gate.ask(other, request(cost, kUnknown, 1h)), ViewStart::Rehearse, ViewDoubt::Failed));
		CHECK(is(gate.ask(other, request(cost, 8 * kGiB, 1h)), ViewStart::Rehearse, ViewDoubt::Failed));
	}
}

TEST_CASE("The wait after a failure ends once the room grew by the view")
{
	ViewMemoryGate gate;
	ViewHistory source;
	const uint64_t cost = 300 * kMiB;
	// The second one in a row, so it waits 20 seconds.
	gate.failed(source, request(cost, 900 * kMiB, 1h), ViewFailure::Rehearsal);
	gate.failed(source, request(cost, 500 * kMiB, 1h), ViewFailure::Rehearsal);

	// Not before 10 seconds, whatever there is.
	CHECK(waitsUntil(gate.ask(source, request(cost, kMaxBytes, 1h + 1s)), ViewDoubt::Failed, 1h + 10s));
	CHECK(waitsUntil(gate.ask(source, request(cost, kMaxBytes, 1h + 10s - 1ns)), ViewDoubt::Failed, 1h + 10s));
	CHECK(is(gate.ask(source, request(cost, 800 * kMiB, 1h + 10s)), ViewStart::Rehearse, ViewDoubt::Failed));
	CHECK(waitsUntil(gate.ask(source, request(cost, 800 * kMiB - 1, 1h + 10s)), ViewDoubt::Failed, 1h + 20s));
	// Less than there was is no growth.
	CHECK(waitsUntil(gate.ask(source, request(cost, 100 * kMiB, 1h + 10s)), ViewDoubt::Failed, 1h + 20s));
	CHECK(is(gate.ask(source, request(cost, 500 * kMiB, 1h + 20s)), ViewStart::Rehearse, ViewDoubt::Failed));

	// The next failure counts from the room it found.
	gate.failed(source, request(cost, 800 * kMiB, 1h + 10s), ViewFailure::Rehearsal);
	CHECK(waitsUntil(gate.ask(source, request(cost, kGiB, 1h + 20s)), ViewDoubt::Failed, 1h + 30s));
	CHECK(waitsUntil(gate.ask(source, request(cost, kGiB, 1h + 47s)), ViewDoubt::Failed, 1h + 50s));
	CHECK(is(gate.ask(source, request(cost, 1100 * kMiB, 1h + 47s)), ViewStart::Rehearse, ViewDoubt::Failed));
}

TEST_CASE("A room unknown at either end says nothing about growth")
{
	ViewMemoryGate gate;
	ViewHistory source;
	const uint64_t cost = 300 * kMiB;
	gate.failed(source, request(cost, kUnknown, 1h), ViewFailure::Rehearsal);
	gate.failed(source, request(cost, kUnknown, 1h), ViewFailure::Rehearsal);
	// No look can tell before the wait is over.
	CHECK(waitsUntil(gate.ask(source, request(cost, 8 * kGiB, 1h + 10s)), ViewDoubt::Failed, 1h + 20s));

	gate.failed(source, request(cost, 0, 1h + 20s), ViewFailure::Rehearsal);
	CHECK(waitsUntil(gate.ask(source, request(cost, kUnknown, 1h + 31s)), ViewDoubt::Failed, 1h + 41s));
	CHECK(is(gate.ask(source, request(cost, 8 * kGiB, 1h + 41s)), ViewStart::Rehearse, ViewDoubt::Failed));
}

TEST_CASE("Every start is rehearsed for 5 minutes after any failure")
{
	ViewMemoryGate gate;
	ViewHistory source;
	const ViewHistory other;
	gate.failed(source, request(64 * kMiB, 0, 1h), ViewFailure::PlainView);
	const uint64_t cost = 300 * kMiB;
	CHECK(is(gate.ask(other, request(cost, kGiB, 1h + 5min - 1ns)), ViewStart::Rehearse, ViewDoubt::Failed));
	CHECK(is(gate.ask(other, request(cost, kGiB, 1h + 5min)), ViewStart::Start, ViewDoubt::None));
	CHECK(waitsUntil(gate.ask(other, request(cost, 0, 1h + 1s)), ViewDoubt::LowMemory, 1h + 11s));
	CHECK(is(gate.ask(other, request(96 * kMiB, 0, 1h + 1s)), ViewStart::Rehearse, ViewDoubt::LowMemory));

	// The last failure counts, whichever source it was.
	ViewHistory third;
	gate.failed(third, request(cost, kUnknown, 1h + 4min), ViewFailure::Rehearsal);
	CHECK(is(gate.ask(other, request(cost, kGiB, 1h + 9min - 1ns)), ViewStart::Rehearse, ViewDoubt::Failed));
	CHECK(is(gate.ask(other, request(cost, kGiB, 1h + 9min)), ViewStart::Start, ViewDoubt::None));
}

TEST_CASE("A source that failed is rehearsed until it starts")
{
	ViewMemoryGate gate;
	ViewHistory source;
	const uint64_t cost = 300 * kMiB;
	gate.failed(source, request(cost, kUnknown, 1h), ViewFailure::PlainView);
	gate.failed(source, request(cost, kUnknown, 1h + 10s), ViewFailure::Rehearsal);
	CHECK(is(gate.ask(source, request(cost, kGiB, 9h)), ViewStart::Rehearse, ViewDoubt::Failed));
	// What is short now is said first.
	CHECK(waitsUntil(gate.ask(source, request(cost, 0, 9h)), ViewDoubt::LowMemory, 9h + 10s));

	source.viewStarted();
	CHECK(is(gate.ask(source, request(cost, kGiB, 9h)), ViewStart::Start, ViewDoubt::None));
	gate.failed(source, request(cost, kUnknown, 9h), ViewFailure::PlainView);
	CHECK(waitsUntil(gate.ask(source, request(cost, kUnknown, 9h)), ViewDoubt::Failed, 9h + 10s));
}

TEST_CASE("Another size waits 10 seconds since the last failure")
{
	const uint64_t cost = 300 * kMiB;
	for (const std::optional<uint64_t> room : {std::optional<uint64_t>(), std::optional(kGiB)}) {
		for (const uint64_t other : {cost - 1, cost + 1}) {
			CAPTURE(room.has_value(), other);
			ViewMemoryGate gate;
			ViewHistory source;
			for (int i = 0; i < 4; ++i) {
				gate.failed(source, request(cost, room, 1h), ViewFailure::Rehearsal);
			}
			REQUIRE(gate.ask(source, request(cost, room, 1h + 80s - 1ns)).start == ViewStart::Wait);

			CHECK(waitsUntil(gate.ask(source, request(other, room, 1h)), ViewDoubt::Failed, 1h + 10s));
			CHECK(waitsUntil(gate.ask(source, request(other, room, 1h + 10s - 1ns)), ViewDoubt::Failed,
					 1h + 10s));
			CHECK(is(gate.ask(source, request(other, room, 1h + 10s)), ViewStart::Rehearse,
				 ViewDoubt::Failed));

			// Its own failures double from there.
			gate.failed(source, request(other, room, 2h), ViewFailure::Rehearsal);
			CHECK(is(gate.ask(source, request(other, room, 2h + 10s)), ViewStart::Rehearse,
				 ViewDoubt::Failed));
			gate.failed(source, request(other, room, 2h + 10s), ViewFailure::Rehearsal);
			CHECK(waitsUntil(gate.ask(source, request(other, room, 2h + 20s)), ViewDoubt::Failed,
					 2h + 30s));
		}
	}
}

TEST_CASE("A start of the buffers ends the wait but not the rehearsal")
{
	ViewMemoryGate gate;
	ViewHistory source;
	const uint64_t cost = 300 * kMiB;
	for (int i = 0; i < 4; ++i) {
		gate.failed(source, request(cost, kUnknown, 1h), ViewFailure::Rehearsal);
	}
	REQUIRE(waitsUntil(gate.ask(source, request(cost, kUnknown, 1h)), ViewDoubt::Failed, 1h + 80s));

	source.buffersStarted();
	CHECK(is(gate.ask(source, request(cost, kUnknown, 1h)), ViewStart::Rehearse, ViewDoubt::Failed));
	CHECK(is(gate.ask(source, request(cost, kUnknown, 9h)), ViewStart::Rehearse, ViewDoubt::Failed));
	gate.failed(source, request(cost, kUnknown, 1h), ViewFailure::Rehearsal);
	CHECK(waitsUntil(gate.ask(source, request(cost, kUnknown, 1h)), ViewDoubt::Failed, 1h + 10s));
}

TEST_CASE("Three views that fail after a good rehearsal leave the source to the user")
{
	ViewMemoryGate gate;
	ViewHistory source;
	const uint64_t cost = 300 * kMiB;
	// The size does not matter, and the other failures neither count nor break the row.
	gate.failed(source, request(cost, 0, 1h), ViewFailure::PlainView);
	gate.failed(source, request(cost, 0, 1h), ViewFailure::RehearsedView);
	gate.failed(source, request(cost, 0, 1h), ViewFailure::Rehearsal);
	gate.failed(source, request(cost + 1, 0, 1h), ViewFailure::RehearsedView);
	gate.failed(source, request(cost, 0, 1h), ViewFailure::Rehearsal);
	CHECK(is(gate.ask(source, request(cost, kGiB, 2h)), ViewStart::Rehearse, ViewDoubt::Failed));

	gate.failed(source, request(cost - 1, 0, 2h), ViewFailure::RehearsedView);
	for (const uint64_t any : {kMiB, cost - 1, cost, cost + 1}) {
		CAPTURE(any);
		CHECK(is(gate.ask(source, request(any, kUnknown, 48h)), ViewStart::Wait, ViewDoubt::Failed));
		CHECK(is(gate.ask(source, request(any, 8 * kGiB, 48h)), ViewStart::Wait, ViewDoubt::Failed));
		CHECK(is(gate.ask(source, request(any, 0, 48h)), ViewStart::Wait, ViewDoubt::Failed));
	}
	CHECK(is(gate.ask({}, request(cost, kUnknown, 48h)), ViewStart::Start, ViewDoubt::None));

	SECTION("Buffers")
	{
		source.buffersStarted();
	}
	SECTION("A view that started")
	{
		source.viewStarted();
	}
	CHECK(gate.ask(source, request(cost, kUnknown, 48h)).start != ViewStart::Wait);
	// It has three again.
	gate.failed(source, request(cost, kUnknown, 48h), ViewFailure::RehearsedView);
	gate.failed(source, request(cost, kUnknown, 48h), ViewFailure::RehearsedView);
	CHECK(waitsUntil(gate.ask(source, request(cost, kUnknown, 48h)), ViewDoubt::Failed, 48h + 20s));
	gate.failed(source, request(cost, kUnknown, 48h), ViewFailure::RehearsedView);
	CHECK(is(gate.ask(source, request(cost, kUnknown, 49h)), ViewStart::Wait, ViewDoubt::Failed));
}

TEST_CASE("A running source that changes size keeps its place")
{
	const uint64_t cost = 64 * kMiB;
	for (const bool reported : {false, true}) {
		for (const uint64_t change : {uint64_t{0}, uint64_t{8} << 10}) {
			CAPTURE(reported, change);
			Machine machine({.memory = 200 * kMiB, .reported = reported}, {cost, cost, cost, cost});
			machine.run(30min);
			REQUIRE(machine.running(0));
			REQUIRE(machine.running(1));
			REQUIRE(machine.running(2));
			REQUIRE_FALSE(machine.running(3));

			machine.resize(0, cost + change);
			CHECK(machine.running(0));
			machine.run(8h);
			CHECK(machine.running(0));
			CHECK(machine.running(1));
			CHECK(machine.running(2));
			CHECK_FALSE(machine.running(3));
			// Only the first try of the one left out was not rehearsed.
			CHECK(machine.failedViews(3) <= 1);
		}
	}
}

TEST_CASE("Sources that ran start again with the outputs")
{
	const uint64_t cost = 64 * kMiB;
	Machine machine({.memory = 200 * kMiB}, {cost, cost, cost, cost});
	machine.run(30min);
	machine.restartAllBuffers();
	CHECK(machine.running(0));
	CHECK(machine.running(1));
	CHECK(machine.running(2));
	CHECK_FALSE(machine.running(3));
	// The one that had failed is rehearsed, so this time it loses nothing.
	CHECK(machine.failedViews(3) == 1);
}

TEST_CASE("A small view that always fails does not hold back a large one")
{
	for (const bool reported : {false, true}) {
		CAPTURE(reported);
		Machine machine({.memory = 8 * kGiB, .reported = reported}, {4 * kMiB, 64 * kMiB});
		machine.breakRehearsals(0);
		machine.run(1s);
		CHECK(machine.running(1));
		machine.run(8h);
		CHECK_FALSE(machine.running(0));
		CHECK(machine.running(1));
		CHECK(machine.failedViews(0) == 1);
		// Five tries while the wait grows, then one every five minutes.
		CHECK(machine.failedRehearsals(0) == 99);
	}
}

TEST_CASE("A source that grew past the room comes back at the size it ran with")
{
	const uint64_t cost = viewMemoryCost({2560, 1440}, {2560, 1440});
	Machine machine({.memory = 8 * kGiB, .reported = true}, {cost});
	machine.run(1min);
	REQUIRE(machine.running(0));
	// Other programs leave room for it and not for the reserve.
	machine.setMemory(cost + 20 * kMiB);
	machine.resize(0, viewMemoryCost(kUltraHd, kUltraHd));
	machine.run(1min);
	REQUIRE_FALSE(machine.running(0));

	SECTION("while the buffers go on")
	{
		machine.resize(0, cost);
		CHECK(machine.running(0));
		CHECK(machine.failedViews(0) == 0);
	}
	SECTION("and not once they have stopped")
	{
		machine.restartBuffers(0);
		machine.resize(0, cost);
		machine.run(8h);
		CHECK_FALSE(machine.running(0));
	}
}

TEST_CASE("A restart under an old report of the room starts")
{
	const uint64_t cost = viewMemoryCost({2560, 1440}, {2560, 1440});
	REQUIRE(cost > ViewMemoryGate::kFloor);
	for (const uint64_t left : {uint64_t{0}, 20 * kMiB, 150 * kMiB}) {
		for (const uint64_t next : {cost, cost - kMiB}) {
			CAPTURE(left, next);
			Machine machine({.memory = 8 * kGiB, .reported = true, .lag = 5s}, {cost});
			machine.run(1min);
			REQUIRE(machine.running(0));
			// Something else takes the rest.
			machine.setMemory(cost + left);
			machine.run(1min);
			machine.resize(0, next);
			CHECK(machine.running(0));
			machine.run(8h);
			CHECK(machine.running(0));
			CHECK(machine.failedViews(0) == 0);
		}
	}
}

TEST_CASE("Memory given back ends the wait within 10 seconds")
{
	const uint64_t cost = 64 * kMiB;
	Machine machine({.memory = 0, .reported = true}, {cost});
	machine.run(1h);
	REQUIRE_FALSE(machine.running(0));
	machine.setMemory(8 * kGiB);
	machine.run(10s);
	CHECK(machine.running(0));
}

TEST_CASE("Asking only when told to misses no start")
{
	// Two that failed for an hour. The memory comes back, and the user starts the first.
	const uint64_t cost = 64 * kMiB;
	const auto starts = [&](bool reported, bool patient) {
		Machine machine({.memory = 0, .reported = reported, .patient = patient}, {cost, cost});
		machine.run(1h);
		machine.setMemory(8 * kGiB);
		machine.restartBuffers(0);
		CHECK(machine.running(0));
		machine.run(1h);
		CHECK(machine.running(1));
		return machine.startedAt(1);
	};
	CHECK(starts(false, true) == starts(false, false));
	CHECK(starts(false, true) <= 1h + 5min);
	// With a figure the next look may come up to ten seconds after the room does.
	CHECK(starts(true, false) <= starts(true, true));
	CHECK(starts(true, true) <= 1h + 10s);
}

TEST_CASE("Views that keep failing after a good rehearsal lose little in 8 hours")
{
	for (const bool reported : {false, true}) {
		// How often the source has another size.
		for (const Nanoseconds every : {Nanoseconds(8h), Nanoseconds(10min), Nanoseconds(1s)}) {
			CAPTURE(reported, every.count());
			Machine machine({.memory = 8 * kGiB, .reported = reported}, {64 * kMiB, 300 * kMiB});
			machine.breakViews(0);
			uint64_t cost = 64 * kMiB;
			const auto runFor8h = [&] {
				for (Nanoseconds time{0}; time < 8h; time += every) {
					machine.resize(0, ++cost);
					machine.run(every);
				}
			};
			runFor8h();
			CHECK_FALSE(machine.running(0));
			CHECK(machine.running(1));
			// The first was not rehearsed.
			CHECK(machine.failedViews(0) == 4);
			// The user gets another round out of it.
			machine.restartBuffers(0);
			runFor8h();
			CHECK(machine.failedViews(0) == 7);
		}
	}
}

TEST_CASE("A source that changes size every second is tried every 10 seconds")
{
	for (const bool reported : {false, true}) {
		CAPTURE(reported);
		Machine machine({.memory = 8 * kGiB, .reported = reported}, {64 * kMiB});
		machine.breakRehearsals(0);
		for (uint64_t i = 0; i < 3600; ++i) {
			machine.resize(0, 64 * kMiB + i);
			machine.run(1s);
		}
		CHECK(machine.failedViews(0) == 1);
		CHECK(machine.failedRehearsals(0) == 359);
	}
}

TEST_CASE("A failure of the morning is forgotten by the afternoon")
{
	const uint64_t cost = 64 * kMiB;
	Machine machine({.memory = 0}, {cost, cost});
	machine.run(1h);
	machine.setMemory(kGiB);
	machine.run(6h);
	REQUIRE(machine.running(0));
	REQUIRE(machine.running(1));
	const int rehearsals = machine.failedRehearsals(0);
	const int views = machine.failedViews(0);

	// Its next failure is a first one again, not rehearsed and with the shortest wait.
	machine.setMemory(0);
	machine.resize(0, cost);
	CHECK(machine.failedViews(0) == views + 1);
	machine.run(10s);
	CHECK(machine.failedRehearsals(0) == rehearsals);
	machine.run(1s);
	CHECK(machine.failedRehearsals(0) == rehearsals + 1);
}

TEST_CASE("A source that restarts every second does not hide the room from another")
{
	const uint64_t cost = 64 * kMiB;
	Machine machine({.memory = 464 * kMiB, .reported = true}, {cost, 320 * kMiB});
	machine.run(1s);
	REQUIRE(machine.running(0));
	REQUIRE_FALSE(machine.running(1));
	for (int i = 0; i < 60; ++i) {
		machine.resize(0, cost);
		machine.run(1s);
	}
	REQUIRE_FALSE(machine.running(1));
	machine.setMemory(8 * kGiB);
	machine.resize(0, cost);
	machine.run(1s);
	CHECK(machine.running(1));
}
