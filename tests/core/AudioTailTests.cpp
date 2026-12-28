// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioTail.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>

using namespace std::chrono_literals;
using tapeloop::AudioReach;
using tapeloop::audioTailOver;
using tapeloop::kAudioTailLimit;
using tapeloop::Nanoseconds;

namespace {

constexpr Nanoseconds kAsked = 100s;
constexpr Nanoseconds kEnd = 99'990ms;

} // namespace

TEST_CASE("A replay waits for its last sound until the audio passes its last picture")
{
	CHECK_FALSE(audioTailOver({kEnd - 1ns, true}, kEnd, kAsked, kAsked));
	CHECK(audioTailOver({kEnd, true}, kEnd, kAsked, kAsked));
	CHECK(audioTailOver({kEnd + 20ms, true}, kEnd, kAsked, kAsked));
}

TEST_CASE("A replay does not wait for its last sound when no more audio can come")
{
	CHECK(audioTailOver({kEnd - 1s, false}, kEnd, kAsked, kAsked));
	CHECK(audioTailOver({}, kEnd, kAsked, kAsked));
}

TEST_CASE("A replay waits for its last sound for a limited time")
{
	const AudioReach none{Nanoseconds::min(), true};
	CHECK_FALSE(audioTailOver(none, kEnd, kAsked, kAsked));
	CHECK_FALSE(audioTailOver(none, kEnd, kAsked, kAsked + kAudioTailLimit - 1ns));
	CHECK(audioTailOver(none, kEnd, kAsked, kAsked + kAudioTailLimit));
	CHECK(audioTailOver(none, kEnd, kAsked, Nanoseconds::max()));
	CHECK(audioTailOver(none, kEnd, kAsked, kAsked - 1ns));
}
