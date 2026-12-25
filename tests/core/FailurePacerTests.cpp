// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/FailurePacer.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>

using tapeloop::CountedFailurePacer;
using tapeloop::FailurePacer;
using tapeloop::Nanoseconds;
using namespace std::chrono_literals;

TEST_CASE("A failure that repeats is said at once, then at most once a minute")
{
	FailurePacer pacer;
	const Nanoseconds start = 5s;
	CHECK(pacer.fail(start) == std::optional<uint64_t>{0});
	// Every frame of the next minute stays unsaid.
	for (int frame = 1; frame < 3600; ++frame) {
		REQUIRE_FALSE(pacer.fail(start + frame * 16666667ns).has_value());
	}
	CHECK(pacer.fail(start + 59s).has_value() == false);
	// The next line counts the failures left unsaid.
	CHECK(pacer.fail(start + 60s) == std::optional<uint64_t>{3600});
	CHECK_FALSE(pacer.fail(start + 61s).has_value());
	// One that comes back after a quiet while is said at once.
	CHECK(pacer.fail(start + 10min) == std::optional<uint64_t>{1});
	CHECK(pacer.fail(start + 20min) == std::optional<uint64_t>{0});
}

TEST_CASE("A failure is said again when the clock goes back")
{
	FailurePacer pacer(1s);
	CHECK(pacer.fail(10s) == std::optional<uint64_t>{0});
	CHECK_FALSE(pacer.fail(10s + 500ms).has_value());
	CHECK(pacer.fail(2s) == std::optional<uint64_t>{1});
	CHECK_FALSE(pacer.fail(2s + 999ms).has_value());
	CHECK(pacer.fail(3s) == std::optional<uint64_t>{1});
}

TEST_CASE("A failure paced over no interval is always said")
{
	FailurePacer pacer(0ns);
	CHECK(pacer.fail(1s) == std::optional<uint64_t>{0});
	CHECK(pacer.fail(1s) == std::optional<uint64_t>{0});
	CHECK(pacer.fail(Nanoseconds{std::numeric_limits<int64_t>::min()}) == std::optional<uint64_t>{0});
}

TEST_CASE("A count of failures is said when it goes up, not while it stays")
{
	CountedFailurePacer pacer;
	CHECK_FALSE(pacer.read(0, 5s).has_value());
	CHECK(pacer.read(1, 6s) == std::optional<uint64_t>{0});
	// The failure was said; that its count is still there minutes later is not another one.
	for (int second = 7; second < 600; ++second) {
		REQUIRE_FALSE(pacer.read(1, std::chrono::seconds{second}).has_value());
	}
	CHECK(pacer.read(2, 600s) == std::optional<uint64_t>{0});
}

TEST_CASE("A count of failures that starts over says only what comes after")
{
	CountedFailurePacer pacer;
	CHECK(pacer.read(3, 0s) == std::optional<uint64_t>{2});
	CHECK_FALSE(pacer.read(0, 5min).has_value());
	CHECK(pacer.read(4, 10min) == std::optional<uint64_t>{3});
	// Emptied and failed again between two reads.
	CHECK(pacer.read(1, 20min) == std::optional<uint64_t>{0});
}

TEST_CASE("A count of failures says how many went unsaid within the minute")
{
	CountedFailurePacer pacer;
	CHECK(pacer.read(1, 0s) == std::optional<uint64_t>{0});
	CHECK_FALSE(pacer.read(2, 25s).has_value());
	CHECK_FALSE(pacer.read(4, 50s).has_value());
	CHECK_FALSE(pacer.read(4, 70s).has_value());
	CHECK(pacer.read(5, 75s) == std::optional<uint64_t>{3});
}
