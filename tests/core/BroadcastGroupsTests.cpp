// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/BroadcastGroups.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using tapeloop::broadcastComparisons;
using tapeloop::FoundReplay;
using tapeloop::Replay;
using tapeloop::replaysByBroadcast;
using tapeloop::ReplayLibrary;

namespace {

constexpr int64_t kSecond = 1'000'000'000;

uint64_t add(ReplayLibrary &library, std::string broadcast, int64_t seconds, std::vector<std::string> tags = {})
{
	FoundReplay found;
	found.intact = true;
	found.id = tapeloop::newReplayId();
	found.capturedAtUtc = seconds * kSecond;
	found.broadcast = std::move(broadcast);
	found.tags = std::move(tags);
	return library.addFound(found);
}

std::vector<uint64_t> grouped(const ReplayLibrary &library, std::string_view tag = {})
{
	std::vector<uint64_t> ids;
	for (const Replay *replay : replaysByBroadcast(library, tag)) {
		ids.push_back(replay->id);
	}
	return ids;
}

} // namespace

TEST_CASE("replaysByBroadcast puts the broadcast with the newest replay first, newest first within each")
{
	ReplayLibrary library;
	CHECK(replaysByBroadcast(library).empty());

	// Captured in turns, and found in another order than they were captured.
	const uint64_t copa30 = add(library, "Copa", 30, {"goal"});
	const uint64_t liga10 = add(library, "Liga", 10, {"goal"});
	const uint64_t liga60 = add(library, "Liga", 60);
	const uint64_t unnamed40 = add(library, "", 40, {"goal"});
	const uint64_t copa50 = add(library, "Copa", 50);
	const uint64_t liga20 = add(library, "Liga", 20, {"goal"});
	const uint64_t other45 = add(library, "liga", 45);

	CHECK(grouped(library) == std::vector<uint64_t>{liga60, liga20, liga10, copa50, copa30, other45, unnamed40});
	// With a tag, the newest replay is the newest of those that carry it.
	CHECK(grouped(library, "goal") == std::vector<uint64_t>{unnamed40, copa30, liga20, liga10});
	CHECK(grouped(library, "foul").empty());
}

TEST_CASE("replaysByBroadcast keeps the library's order between replays captured at the same time")
{
	ReplayLibrary library;
	const uint64_t liga1 = add(library, "Liga", 10);
	const uint64_t copa1 = add(library, "Copa", 10);
	const uint64_t liga2 = add(library, "Liga", 10);
	const uint64_t copa2 = add(library, "Copa", 10);

	REQUIRE(library.list() == std::vector<uint64_t>{copa2, liga2, copa1, liga1});
	CHECK(grouped(library) == std::vector<uint64_t>{copa2, copa1, liga2, liga1});
}

TEST_CASE("replaysByBroadcast looks each replay's broadcast up once")
{
	ReplayLibrary library;
	SECTION("a broadcast per replay")
	{
		constexpr size_t kReplays = 10'000;
		std::vector<uint64_t> newestFirst(kReplays);
		for (size_t i = 0; i < kReplays; ++i) {
			newestFirst[kReplays - 1 - i] =
				add(library, "Broadcast " + std::to_string(i), static_cast<int64_t>(i));
		}
		const size_t before = broadcastComparisons();
		CHECK(grouped(library) == newestFirst);
		CHECK(broadcastComparisons() - before <= kReplays * 10);
	}
	SECTION("one broadcast")
	{
		constexpr size_t kReplays = 1'000;
		for (size_t i = 0; i < kReplays; ++i) {
			add(library, "Liga", static_cast<int64_t>(i));
		}
		const size_t before = broadcastComparisons();
		CHECK(grouped(library) == library.list());
		// Each replay after the first is compared with the broadcast it belongs to: a
		// count that missed them would bound nothing.
		CHECK(broadcastComparisons() - before >= kReplays - 1);
		CHECK(broadcastComparisons() - before <= kReplays * 10);
	}
}
