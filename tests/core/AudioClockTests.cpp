// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioClock.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <type_traits>

using namespace std::chrono_literals;
using tapeloop::AudioClock;
using tapeloop::CapturedAudio;
using tapeloop::framesToTime;
using tapeloop::Nanoseconds;
using tapeloop::TimedAudio;

namespace {

constexpr Nanoseconds kStart = 100s;
constexpr Nanoseconds kDelay = 15ms;
constexpr Nanoseconds kLength = 10ms;
// A source that counts from somewhere else, an hour ahead of the OBS clock.
constexpr Nanoseconds kFarAhead = 3600s;

// Sends packets of 480 frames at 48 kHz, 10 ms each, that arrive 15 ms after their time.
class Sender {
public:
	explicit Sender(Nanoseconds ahead = 0ns) : ahead_(ahead) {}

	// Time without packets, or a step back when negative.
	void skip(Nanoseconds time) { now_ += time; }
	// Moves the source's own clock and not the arrivals.
	void moveSourceClock(Nanoseconds by) { ahead_ += by; }

	TimedAudio send(Nanoseconds offset = 0ns)
	{
		CapturedAudio packet;
		packet.format = {48000, 2, 2};
		packet.frames = 480;
		packet.rawTime = static_cast<uint64_t>((now_ + ahead_).count());
		packet.arrival = now_ + delay;
		packet.syncOffset = offset;
		now_ += kLength;
		const std::optional<TimedAudio> timed = clock_.place(packet);
		REQUIRE(timed);
		CHECK(timed->frames == packet.frames);
		CHECK(timed->rawTime == packet.rawTime);
		return *timed;
	}

	Nanoseconds delay = kDelay;

private:
	AudioClock clock_;
	Nanoseconds now_ = kStart;
	Nanoseconds ahead_;
};

CapturedAudio packetAt(uint64_t rawTime, Nanoseconds arrival, Nanoseconds offset = 0ns)
{
	CapturedAudio packet;
	packet.format = {48000, 2, 2};
	packet.frames = 480;
	packet.rawTime = rawTime;
	packet.arrival = arrival;
	packet.syncOffset = offset;
	return packet;
}

uint64_t raw(Nanoseconds time)
{
	return static_cast<uint64_t>(time.count());
}

} // namespace

TEST_CASE("Audio stamped within two seconds of the OBS clock keeps its time")
{
	const Nanoseconds from = GENERATE(as<Nanoseconds>{}, 0ns, -15ms, 1999ms, -1'999'999'999ns, 1'999'999'999ns);
	AudioClock clock;
	const auto timed = clock.place(packetAt(raw(kStart + from), kStart));
	REQUIRE(timed);
	CHECK(timed->time == kStart + from);
	CHECK(timed->discontinuity);
}

TEST_CASE("Audio stamped two seconds or more from the OBS clock starts at its arrival")
{
	const Nanoseconds from = GENERATE(as<Nanoseconds>{}, -2s, 2s, -90s, 3600s);
	AudioClock clock;
	const auto timed = clock.place(packetAt(raw(kStart + from), kStart));
	REQUIRE(timed);
	CHECK(timed->time == kStart);
	CHECK(timed->rawTime == raw(kStart + from));
	CHECK(timed->discontinuity);
}

TEST_CASE("The correction of a source on another clock is that of its first packet")
{
	Sender sender(kFarAhead);
	CHECK(sender.send().time == kStart + kDelay);
	sender.delay = 40ms;
	CHECK(sender.send().time == kStart + kDelay + kLength);

	// Also for a packet that is not appended.
	sender.skip(500ms);
	const TimedAudio later = sender.send();
	CHECK(later.time == kStart + kDelay + 2 * kLength + 500ms);
	CHECK(later.discontinuity);
}

TEST_CASE("A source on another clock starts again at its arrival after a jump over two seconds")
{
	const Nanoseconds jump = GENERATE(as<Nanoseconds>{}, 2'000'000'001ns, -2'000'000'001ns, 7200s, -1800s);
	Sender sender(kFarAhead);
	sender.send();
	sender.moveSourceClock(jump);
	sender.delay = 25ms;

	const TimedAudio jumped = sender.send();
	CHECK(jumped.time == kStart + kLength + 25ms);
	CHECK(jumped.discontinuity);

	sender.delay = kDelay;
	const TimedAudio next = sender.send();
	CHECK(next.time == jumped.time + kLength);
	CHECK_FALSE(next.discontinuity);
}

TEST_CASE("A jump of exactly two seconds keeps the correction")
{
	const Nanoseconds jump = GENERATE(as<Nanoseconds>{}, 2s, -2s);
	Sender sender(kFarAhead);
	sender.send();
	sender.send();
	sender.moveSourceClock(jump);
	const TimedAudio timed = sender.send();
	CHECK(timed.time == kStart + kDelay + 2 * kLength + jump);
	CHECK(timed.discontinuity);
}

TEST_CASE("A source that comes to the OBS clock loses its correction")
{
	Sender sender(kFarAhead);
	sender.send();
	sender.moveSourceClock(-kFarAhead);
	sender.skip(500ms);
	const TimedAudio own = sender.send();
	CHECK(own.time == kStart + kLength + 500ms);
	CHECK(own.discontinuity);
}

TEST_CASE("A packet less than 70 ms off continues the audio before it")
{
	const Nanoseconds ahead = GENERATE(as<Nanoseconds>{}, 0ns, kFarAhead);
	const Nanoseconds off = GENERATE(as<Nanoseconds>{}, 1ns, -1ns, 69'999'999ns, -69'999'999ns);
	Sender sender(ahead);
	sender.send();
	const TimedAudio before = sender.send();
	sender.moveSourceClock(off);
	const TimedAudio timed = sender.send();
	CHECK(timed.time == before.time + kLength);
	CHECK_FALSE(timed.discontinuity);
}

TEST_CASE("A packet 70 ms off or more is placed by its own time")
{
	const Nanoseconds ahead = GENERATE(as<Nanoseconds>{}, 0ns, kFarAhead);
	const Nanoseconds off = GENERATE(as<Nanoseconds>{}, 70ms, -70ms, 1500ms, -1500ms);
	Sender sender(ahead);
	sender.send();
	const TimedAudio before = sender.send();
	sender.moveSourceClock(off);
	const TimedAudio placed = sender.send();
	CHECK(placed.time == before.time + kLength + off);
	CHECK(placed.discontinuity);

	const TimedAudio next = sender.send();
	CHECK(next.time == placed.time + kLength);
	CHECK_FALSE(next.discontinuity);
}

TEST_CASE("A packet is compared with the time expected and not with the last one stamped")
{
	Sender sender;
	const TimedAudio first = sender.send();
	sender.moveSourceClock(69'999'999ns);
	CHECK_FALSE(sender.send().discontinuity);
	// 70 ms from where the audio should be, though only 1 ns more than the packet before.
	sender.moveSourceClock(1ns);
	const TimedAudio third = sender.send();
	CHECK(third.time == first.time + 2 * kLength + 70ms);
	CHECK(third.discontinuity);
}

TEST_CASE("Audio on the OBS clock that comes back within two seconds keeps its time")
{
	Sender sender;
	sender.send();
	sender.send();
	sender.skip(2s);
	const TimedAudio back = sender.send();
	CHECK(back.time == kStart + 2 * kLength + 2s);
	CHECK(back.discontinuity);
}

TEST_CASE("Audio on the OBS clock that comes back after two seconds stays late")
{
	Sender sender;
	sender.send();
	sender.send();
	sender.skip(2'000'000'001ns);
	const TimedAudio back = sender.send();
	CHECK(back.time == kStart + 2 * kLength + 2'000'000'001ns + kDelay);
	CHECK(back.discontinuity);

	const TimedAudio next = sender.send();
	CHECK(next.time == back.time + kLength);
	CHECK_FALSE(next.discontinuity);
}

TEST_CASE("Audio that came back 70 ms late or more returns to its own time")
{
	Sender sender;
	sender.delay = 70ms;
	sender.send();
	sender.skip(3s);
	const Nanoseconds ownTime = kStart + kLength + 3s;
	CHECK(sender.send().time == ownTime + 70ms);

	const TimedAudio next = sender.send();
	CHECK(next.time == ownTime + kLength);
	CHECK(next.discontinuity);
}

TEST_CASE("A sync offset moves the audio from the first packet")
{
	const Nanoseconds ahead = GENERATE(as<Nanoseconds>{}, 0ns, kFarAhead);
	const Nanoseconds offset = GENERATE(as<Nanoseconds>{}, 50ms, 200ms, -950ms, 1999ms);
	const Nanoseconds base = ahead == 0ns ? kStart : kStart + kDelay;
	Sender sender(ahead);
	const TimedAudio first = sender.send(offset);
	CHECK(first.time == base + offset);
	CHECK(first.syncOffset == offset);
	for (int packet = 1; packet < 5; ++packet) {
		const TimedAudio timed = sender.send(offset);
		CHECK(timed.time == base + packet * kLength + offset);
		CHECK(timed.syncOffset == offset);
		CHECK_FALSE(timed.discontinuity);
	}
}

TEST_CASE("A sync offset set from zero waits for the next packet that is placed")
{
	Sender sender;
	sender.send();
	sender.send();
	for (int packet = 2; packet < 5; ++packet) {
		const TimedAudio timed = sender.send(200ms);
		CHECK(timed.time == kStart + packet * kLength);
		CHECK(timed.syncOffset == 0ns);
		CHECK_FALSE(timed.discontinuity);
	}

	sender.skip(100ms);
	const TimedAudio placed = sender.send(200ms);
	CHECK(placed.time == kStart + 5 * kLength + 100ms + 200ms);
	CHECK(placed.syncOffset == 200ms);
	CHECK(placed.discontinuity);
}

TEST_CASE("A sync offset changed from another one moves the audio at once")
{
	const Nanoseconds offset = GENERATE(as<Nanoseconds>{}, 300ms, 230ms, 100ms, 0ns, -50ms);
	Sender sender;
	sender.send(200ms);
	sender.send(200ms);
	const TimedAudio moved = sender.send(offset);
	CHECK(moved.time == kStart + 2 * kLength + offset);
	CHECK(moved.syncOffset == offset);
	CHECK(moved.discontinuity);

	const TimedAudio next = sender.send(offset);
	CHECK(next.time == moved.time + kLength);
	CHECK(next.syncOffset == offset);
	CHECK_FALSE(next.discontinuity);
}

TEST_CASE("A sync offset that never took effect counts as the one before the next change")
{
	Sender sender;
	sender.send();
	sender.send();
	CHECK(sender.send(200ms).syncOffset == 0ns);

	SECTION("so another offset applies at once")
	{
		const TimedAudio moved = sender.send(300ms);
		CHECK(moved.time == kStart + 3 * kLength + 300ms);
		CHECK(moved.discontinuity);
	}
	SECTION("and zero leaves the audio where it is")
	{
		const TimedAudio same = sender.send();
		CHECK(same.time == kStart + 3 * kLength);
		CHECK_FALSE(same.discontinuity);
	}
}

TEST_CASE("The second packet is placed when the first lasts 70 ms")
{
	// The first packet makes libobs expect the second at its own start. When that is 70 ms
	// off the second is placed, which shows in an offset set from zero.
	const uint32_t frames = GENERATE(3359u, 3360u);
	AudioClock clock;
	CapturedAudio packet = packetAt(raw(kStart), kStart);
	packet.frames = frames;
	REQUIRE(clock.place(packet));

	const Nanoseconds length = framesToTime(frames, 48000);
	packet.rawTime += raw(length);
	packet.arrival += length;
	packet.syncOffset = 200ms;
	const auto second = clock.place(packet);
	REQUIRE(second);
	const Nanoseconds applied = frames == 3360 ? 200ms : 0ns;
	CHECK(second->time == kStart + length + applied);
	CHECK(second->syncOffset == applied);
}

TEST_CASE("A sync offset over two seconds puts the audio after its first packet at its arrival")
{
	Sender sender;

	SECTION("two seconds past the length of the packet are not over")
	{
		CHECK(sender.send(2s + kLength).time == kStart + 2s + kLength);
		const TimedAudio second = sender.send(2s + kLength);
		CHECK(second.time == kStart + 2s + 2 * kLength);
		CHECK_FALSE(second.discontinuity);
	}
	SECTION("a nanosecond more is")
	{
		const Nanoseconds offset = 2s + kLength + 1ns;
		CHECK(sender.send(offset).time == kStart + offset);
		const TimedAudio second = sender.send(offset);
		CHECK(second.time == kStart + kLength + kDelay + offset);
		CHECK(second.syncOffset == offset);
		CHECK(second.discontinuity);

		const TimedAudio third = sender.send(offset);
		CHECK(third.time == second.time + kLength);
		CHECK_FALSE(third.discontinuity);
	}
}

TEST_CASE("Audio that starts again after a jump plays without the sync offset")
{
	Sender sender(kFarAhead);
	CHECK(sender.send(200ms).time == kStart + kDelay + 200ms);
	sender.send(200ms);
	sender.moveSourceClock(3600s);

	SECTION("until it is placed again")
	{
		const TimedAudio jumped = sender.send(200ms);
		CHECK(jumped.time == kStart + 2 * kLength + kDelay);
		CHECK(jumped.syncOffset == 0ns);
		CHECK(jumped.discontinuity);

		const TimedAudio next = sender.send(200ms);
		CHECK(next.time == jumped.time + kLength);
		CHECK(next.syncOffset == 0ns);
		CHECK_FALSE(next.discontinuity);

		sender.skip(100ms);
		const TimedAudio placed = sender.send(200ms);
		CHECK(placed.time == kStart + 4 * kLength + 100ms + kDelay + 200ms);
		CHECK(placed.syncOffset == 200ms);
	}
	SECTION("also after a silence")
	{
		sender.skip(1s);
		const TimedAudio jumped = sender.send(200ms);
		CHECK(jumped.time == kStart + 2 * kLength + 1s + kDelay);
		CHECK(jumped.syncOffset == 0ns);
	}
	SECTION("unless the offset changes with the jump")
	{
		const TimedAudio jumped = sender.send(300ms);
		CHECK(jumped.time == kStart + 2 * kLength + kDelay + 300ms);
		CHECK(jumped.syncOffset == 300ms);
	}
}

TEST_CASE("Audio placed within a sample of where it ended continues")
{
	// A sample at 48 kHz lasts 20833.33 ns.
	const int64_t shift = GENERATE(20'833, -20'833, 20'834, -20'834);
	const Nanoseconds offset = 200ms + Nanoseconds{shift};
	Sender sender;
	const TimedAudio first = sender.send(200ms);
	const TimedAudio second = sender.send(offset);
	if (shift == 20'833 || shift == -20'833) {
		CHECK(second.time == first.time + kLength);
		CHECK_FALSE(second.discontinuity);
	} else {
		CHECK(second.time == kStart + kLength + offset);
		CHECK(second.discontinuity);
	}
}

TEST_CASE("An hour of contiguous audio at 44.1 kHz does not drift from its samples")
{
	constexpr uint32_t kRate = 44100;
	constexpr uint32_t kFrames = 1024;
	constexpr uint64_t kTotal = uint64_t{3600} * kRate;
	AudioClock clock;
	uint64_t wrong = 0;
	for (uint64_t sent = 0; sent < kTotal; sent += kFrames) {
		const Nanoseconds time = kStart + framesToTime(sent, kRate);
		CapturedAudio packet = packetAt(raw(time), time + kDelay);
		packet.format.sampleRate = kRate;
		packet.frames = kFrames;
		const auto timed = clock.place(packet);
		REQUIRE(timed);
		if (timed->time != time || timed->discontinuity != (sent == 0)) {
			++wrong;
		}
	}
	CHECK(wrong == 0);
}

TEST_CASE("A packet that cannot be read leaves the clock as it was")
{
	AudioClock clock;
	CapturedAudio broken = packetAt(raw(kStart + 50s), kStart, 200ms);
	broken.frames = 0;
	CHECK_FALSE(clock.place(broken));

	const auto first = clock.place(packetAt(raw(kStart + kFarAhead), kStart));
	REQUIRE(first);
	CHECK(first->time == kStart);
	CHECK(first->discontinuity);

	broken.frames = 480;
	broken.format.sampleRate = 0;
	CHECK_FALSE(clock.place(broken));

	const auto second = clock.place(packetAt(raw(kStart + kFarAhead + kLength), kStart + kLength));
	REQUIRE(second);
	CHECK(second->time == kStart + kLength);
	CHECK_FALSE(second->discontinuity);
}

TEST_CASE("The timestamps of a source can pass the end of their range")
{
	const uint64_t start = std::numeric_limits<uint64_t>::max() - 4'999'999;
	AudioClock clock;
	const auto first = clock.place(packetAt(start, kStart));
	const auto second = clock.place(packetAt(start + raw(kLength), kStart + kLength));
	REQUIRE(first);
	REQUIRE(second);
	CHECK(first->time == kStart);
	CHECK(second->time == kStart + kLength);
	CHECK_FALSE(second->discontinuity);
}

TEST_CASE("Audio expected exactly at the source's zero can come before it")
{
	AudioClock clock;
	const auto first = clock.place(packetAt(0 - raw(kLength), kStart));
	const auto second = clock.place(packetAt(0 - raw(1ms), kStart + 12ms));
	REQUIRE(first);
	REQUIRE(second);
	CHECK(second->time == first->time + kLength);
	CHECK_FALSE(second->discontinuity);
}

TEST_CASE("Audio can start at the zero of the OBS clock")
{
	AudioClock clock;
	const auto first = clock.place(packetAt(0, 0ns));
	REQUIRE(first);
	CHECK(first->time == 0ns);
	CHECK(first->discontinuity);

	// Zero is also how libobs marks that it has no audio yet, so the next one is placed.
	const auto second = clock.place(packetAt(raw(kLength), kLength, 200ms));
	REQUIRE(second);
	CHECK(second->time == kLength + 200ms);
}

TEST_CASE("Audio can belong before the zero of the OBS clock")
{
	AudioClock clock;
	const auto first = clock.place(packetAt(raw(kStart), 10ms, -1s));
	REQUIRE(first);
	CHECK(first->time == -990ms);
	const auto second = clock.place(packetAt(raw(kStart - 1200ms), 20ms, -1s));
	REQUIRE(second);
	CHECK(second->time == -2190ms);
}

TEST_CASE("Times past the range of the OBS clock stay at its ends")
{
	constexpr Nanoseconds kMax = Nanoseconds::max();
	constexpr Nanoseconds kMin = Nanoseconds::min();

	AudioClock ahead;
	for (int packet = 0; packet < 3; ++packet) {
		const auto timed = ahead.place(packetAt(raw(kMax) + raw(1s), kMax));
		REQUIRE(timed);
		CHECK(timed->time == kMax);
	}

	AudioClock latest;
	const auto last = latest.place(packetAt(raw(kStart), kStart, kMax));
	REQUIRE(last);
	CHECK(last->time == kMax);

	AudioClock earliest;
	const auto zero = earliest.place(packetAt(0, 0ns, kMin));
	REQUIRE(zero);
	CHECK(zero->time == kMin);
	const auto changed = earliest.place(packetAt(raw(kLength), kLength, kMax));
	REQUIRE(changed);
	CHECK(changed->time == kMax);
}

TEST_CASE("The audio clock is plain data, so placing a packet allocates nothing")
{
	STATIC_REQUIRE(std::is_trivially_copyable_v<AudioClock>);
}
