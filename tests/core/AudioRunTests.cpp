// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioRun.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <limits>

using tapeloop::AudioCodec;
using tapeloop::AudioFormat;
using tapeloop::AudioRun;
using tapeloop::framesToTime;
using tapeloop::Nanoseconds;

namespace {

constexpr Nanoseconds kStart{5'000'000'000};
constexpr int64_t kInt64Max = std::numeric_limits<int64_t>::max();
constexpr int64_t kInt64Min = std::numeric_limits<int64_t>::min();

AudioRun runAt(uint32_t sampleRate, Nanoseconds start)
{
	return {AudioCodec::AacLc, AudioFormat{sampleRate, 2, 2}, {}, start};
}

} // namespace

TEST_CASE("The samples of an audio run play from its start")
{
	const AudioRun at48 = runAt(48000, kStart);
	CHECK(at48.timeOf(0) == kStart);
	CHECK(at48.timeOf(480) == kStart + Nanoseconds{10'000'000});
	CHECK(at48.timeOf(1024) == kStart + Nanoseconds{21'333'333});

	// 23219954.648...
	const AudioRun at44 = runAt(44100, kStart);
	CHECK(at44.timeOf(1024) == kStart + Nanoseconds{23'219'954});
	CHECK(at44.timeOf(int64_t{44100} * 24 * 60 * 60) == kStart + Nanoseconds{86'400'000'000'000});
}

TEST_CASE("The priming of an audio run ends where the run starts")
{
	CHECK(runAt(48000, kStart).timeOf(-1024) == kStart - Nanoseconds{21'333'333});
	CHECK(runAt(44100, kStart).timeOf(-1024) == kStart - Nanoseconds{23'219'954});
	CHECK(runAt(44100, kStart).timeOf(-1024) + framesToTime(1024, 44100) == kStart);
	CHECK(runAt(48000, Nanoseconds{0}).timeOf(-48000) == Nanoseconds{-1'000'000'000});
}

TEST_CASE("The times of an audio run never overflow")
{
	CHECK(runAt(48000, Nanoseconds::max()).timeOf(1024) == Nanoseconds::max());
	CHECK(runAt(48000, Nanoseconds::min()).timeOf(-1024) == Nanoseconds::min());
	CHECK(runAt(1, Nanoseconds{0}).timeOf(kInt64Max) == Nanoseconds::max());
	CHECK(runAt(1, Nanoseconds{0}).timeOf(kInt64Min) == -Nanoseconds::max());
	CHECK(runAt(1, Nanoseconds::min()).timeOf(kInt64Max) == Nanoseconds{-1});

	CHECK(runAt(0, kStart).timeOf(1024) == kStart);
	CHECK(runAt(0, kStart).timeOf(-1024) == kStart);
}
