// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "AllocationCounter.hpp"
#include "LogCounter.hpp"
#include "ObsFixture.hpp"

#include <catch2/catch_test_macros.hpp>
#include <util/base.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::test::AllocationCounter;
using tapeloop::test::LogCounter;
using tapeloop::test::waitFor;

namespace {

// Static, as the handler of the counters goes on using them when a test is over.
std::atomic<int> passedOn{0};
std::atomic<int> passedToOther{0};

void countQuietly(int, const char *, va_list, void *param) noexcept
{
	++*static_cast<std::atomic<int> *>(param);
}

class QuietLog {
public:
	QuietLog()
	{
		passedOn = 0;
		passedToOther = 0;
		base_get_log_handler(&previous_, &previousParam_);
		base_set_log_handler(countQuietly, &passedOn);
	}
	~QuietLog() { base_set_log_handler(previous_, previousParam_); }
	QuietLog(const QuietLog &) = delete;
	QuietLog &operator=(const QuietLog &) = delete;

private:
	log_handler_t previous_ = nullptr;
	void *previousParam_ = nullptr;
};

} // namespace

TEST_CASE("log counters come and go while other threads log", "[obs][log]")
{
	const QuietLog quiet;
	std::atomic<bool> stop{false};
	std::atomic<int> logged{0};
	std::atomic<int> counted{0};
	std::array<std::thread, 2> threads;
	for (std::thread &thread : threads) {
		thread = std::thread([&] {
			while (!stop) {
				blog(LOG_INFO, "a line");
				++logged;
			}
		});
	}
	const auto start = std::chrono::steady_clock::now();
	const auto elapsed = [start] {
		return std::chrono::steady_clock::now() - start;
	};
	while (elapsed() < 500ms || (counted == 0 && elapsed() < 10s)) {
		// So that the counters replace a handler each time.
		base_set_log_handler(countQuietly, &passedOn);
		const LogCounter older("line", [&counted] { ++counted; });
		const LogCounter newer("line", [&counted] { ++counted; });
	}
	stop = true;
	for (std::thread &thread : threads) {
		thread.join();
	}
	CHECK(counted > 0);
	CHECK(passedOn == logged);
}

TEST_CASE("a log counter that leaves waits for the call inside it and takes no other", "[obs][log]")
{
	const QuietLog quiet;
	struct {
		std::atomic<int> calls{0};
		std::atomic<bool> release{false};
		std::atomic<bool> gone{false};
	} state;
	std::optional<LogCounter> counter;
	counter.emplace("line", [&state] {
		if (++state.calls == 1) {
			waitFor([&state] { return state.release.load(); }, 10s);
		}
	});
	std::thread logs([] { blog(LOG_INFO, "a line"); });
	const bool entered = waitFor([&state] { return state.calls != 0; }, 10s);
	std::thread leaves([&] {
		counter.reset();
		state.gone = true;
	});
	// Lines are counted until the other thread gets to destroy the counter.
	int others = 0;
	const bool takesNoOther = waitFor(
		[&] {
			const int before = state.calls;
			blog(LOG_INFO, "another line");
			++others;
			return state.calls == before;
		},
		10s);
	const bool goneEarly = waitFor([&state] { return state.gone.load(); }, 100ms);
	state.release = true;
	logs.join();
	leaves.join();
	CHECK(entered);
	CHECK(takesNoOther);
	CHECK_FALSE(goneEarly);
	CHECK(passedOn == 1 + others);
}

TEST_CASE("log counters can leave in any order", "[obs][log]")
{
	const QuietLog quiet;
	std::optional<LogCounter> older(std::in_place, "line");
	const LogCounter newer("line");
	blog(LOG_INFO, "a line of %d", 3);
	CHECK(older->lastLine() == "a line of 3");
	older.reset();
	blog(LOG_INFO, "a line");
	CHECK(newer.lines == 2);
	CHECK(passedOn == 2);
}

TEST_CASE("log counters that overlap each count a line that is passed on once", "[obs][log]")
{
	const QuietLog quiet;
	std::vector<int> actions;
	actions.reserve(8);
	const LogCounter older("line", [&actions] { actions.push_back(1); });
	{
		// Its action logs too.
		const LogCounter newer("a line of", [&actions] {
			actions.push_back(2);
			blog(LOG_INFO, "a line from the action");
		});
		const AllocationCounter allocations;
		blog(LOG_WARNING, "a line of %d", 3);
		CHECK(allocations.count() == 0);
		CHECK(newer.lines == 1);
		CHECK(newer.level == LOG_WARNING);
		CHECK(newer.lastLine() == "a line of 3");
	}
	CHECK(older.lines == 2);
	CHECK(older.lastHolds("from the action"));
	CHECK(actions == std::vector{1, 2, 1});
	blog(LOG_INFO, "something else");
	CHECK(older.lines == 2);
	CHECK(passedOn == 3);
}

TEST_CASE("a log counter passes lines on to the handler set since the last one", "[obs][log]")
{
	const QuietLog quiet;
	{
		const LogCounter before("line");
		blog(LOG_INFO, "a line");
	}
	base_set_log_handler(countQuietly, &passedToOther);
	const LogCounter counter("line");
	blog(LOG_INFO, "a line");
	CHECK(counter.lines == 1);
	CHECK(passedOn == 1);
	CHECK(passedToOther == 1);
}
