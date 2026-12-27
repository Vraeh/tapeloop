// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/BufferBudget.hpp"
#include "core/EncoderPolicy.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::audioByteNeed;
using tapeloop::budgetBesideAudio;
using tapeloop::budgetBesidePlayback;
using tapeloop::bufferBudget;
using tapeloop::shareBudget;

namespace {

constexpr uint64_t kMiB = uint64_t{1} << 20;
constexpr uint64_t kGiB = uint64_t{1} << 30;

} // namespace

TEST_CASE("the buffers get a quarter of the computer's memory unless set")
{
	CHECK(tapeloop::automaticBufferBudget(32 * kGiB) == 8 * kGiB);
	CHECK(bufferBudget(0, 16 * kGiB) == 4 * kGiB);
	CHECK(bufferBudget(-5, 16 * kGiB) == 4 * kGiB);
	CHECK(bufferBudget(6144, 16 * kGiB) == 6 * kGiB);
	// Unknown memory sets no limit until one is set.
	CHECK(bufferBudget(0, 0) == std::numeric_limits<uint64_t>::max());
	CHECK(bufferBudget(512, 0) == 512 * kMiB);
	CHECK(bufferBudget(std::numeric_limits<int64_t>::max(), 0) == (std::numeric_limits<uint64_t>::max() >> 20)
									      << 20);
}

TEST_CASE("what playing a replay may hold leaves the buffers the rest of the budget, at least half")
{
	const uint64_t unlimited = std::numeric_limits<uint64_t>::max();
	CHECK(budgetBesidePlayback(256 * kMiB, 0) == 256 * kMiB);
	CHECK(budgetBesidePlayback(256 * kMiB, 70 * kMiB) == 186 * kMiB);
	CHECK(budgetBesidePlayback(256 * kMiB, 128 * kMiB) == 128 * kMiB);
	// A replay from another computer may have GOPs of any size.
	CHECK(budgetBesidePlayback(256 * kMiB, 128 * kMiB + 1) == 128 * kMiB);
	CHECK(budgetBesidePlayback(256 * kMiB, uint64_t{1} << 40) == 128 * kMiB);
	CHECK(budgetBesidePlayback(256 * kMiB, unlimited) == 128 * kMiB);
	// Without a limit there is none to take from.
	CHECK(budgetBesidePlayback(unlimited, 70 * kMiB) == unlimited);
}

TEST_CASE("the audio of replays needs its bitrate for the longest buffer, with the margin of video")
{
	CHECK(audioByteNeed(192, 60s) == 2'160'000);
	CHECK(audioByteNeed(192, 300s) == 10'800'000);
	CHECK(audioByteNeed(1, 1s) == 188);
	CHECK(audioByteNeed(768, 60s) == 4 * audioByteNeed(192, 60s));
	CHECK(audioByteNeed(192, 60s) == tapeloop::replayByteBudget(192, 60s));
	// No source is chosen for it, or nothing is buffered.
	CHECK(audioByteNeed(0, 300s) == 0);
	CHECK(audioByteNeed(-1, 300s) == 0);
	CHECK(audioByteNeed(192, 0s) == 0);
	CHECK(audioByteNeed(192, -5s) == 0);
	CHECK(audioByteNeed(std::numeric_limits<int64_t>::max(), 1s) ==
	      tapeloop::replayByteBudget(std::numeric_limits<int64_t>::max(), 1s));
}

TEST_CASE("audio takes what it needs off the budget before the buffers share it")
{
	const uint64_t unlimited = std::numeric_limits<uint64_t>::max();
	CHECK(budgetBesideAudio(256 * kMiB, 0) == 256 * kMiB);
	CHECK(budgetBesideAudio(256 * kMiB, 10 * kMiB) == 246 * kMiB);
	CHECK(budgetBesideAudio(256 * kMiB, 200 * kMiB) == 56 * kMiB);
	// Nothing is left of one it needs whole.
	CHECK(budgetBesideAudio(10 * kMiB, 10 * kMiB) == 0);
	CHECK(budgetBesideAudio(10 * kMiB, 10 * kMiB + 1) == 0);
	CHECK(budgetBesideAudio(10 * kMiB, unlimited) == 0);
	CHECK(budgetBesideAudio(0, 0) == 0);
	// Without a limit there is none to take from.
	CHECK(budgetBesideAudio(unlimited, 10 * kMiB) == unlimited);
	CHECK(budgetBesideAudio(unlimited, unlimited) == unlimited);

	// The buffers and the audio together stay within the budget.
	const std::vector<size_t> needs = {300 * kMiB, 100 * kMiB};
	const uint64_t audio = audioByteNeed(192, 300s);
	CHECK(shareBudget(needs, budgetBesideAudio(400 * kMiB + audio, audio)) == needs);
	const std::vector<size_t> shares = shareBudget(needs, budgetBesideAudio(400 * kMiB, audio));
	CHECK(shares[0] < needs[0]);
	CHECK(shares[1] < needs[1]);
	CHECK(shares[0] + shares[1] + audio <= 400 * kMiB);
	CHECK(shareBudget(needs, budgetBesideAudio(audio - 1, audio)) == std::vector<size_t>{0, 0});
}

TEST_CASE("a budget above half of the computer's memory is not safe")
{
	CHECK_FALSE(tapeloop::budgetAboveSafeShare(8 * kGiB, 16 * kGiB));
	CHECK(tapeloop::budgetAboveSafeShare(8 * kGiB + 1, 16 * kGiB));
	CHECK_FALSE(tapeloop::budgetAboveSafeShare(4 * kGiB, 0));
}

TEST_CASE("buffers that need more than the budget share it in proportion")
{
	const std::vector<size_t> needs = {300 * kMiB, 100 * kMiB, 600 * kMiB};
	// Within the budget, each holds all it needs.
	CHECK(shareBudget(needs, 1000 * kMiB) == needs);
	CHECK(shareBudget(needs, 2000 * kMiB) == needs);
	// Over it, each holds the same part of its need, and together no more than it.
	const std::vector<size_t> half = shareBudget(needs, 500 * kMiB);
	CHECK(half == std::vector<size_t>{150 * kMiB, 50 * kMiB, 300 * kMiB});
	const std::vector<size_t> odd = shareBudget(needs, 333);
	CHECK(std::accumulate(odd.begin(), odd.end(), uint64_t{0}) <= 333);
	CHECK(odd[2] > odd[0]);
	CHECK(shareBudget(needs, 0) == std::vector<size_t>{0, 0, 0});
	CHECK(shareBudget({}, 0).empty());
	// Needs that pass 64 bits together share the budget all the same.
	const size_t most = std::numeric_limits<size_t>::max();
	const std::vector<size_t> huge = shareBudget(std::vector<size_t>{most, most}, 4 * kGiB);
	CHECK(huge[0] == huge[1]);
	CHECK(huge[0] <= 2 * kGiB);
}
