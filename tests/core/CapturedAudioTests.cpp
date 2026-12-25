// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/CapturedAudio.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <limits>
#include <type_traits>

using tapeloop::AudioFormat;
using tapeloop::CapturedAudio;
using tapeloop::framesToTime;
using tapeloop::layoutChannels;
using tapeloop::Nanoseconds;

namespace {

constexpr AudioFormat kStereo{48000, 2, 2};
constexpr uint32_t kUint32Max = std::numeric_limits<uint32_t>::max();
constexpr uint64_t kUint64Max = std::numeric_limits<uint64_t>::max();

CapturedAudio capturedPacket()
{
	CapturedAudio packet;
	packet.format = kStereo;
	packet.frames = 480;
	packet.rawTime = 5'000'000'000;
	packet.arrival = Nanoseconds{5'010'000'000};
	return packet;
}

} // namespace

TEST_CASE("The layouts of OBS have the channels libobs gives them")
{
	CHECK(layoutChannels(1) == 1);
	CHECK(layoutChannels(2) == 2);
	CHECK(layoutChannels(3) == 3);
	CHECK(layoutChannels(4) == 4);
	CHECK(layoutChannels(5) == 5);
	CHECK(layoutChannels(6) == 6);
	CHECK(layoutChannels(8) == 8);

	CHECK(layoutChannels(0) == 0);
	CHECK(layoutChannels(7) == 0);
	CHECK(layoutChannels(9) == 0);
	CHECK(layoutChannels(kUint32Max) == 0);
}

TEST_CASE("An audio format needs a rate and a known layout with its channels")
{
	CHECK(kStereo.valid());
	CHECK(AudioFormat{44100, 1, 1}.valid());
	CHECK(AudioFormat{48000, 8, 8}.valid());

	CHECK_FALSE(AudioFormat{}.valid());
	CHECK_FALSE(AudioFormat{0, 2, 2}.valid());
	CHECK_FALSE(AudioFormat{48000, 1, 2}.valid());
	CHECK_FALSE(AudioFormat{48000, 2, 1}.valid());
	CHECK_FALSE(AudioFormat{48000, 0, 0}.valid());
	CHECK_FALSE(AudioFormat{48000, 2, 0}.valid());
	CHECK_FALSE(AudioFormat{48000, 0, 7}.valid());
	CHECK_FALSE(AudioFormat{48000, 7, 7}.valid());

	CHECK(AudioFormat{0x7fff'ffff, 2, 2}.valid());
	CHECK_FALSE(AudioFormat{0x8000'0000, 2, 2}.valid());
}

TEST_CASE("Audio formats differ by rate, channels and layout")
{
	CHECK(kStereo == AudioFormat{48000, 2, 2});
	CHECK(kStereo != AudioFormat{44100, 2, 2});
	CHECK(kStereo != AudioFormat{48000, 1, 2});
	CHECK(kStereo != AudioFormat{48000, 2, 1});
}

TEST_CASE("A captured packet needs a format, frames and a clock that can be read")
{
	CHECK(capturedPacket().valid());
	CHECK_FALSE(CapturedAudio{}.valid());

	CapturedAudio noFormat = capturedPacket();
	noFormat.format.sampleRate = 0;
	CHECK_FALSE(noFormat.valid());

	CapturedAudio noFrames = capturedPacket();
	noFrames.frames = 0;
	CHECK_FALSE(noFrames.valid());

	CapturedAudio arrival = capturedPacket();
	arrival.arrival = Nanoseconds{0};
	CHECK(arrival.valid());
	arrival.arrival = Nanoseconds{-1};
	CHECK_FALSE(arrival.valid());
}

TEST_CASE("A captured packet can have any timestamp, offset and length")
{
	CapturedAudio packet = capturedPacket();
	packet.rawTime = 0;
	packet.syncOffset = Nanoseconds::min();
	packet.frames = 1;
	CHECK(packet.valid());

	packet.rawTime = kUint64Max;
	packet.syncOffset = Nanoseconds::max();
	packet.frames = kUint32Max;
	packet.arrival = Nanoseconds::max();
	CHECK(packet.valid());
}

TEST_CASE("A captured packet can be copied from the callback as plain data")
{
	STATIC_REQUIRE(std::is_trivially_copyable_v<CapturedAudio>);
	STATIC_REQUIRE(std::is_trivially_copyable_v<tapeloop::TimedAudio>);
}

TEST_CASE("Frames convert to time rounded down")
{
	CHECK(framesToTime(0, 48000) == Nanoseconds{0});
	CHECK(framesToTime(480, 48000) == Nanoseconds{10'000'000});
	CHECK(framesToTime(48000, 48000) == Nanoseconds{1'000'000'000});
	// 23219954.648... and 20833.33...
	CHECK(framesToTime(1024, 44100) == Nanoseconds{23'219'954});
	CHECK(framesToTime(1, 48000) == Nanoseconds{20'833});
	CHECK(framesToTime(44100 + 1024, 44100) == Nanoseconds{1'023'219'954});
}

TEST_CASE("The frames of a whole day convert without drift")
{
	constexpr uint64_t kSeconds = 24 * 60 * 60;
	CHECK(framesToTime(kSeconds * 44100, 44100) == Nanoseconds{86'400'000'000'000});
	CHECK(framesToTime(kSeconds * 44100 + 1, 44100) == Nanoseconds{86'400'000'022'675});
}

TEST_CASE("Frames convert to time without overflowing")
{
	CHECK(framesToTime(480, 0) == Nanoseconds{0});
	CHECK(framesToTime(kUint64Max, 0) == Nanoseconds{0});

	CHECK(framesToTime(kUint32Max, 1) == Nanoseconds{4'294'967'295'000'000'000});
	CHECK(framesToTime(kUint32Max - uint64_t{1}, kUint32Max) == Nanoseconds{999'999'999});

	// The longest time in int64 nanoseconds is 9223372036.854775807 s.
	CHECK(framesToTime(9'223'372'036, 1) == Nanoseconds{9'223'372'036'000'000'000});
	CHECK(framesToTime(9'223'372'037, 1) == Nanoseconds::max());
	CHECK(framesToTime(92'233'720'368, 10) == Nanoseconds{9'223'372'036'800'000'000});
	CHECK(framesToTime(92'233'720'369, 10) == Nanoseconds::max());
	CHECK(framesToTime(kUint64Max, 1) == Nanoseconds::max());
	CHECK(framesToTime(kUint64Max, 48000) == Nanoseconds::max());
}
