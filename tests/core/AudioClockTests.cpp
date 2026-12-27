// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioClock.hpp"

#include "AllocationCounter.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

using namespace std::chrono_literals;
using tapeloop::AudioClock;
using tapeloop::AudioFormat;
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
// What the audio thread takes from a source at a time, 1024 frames at 48 kHz.
constexpr Nanoseconds kTick{1024 * 1'000'000'000LL / 48000};

// Sends packets of 10 ms, 480 frames at 48 kHz, that arrive 15 ms after their time.
class Sender {
public:
	explicit Sender(Nanoseconds ahead = 0ns) : ahead_(ahead) {}

	// Time without packets, or a step back when negative.
	void skip(Nanoseconds time) { now_ += time; }
	// Moves the source's own clock and not the arrivals.
	void moveSourceClock(Nanoseconds by) { ahead_ += by; }

	TimedAudio send(Nanoseconds offset = 0ns)
	{
		CapturedAudio packet = next(offset);
		packet.frames = format.sampleRate / 100;
		now_ += kLength;
		const std::optional<TimedAudio> timed = clock_.place(packet);
		REQUIRE(timed);
		CHECK(timed->frames == packet.frames);
		CHECK(timed->rawTime == packet.rawTime);
		return *timed;
	}

	void sendWithoutFrames(Nanoseconds offset = 0ns) { CHECK_FALSE(clock_.place(next(offset))); }

	// When the next packet starts, on the OBS clock.
	Nanoseconds now() const { return now_; }

	Nanoseconds delay = kDelay;
	Nanoseconds bufferStart{0};
	AudioFormat format{48000, 2, 2};
	uint64_t source = 0;

private:
	CapturedAudio next(Nanoseconds offset) const
	{
		CapturedAudio packet;
		packet.format = format;
		packet.source = source;
		packet.rawTime = static_cast<uint64_t>((now_ + ahead_).count());
		packet.arrival = now_ + delay;
		packet.syncOffset = offset;
		packet.bufferStart = bufferStart;
		return packet;
	}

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
	Sender sender(GENERATE(as<Nanoseconds>{}, 0ns, kFarAhead));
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

TEST_CASE("A second packet put at its arrival is corrected from its own stamp")
{
	const Nanoseconds offset = 5s;
	Sender sender(kFarAhead);
	sender.send(offset);
	// Close enough to be taken as stamped on time, which the correction does not do.
	sender.moveSourceClock(30ms);
	const TimedAudio second = sender.send(offset);
	CHECK(second.time == kStart + kLength + kDelay + offset);

	sender.skip(500ms);
	CHECK(sender.send(offset).time == second.time + kLength + 500ms);
}

TEST_CASE("Audio that comes back late with another sync offset gets both")
{
	Sender sender;
	sender.send(200ms);
	sender.send(200ms);
	sender.skip(3s);
	const TimedAudio back = sender.send(300ms);
	CHECK(back.time == kStart + 2 * kLength + 3s + kDelay + 300ms);
	CHECK(back.syncOffset == 300ms);
	CHECK(back.discontinuity);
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

TEST_CASE("The sample of tolerance is one at the rate of the packet placed")
{
	// A sample at 44.1 kHz lasts 22675.74 ns, more than one at 48 kHz.
	const int64_t shift = GENERATE(22'675, -22'675, 22'676, -22'676);
	const Nanoseconds offset = 200ms + Nanoseconds{shift};
	Sender sender;
	const TimedAudio first = sender.send(200ms);
	sender.format = {44100, 2, 2};
	const TimedAudio second = sender.send(offset);
	const bool within = shift == 22'675 || shift == -22'675;
	CHECK(second.time == (within ? first.time + kLength : kStart + kLength + offset));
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
	broken.arrival = -1ns;
	CHECK_FALSE(clock.place(broken));

	const auto first = clock.place(packetAt(raw(kStart + kFarAhead), kStart));
	REQUIRE(first);
	CHECK(first->time == kStart);
	CHECK(first->discontinuity);

	broken.arrival = kStart;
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

TEST_CASE("Audio that goes on or comes back later stays in its run")
{
	const Nanoseconds ahead = GENERATE(as<Nanoseconds>{}, 0ns, kFarAhead);
	const Nanoseconds silence = GENERATE(as<Nanoseconds>{}, 0ns, 69ms, 70ms, 1500ms, 10s);
	Sender sender(ahead);
	CHECK(sender.send().run == 0);
	const TimedAudio before = sender.send();
	CHECK(before.run == 0);

	sender.skip(silence);
	const TimedAudio back = sender.send();
	CHECK(back.run == 0);
	CHECK(back.discontinuity == (silence >= 70ms));
	CHECK(back.time >= before.time + kLength);
	CHECK(sender.send().run == 0);
}

TEST_CASE("Audio placed before the end of what came before it starts a run")
{
	Sender sender(kFarAhead);
	sender.send(200ms);
	const TimedAudio before = sender.send(200ms);
	REQUIRE(before.run == 0);

	Nanoseconds offset = 200ms;
	Nanoseconds back = 0ns;
	SECTION("by the time of the source")
	{
		back = GENERATE(as<Nanoseconds>{}, 70ms, 1500ms);
		sender.moveSourceClock(-back);
	}
	SECTION("by a smaller sync offset")
	{
		back = 30ms;
		offset -= back;
	}
	SECTION("by starting again without the offset")
	{
		back = 200ms;
		sender.moveSourceClock(3600s);
	}
	const TimedAudio earlier = sender.send(offset);
	CHECK(earlier.time == before.time + kLength - back);
	CHECK(earlier.run == 1);
	CHECK(earlier.discontinuity);

	const TimedAudio next = sender.send(offset);
	CHECK(next.time == earlier.time + kLength);
	CHECK(next.run == 1);
	CHECK_FALSE(next.discontinuity);
}

TEST_CASE("Audio placed less than a sample early stays in its run")
{
	// A sample at 48 kHz lasts 20833.33 ns.
	const int64_t early = GENERATE(20'833, 20'834);
	Sender sender;
	sender.send(200ms);
	const TimedAudio second = sender.send(200ms - Nanoseconds{early});
	CHECK(second.run == (early == 20'833 ? 0u : 1u));
}

TEST_CASE("A new format starts a run where the audio before it ended")
{
	const AudioFormat format = GENERATE(AudioFormat{44100, 2, 2}, AudioFormat{48000, 1, 1});
	const Nanoseconds ahead = GENERATE(as<Nanoseconds>{}, 0ns, kFarAhead);
	const Nanoseconds base = ahead == 0ns ? kStart : kStart + kDelay;
	Sender sender(ahead);
	for (int packet = 0; packet < 5; ++packet) {
		sender.send();
	}

	// The source is the same to libobs: it keeps the correction, goes on closing small gaps
	// and still appends without looking at an offset set from zero.
	sender.format = format;
	sender.delay = 40ms;
	sender.moveSourceClock(30ms);
	const TimedAudio changed = sender.send(200ms);
	CHECK(changed.time == base + 5 * kLength);
	CHECK(changed.syncOffset == 0ns);
	CHECK(changed.run == 1);
	CHECK(changed.discontinuity);

	const TimedAudio next = sender.send(200ms);
	CHECK(next.time == changed.time + kLength);
	CHECK(next.run == 1);
	CHECK_FALSE(next.discontinuity);
}

TEST_CASE("A new format and an earlier place start one run")
{
	Sender sender;
	sender.send();
	const TimedAudio before = sender.send();
	sender.format = {44100, 2, 2};
	sender.moveSourceClock(-500ms);
	const TimedAudio changed = sender.send();
	CHECK(changed.time == before.time + kLength - 500ms);
	CHECK(changed.run == 1);
}

TEST_CASE("Another source is timed afresh")
{
	SECTION("with its own correction")
	{
		Sender sender(kFarAhead);
		sender.send();
		sender.send();
		sender.source = 7;
		sender.delay = 40ms;
		const TimedAudio other = sender.send();
		CHECK(other.time == kStart + 2 * kLength + 40ms);
		CHECK(other.run == 1);
		CHECK(other.discontinuity);

		sender.delay = kDelay;
		const TimedAudio next = sender.send();
		CHECK(next.time == other.time + kLength);
		CHECK(next.run == 1);
		CHECK_FALSE(next.discontinuity);

		// Going back to a source is a change as well.
		sender.source = 0;
		CHECK(sender.send().run == 2);
	}
	SECTION("at its own time however close to the last source")
	{
		Sender sender;
		sender.send();
		sender.send();
		sender.source = 7;
		sender.moveSourceClock(1ns);
		const TimedAudio other = sender.send();
		CHECK(other.time == kStart + 2 * kLength + 1ns);
		CHECK(other.run == 1);
		CHECK(other.discontinuity);
	}
	SECTION("with its sync offset from the first packet")
	{
		Sender sender;
		sender.send();
		sender.send();
		CHECK(sender.send(200ms).syncOffset == 0ns);
		sender.source = 7;
		const TimedAudio other = sender.send(200ms);
		CHECK(other.time == kStart + 3 * kLength + 200ms);
		CHECK(other.syncOffset == 200ms);
		const TimedAudio next = sender.send(200ms);
		CHECK(next.time == other.time + kLength);
		CHECK_FALSE(next.discontinuity);
	}
	SECTION("in one run when its format is another")
	{
		Sender sender;
		sender.send();
		sender.source = 7;
		sender.format = {44100, 2, 2};
		CHECK(sender.send().run == 1);
		CHECK(sender.send().run == 1);
	}
}

TEST_CASE("Audio after lost samples keeps its time if the clock got every packet")
{
	Sender sender(kFarAhead);
	sender.send();
	// The two clocks drift apart, so a correction taken again now would be another.
	sender.delay = 45ms;
	sender.send();
	sender.send();
	const TimedAudio after = sender.send();
	CHECK(after.time == kStart + kDelay + 3 * kLength);
	CHECK(after.run == 0);
	CHECK_FALSE(after.discontinuity);
}

TEST_CASE("Audio after packets the clock never got is off under either source number")
{
	Sender sender(kFarAhead);
	sender.send();
	sender.delay = 45ms;
	sender.skip(2 * kLength);
	SECTION("early by what is missing under the same one")
	{
		const TimedAudio after = sender.send();
		CHECK(after.time == kStart + kDelay + kLength);
		CHECK(after.run == 0);
		CHECK_FALSE(after.discontinuity);
	}
	SECTION("late by the drift under another")
	{
		sender.source = 1;
		const TimedAudio after = sender.send();
		CHECK(after.time == kStart + 45ms + 3 * kLength);
		CHECK(after.run == 1);
		CHECK(after.discontinuity);
	}
}

TEST_CASE("A first packet without frames decides where the audio starts")
{
	SECTION("by its own time on the OBS clock")
	{
		Sender sender;
		sender.sendWithoutFrames();
		sender.skip(50ms);
		const TimedAudio first = sender.send();
		CHECK(first.time == kStart);
		CHECK(first.run == 0);
		CHECK(first.discontinuity);
		CHECK_FALSE(sender.send().discontinuity);
	}
	SECTION("by its arrival on another clock")
	{
		Sender sender(kFarAhead);
		sender.sendWithoutFrames();
		sender.delay = 40ms;
		CHECK(sender.send().time == kStart + kDelay);
		sender.skip(500ms);
		CHECK(sender.send().time == kStart + kDelay + kLength + 500ms);
	}
	SECTION("unless the audio is too far from it")
	{
		Sender sender;
		sender.sendWithoutFrames();
		sender.skip(-500ms);
		const TimedAudio first = sender.send();
		CHECK(first.time == kStart - 500ms);
		CHECK(first.run == 0);
		CHECK(first.discontinuity);
	}
}

TEST_CASE("A packet without frames between two that touch changes nothing")
{
	Sender sender(GENERATE(as<Nanoseconds>{}, 0ns, kFarAhead));
	const TimedAudio before = sender.send();
	sender.format = {44100, 1, 1};
	sender.sendWithoutFrames();
	sender.format = {48000, 2, 2};
	const TimedAudio after = sender.send();
	CHECK(after.time == before.time + kLength);
	CHECK(after.run == 0);
	CHECK_FALSE(after.discontinuity);
}

TEST_CASE("Audio goes on from a packet without frames that was placed")
{
	SECTION("after a silence")
	{
		Sender sender;
		sender.send();
		sender.skip(500ms);
		sender.sendWithoutFrames();
		sender.skip(50ms);
		const TimedAudio after = sender.send();
		CHECK(after.time == kStart + kLength + 500ms);
		CHECK(after.run == 0);
		CHECK(after.discontinuity);
		const TimedAudio next = sender.send();
		CHECK(next.time == after.time + kLength);
		CHECK_FALSE(next.discontinuity);
	}
	SECTION("before the end of what came before")
	{
		Sender sender;
		sender.send();
		sender.skip(-500ms);
		sender.sendWithoutFrames();
		sender.skip(50ms);
		const TimedAudio after = sender.send();
		CHECK(after.time == kStart + kLength - 500ms);
		CHECK(after.run == 1);
		CHECK(after.discontinuity);
	}
	SECTION("where a source on another clock started again")
	{
		Sender sender(kFarAhead);
		sender.send();
		sender.moveSourceClock(7200s);
		sender.delay = 25ms;
		sender.sendWithoutFrames();
		sender.delay = 40ms;
		const TimedAudio after = sender.send();
		CHECK(after.time == kStart + kLength + 25ms);
		CHECK(after.run == 0);
		CHECK(after.discontinuity);
	}
}

TEST_CASE("The sync offset of a packet without frames counts as the last one")
{
	Sender sender;
	SECTION("so the one before it is a change")
	{
		sender.send(200ms);
		sender.sendWithoutFrames(100ms);
		const TimedAudio after = sender.send(200ms);
		CHECK(after.time == kStart + kLength + 200ms);
		CHECK(after.syncOffset == 200ms);
		CHECK(after.run == 0);
	}
	SECTION("so after a zero the next offset waits")
	{
		sender.send(200ms);
		sender.sendWithoutFrames(0ns);
		const TimedAudio after = sender.send(200ms);
		CHECK(after.time == kStart + kLength);
		CHECK(after.syncOffset == 0ns);
		CHECK(after.run == 1);
	}
}

TEST_CASE("Runs are counted by packets with audio only")
{
	Sender sender;
	sender.send();
	sender.source = 7;
	sender.sendWithoutFrames();
	sender.source = 8;
	sender.sendWithoutFrames();
	const TimedAudio other = sender.send();
	CHECK(other.run == 1);
	CHECK(other.discontinuity);
	sender.source = 0;
	CHECK(sender.send().run == 2);
}

TEST_CASE("A packet that cannot be read starts no run")
{
	AudioClock clock;
	REQUIRE(clock.place(packetAt(raw(kStart), kStart)));
	CapturedAudio broken = packetAt(raw(kStart + kLength), kStart + kLength);
	broken.arrival = -1ns;
	broken.source = 7;
	broken.format.sampleRate = 44100;
	CHECK_FALSE(clock.place(broken));

	const auto next = clock.place(packetAt(raw(kStart + kLength), kStart + kLength));
	REQUIRE(next);
	CHECK(next->run == 0);
	CHECK_FALSE(next->discontinuity);
}

TEST_CASE("Audio past the last time there is stays there until it starts a run")
{
	constexpr Nanoseconds kMax = Nanoseconds::max();
	AudioClock clock;
	const uint64_t from = raw(kMax - 15ms);
	for (int packet = 0; packet < 5; ++packet) {
		const auto timed = clock.place(packetAt(from + raw(packet * kLength), kMax));
		REQUIRE(timed);
		CHECK(timed->time == (packet < 2 ? kMax - 15ms + packet * kLength : kMax));
		CHECK(timed->run == 0);
		CHECK(timed->discontinuity == (packet == 0));
	}

	const auto later = clock.place(packetAt(from + raw(1s), kMax));
	REQUIRE(later);
	CHECK(later->time == kMax);
	CHECK(later->run == 0);

	const auto earlier = clock.place(packetAt(from, kMax));
	REQUIRE(earlier);
	CHECK(earlier->time == kMax - 15ms);
	CHECK(earlier->run == 1);
	CHECK(earlier->discontinuity);
}

TEST_CASE("Audio before the first time there is counts on from there")
{
	constexpr Nanoseconds kMin = Nanoseconds::min();
	AudioClock clock;
	// Two packets that leave the source a second before the zero of the OBS clock.
	REQUIRE(clock.place(packetAt(raw(kStart), 10ms, -1s)));
	const Nanoseconds from = kStart - 1200ms;
	const auto negative = clock.place(packetAt(raw(from), 20ms, -1s));
	REQUIRE(negative);
	REQUIRE(negative->run == 1);

	const auto first = clock.place(packetAt(raw(from + kLength), 30ms, kMin));
	REQUIRE(first);
	CHECK(first->time == kMin);
	CHECK(first->run == 2);
	const auto next = clock.place(packetAt(raw(from + 2 * kLength), 40ms, kMin));
	REQUIRE(next);
	CHECK(next->time == kMin + kLength);
	CHECK(next->run == 2);
	CHECK_FALSE(next->discontinuity);

	// Later than the packet before it, and still before the first time.
	const auto later = clock.place(packetAt(raw(from + 500ms), 50ms, kMin));
	REQUIRE(later);
	CHECK(later->time == kMin);
	CHECK(later->run == 3);
}

TEST_CASE("Audio can go from one end of the range to the other")
{
	AudioClock clock;
	const auto last = clock.place(packetAt(raw(kStart), kStart, Nanoseconds::max()));
	const auto first = clock.place(packetAt(0, 0ns, Nanoseconds::min()));
	const auto again = clock.place(packetAt(raw(kStart), kStart, Nanoseconds::max()));
	REQUIRE(last);
	REQUIRE(first);
	REQUIRE(again);
	CHECK(last->time == Nanoseconds::max());
	CHECK(first->time == Nanoseconds::min());
	CHECK(first->run == 1);
	CHECK(again->time == Nanoseconds::max());
	CHECK(again->run == 1);
	CHECK(again->discontinuity);
}

TEST_CASE("Audio after a buffer that ran short plays a tick later")
{
	Sender sender;
	sender.bufferStart = kStart;
	CHECK(sender.send().time == kStart);
	CHECK(sender.send().time == kStart + kLength);

	// 20 ms were too little for the tick.
	sender.bufferStart = kStart + kTick;
	const TimedAudio late = sender.send();
	CHECK(late.time == kStart + 2 * kLength + kTick);
	CHECK(late.discontinuity);
	CHECK(late.run == 0);

	// Once, however long the buffer stays there, and not when it has enough.
	const TimedAudio next = sender.send();
	CHECK(next.time == late.time + kLength);
	CHECK_FALSE(next.discontinuity);
	sender.bufferStart += kTick;
	CHECK_FALSE(sender.send().discontinuity);

	// The ticks add up.
	sender.bufferStart += 2 * kTick;
	CHECK(sender.send().time == kStart + 5 * kLength + 2 * kTick);
}

TEST_CASE("Audio plays later by whole ticks as long as the buffer is short")
{
	struct Case {
		Nanoseconds past;
		int64_t ticks;
	};
	// From the end of the audio, half a sample of 20833 ns being nothing.
	const Case c = GENERATE(Case{0ns, 0}, Case{10'416ns, 0}, Case{10'417ns, 1}, Case{kTick + 10'416ns, 1},
				Case{kTick + 10'417ns, 2}, Case{2 * kTick, 2});
	Sender sender;
	sender.bufferStart = kStart;
	sender.send();
	sender.send();
	sender.send();
	sender.bufferStart = kStart + 3 * kLength + c.past;
	const TimedAudio timed = sender.send();
	CHECK(timed.time == kStart + 3 * kLength + c.ticks * kTick);
	CHECK(timed.discontinuity == (c.ticks > 0));
}

TEST_CASE("The tick a buffer runs short of is one at the rate of its audio")
{
	Sender sender;
	sender.format.sampleRate = 44100;
	sender.bufferStart = kStart;
	sender.send();
	sender.send();
	sender.bufferStart = kStart + framesToTime(1024, 44100);
	CHECK(sender.send().time == kStart + 2 * kLength + framesToTime(1024, 44100));
}

TEST_CASE("A buffer that started inside a tick moves by the rest of it")
{
	Sender sender;
	sender.bufferStart = kStart;
	sender.send();
	sender.bufferStart = kStart + 12ms;
	CHECK(sender.send().time == kStart + kLength + 12ms);
}

TEST_CASE("A packet without frames can show that the buffer ran short")
{
	Sender sender;
	sender.bufferStart = kStart;
	sender.send();
	sender.send();
	sender.bufferStart = kStart + kTick;
	sender.sendWithoutFrames();
	const TimedAudio timed = sender.send();
	CHECK(timed.time == kStart + 2 * kLength + kTick);
	CHECK(timed.discontinuity);
	CHECK(timed.run == 0);
}

TEST_CASE("Audio put a tick late by a tick during the callback is right after the next short one")
{
	Sender sender;
	sender.bufferStart = kStart;
	sender.send();
	sender.send();

	// The packet came in time, and the tick took its audio before the start was read.
	sender.bufferStart = kStart + kTick;
	CHECK(sender.send().time == kStart + 2 * kLength + kTick);

	// 30 ms were too little for this one, so now the program is a tick late too.
	sender.bufferStart = kStart + 2 * kTick;
	const TimedAudio timed = sender.send();
	CHECK(timed.time == kStart + 3 * kLength + kTick);
	CHECK_FALSE(timed.discontinuity);
}

TEST_CASE("Audio close to the last starts again if the buffer was emptied")
{
	const Nanoseconds ahead = GENERATE(as<Nanoseconds>{}, 0ns, kFarAhead);
	const Nanoseconds offset = GENERATE(as<Nanoseconds>{}, 0ns, 300ms);
	const Nanoseconds first = kStart + offset + (ahead == 0ns ? 0ns : kDelay);
	Sender sender(ahead);
	sender.bufferStart = first;
	sender.send(offset);
	sender.send(offset);
	// It ran short twice and was emptied, and then a packet came in time for its stamp.
	sender.bufferStart = first + kTick;
	CHECK(sender.send(offset).time == first + 2 * kLength + kTick);
	sender.bufferStart = first + 3 * kLength;
	const TimedAudio timed = sender.send(offset);
	CHECK(timed.time == first + 3 * kLength);
	CHECK(timed.syncOffset == offset);
	CHECK(timed.discontinuity);
	// Before the end of what was given out for the last one.
	CHECK(timed.run == 1);
}

TEST_CASE("A buffer that starts right where the packet belongs starts with it")
{
	// Emptied before any end of a tick was seen, and the offset set meanwhile applies.
	Sender sender;
	sender.bufferStart = kStart;
	sender.send();
	sender.bufferStart = kStart + kLength + 30ms;
	const TimedAudio timed = sender.send(30ms);
	CHECK(timed.time == kStart + kLength + 30ms);
	CHECK(timed.syncOffset == 30ms);
	CHECK(timed.discontinuity);
}

TEST_CASE("The packet after one that starts the buffer again can land at its arrival")
{
	Sender sender;
	sender.bufferStart = kStart + 5s;
	sender.send(5s);
	sender.send(5s);
	sender.send(5s);
	sender.skip(1s);
	const Nanoseconds again = sender.now() + 5s;
	sender.bufferStart = again;
	CHECK(sender.send(5s).time == again);
	CHECK(sender.send(5s).time == again + kLength + kDelay);
}

TEST_CASE("A buffer that already had audio does not start with the first packet")
{
	// What is in it goes back 40 ms, so libobs expects the next packet after this one.
	Sender sender;
	sender.bufferStart = kStart + 5s - 40ms;
	CHECK(sender.send(5s).time == kStart + 5s);
	const TimedAudio timed = sender.send(5s);
	CHECK(timed.time == kStart + 5s + kLength);
	CHECK_FALSE(timed.discontinuity);
}

TEST_CASE("The start of the buffer places its first packet within 2 ms")
{
	const Nanoseconds off = GENERATE(as<Nanoseconds>{}, -2ms, -340us, 5us, 2ms);
	Sender sender(kFarAhead);
	sender.bufferStart = kStart + kDelay + off;
	CHECK(sender.send().time == kStart + kDelay + off);
	const TimedAudio next = sender.send();
	CHECK(next.time == kStart + kDelay + off + kLength);
	CHECK_FALSE(next.discontinuity);

	// The correction of the source has it too.
	sender.moveSourceClock(100ms);
	CHECK(sender.send().time == kStart + kDelay + off + 2 * kLength + 100ms);
}

TEST_CASE("The first start of the buffer known can be that of a later packet")
{
	// libobs read the clock 30 us before the first packet got here.
	Sender sender(kFarAhead);
	sender.send();
	sender.bufferStart = kStart + kDelay + kLength - 30us;
	CHECK(sender.send().time == sender.bufferStart);
}

TEST_CASE("A buffer that starts over 2 ms from the first packet started before it")
{
	const Nanoseconds off = GENERATE(as<Nanoseconds>{}, -2'000'001ns, 2'000'001ns);
	Sender sender(kFarAhead);
	sender.bufferStart = kStart + kDelay + off;
	CHECK(sender.send().time == kStart + kDelay);
}

TEST_CASE("The end of a tick close to a packet's own place is not its start")
{
	// The new offset waits, and with it the packet would start next to the end of the tick.
	SECTION("Whole ticks after another")
	{
		const Nanoseconds rounding = GENERATE(as<Nanoseconds>{}, 0ns, 20us, -20us);
		const Nanoseconds past = GENERATE(as<Nanoseconds>{}, 50us, 500us);
		Sender sender;
		sender.bufferStart = kStart;
		sender.send();
		sender.send();
		sender.bufferStart = kStart + kTick;
		sender.send();
		sender.bufferStart = kStart + 3 * kTick + rounding;
		CHECK(sender.send(34ms + past).time == kStart + 3 * kLength + 2 * kTick);
	}
	SECTION("The first one seen")
	{
		Sender sender;
		sender.bufferStart = kStart;
		sender.send();
		sender.bufferStart = kStart + kTick;
		CHECK(sender.send(12ms).time == kStart + kLength + kTick);
	}
	SECTION("The first one seen, where a late offset would put the packet")
	{
		Sender sender(kFarAhead);
		sender.bufferStart = kStart + kDelay;
		sender.send();
		sender.send();
		sender.bufferStart += kTick;
		sender.delay += kTick - 2 * kLength - 50us;
		CHECK(sender.send().time == kStart + kDelay + 2 * kLength + kTick);
	}
}

TEST_CASE("Audio left in the buffer keeps it from starting again for three ticks")
{
	Sender sender;
	sender.format.sampleRate = GENERATE(as<uint32_t>{}, 44100, 48000, 96000);
	const Nanoseconds tick = framesToTime(1024, sender.format.sampleRate);
	const Nanoseconds first = kStart + 5ms;
	sender.bufferStart = first;
	sender.send(5ms);
	sender.send(5ms);
	sender.bufferStart = first + tick;
	sender.send(5ms);

	// The audio ends between two and three ticks after its start. The new offset keeps the
	// packet from being appended.
	const int ticks = GENERATE(5, 6);
	sender.bufferStart = first + ticks * tick;
	const Nanoseconds own = sender.bufferStart + 50us;
	CHECK(sender.send(own - sender.now()).time == (ticks == 5 ? own : sender.bufferStart));
}

TEST_CASE("The three ticks count from the end of the audio, the last one included")
{
	Sender sender;
	const Nanoseconds first = kStart + 5ms;
	for (int i = 0; i < 32; ++i) {
		sender.bufferStart = first + i * kLength / kTick * kTick;
		sender.send(5ms);
	}
	const Nanoseconds past = GENERATE(as<Nanoseconds>{}, 0ns, 1ns);
	sender.bufferStart = first + 32 * kLength + 3 * kTick + past;
	const Nanoseconds own = sender.bufferStart + 50us;
	CHECK(sender.send(own - sender.now()).time == (past == 0ns ? own : sender.bufferStart));
}

TEST_CASE("A source that stalls with an empty buffer keeps its correction")
{
	// 32 packets are 15 ticks, so the buffer runs out to the sample and is never emptied: its
	// start goes on with the ticks.
	const Nanoseconds late = GENERATE(as<Nanoseconds>{}, 1ms, -1ms, 100'001ns, -100'001ns);
	Sender sender(kFarAhead);
	const Nanoseconds first = kStart + kDelay;
	for (int i = 0; i < 32; ++i) {
		sender.bufferStart = first + i * kLength / kTick * kTick;
		sender.send();
	}
	const Nanoseconds end = first + framesToTime(25 * 1024, 48000);
	sender.bufferStart = end;
	sender.delay = end + late - sender.now();
	// Give or take the rounding of the ticks.
	CHECK(std::chrono::abs(sender.send().time - end) < 10ns);

	// The next one that is not appended goes by the first correction.
	sender.delay = kDelay;
	sender.skip(end - first);
	const Nanoseconds own = sender.now() + kDelay;
	CHECK(sender.send().time == own);
}

TEST_CASE("A packet after a gap in an empty buffer keeps its own place")
{
	const Nanoseconds ahead = GENERATE(as<Nanoseconds>{}, 0ns, kFarAhead);
	const Nanoseconds past = GENERATE(as<Nanoseconds>{}, 1ms, -1ms, 100'001ns);
	Sender sender(ahead);
	const Nanoseconds first = ahead == 0ns ? kStart : kStart + kDelay;
	for (int i = 0; i < 32; ++i) {
		sender.bufferStart = first + i * kLength / kTick * kTick;
		sender.send();
	}
	const Nanoseconds end = first + framesToTime(25 * 1024, 48000);
	sender.bufferStart = end;
	const Nanoseconds own = end + past;
	sender.skip(own - first - 32 * kLength);
	CHECK(sender.send().time == own);
	CHECK(sender.send().time == own + kLength);
}

TEST_CASE("The first packet after two hours of silence keeps its own place")
{
	Sender sender;
	for (int i = 0; i < 32; ++i) {
		sender.bufferStart = kStart + i * kLength / kTick * kTick;
		sender.send();
	}
	sender.bufferStart = kStart + framesToTime((15 + 337'500) * 1024, 48000);
	const Nanoseconds own = sender.bufferStart + 1ms;
	sender.skip(own - sender.now());
	sender.delay = 0ns;
	CHECK(sender.send().time == own);
}

TEST_CASE("A buffer that starts where the old correction puts the packet keeps it")
{
	// The packet comes a bit late, and libobs evens out a stamp that is off by less than 70 ms.
	Sender sender(kFarAhead);
	sender.bufferStart = kStart + kDelay + 200ms;
	sender.send(200ms);
	sender.send(200ms);
	sender.moveSourceClock(1ms);
	sender.delay += 500us;
	const Nanoseconds own = kStart + kDelay + 2 * kLength + 100ms;
	sender.bufferStart = own;
	CHECK(sender.send(100ms).time == own);
	sender.moveSourceClock(299ms);
	CHECK(sender.send(100ms).time == own + kLength + 300ms);
}

TEST_CASE("A buffer that starts where either correction puts the packet takes the new one")
{
	Sender sender(kFarAhead);
	sender.bufferStart = kStart + kDelay + 200ms;
	sender.send(200ms);
	sender.send(200ms);
	// The new correction differs from the old one by what the stamp was evened out.
	sender.moveSourceClock(1ms);
	const Nanoseconds own = kStart + kDelay + 2 * kLength + 100ms;
	sender.bufferStart = own;
	CHECK(sender.send(100ms).time == own);
	sender.moveSourceClock(299ms);
	CHECK(sender.send(100ms).time == own + kLength + 299ms);
}

TEST_CASE("The old correction puts a packet by its own stamp if the source's zero was expected")
{
	// The first packet ends at the source's zero, which libobs takes for nothing expected.
	Sender sender(-kStart - kLength);
	sender.bufferStart = kStart + kDelay + 200ms;
	sender.send(200ms);
	sender.moveSourceClock(50ms);
	sender.delay += 600us;
	sender.bufferStart = kStart + kDelay + kLength + 100ms;
	CHECK(sender.send(100ms).time == sender.bufferStart);
}

TEST_CASE("A buffer that has not moved does not start with a packet that would go there")
{
	Sender sender;
	sender.bufferStart = kStart;
	sender.send();
	const TimedAudio timed = sender.send(-kLength);
	CHECK(timed.time == kStart + kLength);
	CHECK(timed.syncOffset == 0ns);
	CHECK_FALSE(timed.discontinuity);
}

TEST_CASE("A source on another clock can get its correction again")
{
	const Nanoseconds offset = GENERATE(as<Nanoseconds>{}, 0ns, 200ms);
	// The arrival stays, and the stamp goes from less than 70 ms to over two seconds away.
	const Nanoseconds jump = GENERATE(as<Nanoseconds>{}, 0ns, 50ms, -50ms, 500ms, 7200s);
	const Nanoseconds first = kStart + kDelay + offset;
	Sender sender(kFarAhead);
	sender.bufferStart = first;
	sender.send(offset);
	sender.send(offset);
	sender.bufferStart = first + kTick;
	sender.send(offset);

	// At the maximum buffering libobs forgot the source, and it reads the clock before the
	// callback does.
	sender.delay = 40ms;
	sender.moveSourceClock(jump);
	const Nanoseconds again = sender.now() + sender.delay + offset - 10us;
	sender.bufferStart = again;
	const TimedAudio timed = sender.send(offset);
	CHECK(timed.time == again);
	CHECK(timed.syncOffset == offset);
	CHECK(timed.discontinuity);

	sender.delay = kDelay;
	sender.send(offset);
	sender.moveSourceClock(100ms);
	CHECK(sender.send(offset).time == again + 2 * kLength + 100ms);
}

TEST_CASE("A buffer starts again past three ticks also at the end of one")
{
	Sender sender(kFarAhead);
	sender.bufferStart = kStart + kDelay;
	sender.send();
	sender.send();
	sender.bufferStart += kTick;
	sender.send();
	const Nanoseconds again = sender.bufferStart + 20 * kTick;
	const Nanoseconds before = GENERATE(as<Nanoseconds>{}, 10us, 100us, -100us);
	sender.skip(again + before - kDelay - 25ms - sender.now());
	sender.delay = kDelay + 25ms;
	sender.bufferStart = again;
	CHECK(sender.send().time == again);
}

TEST_CASE("A start of the buffer between two ticks is not the end of one")
{
	const Nanoseconds past = GENERATE(as<Nanoseconds>{}, 25us, -25us);
	Sender sender;
	sender.bufferStart = kStart;
	sender.send();
	sender.bufferStart = kStart + kTick;
	sender.send();
	const Nanoseconds again = kStart + 20 * kTick + past;
	sender.skip(again + 340us - sender.now());
	sender.bufferStart = again;
	CHECK(sender.send().time == again);
}

TEST_CASE("A buffer that starts before it did starts with the packet")
{
	Sender sender(kFarAhead);
	sender.bufferStart = kStart + kDelay + 200ms;
	sender.send(200ms);
	sender.send(200ms);
	sender.delay = 40ms;
	const Nanoseconds again = sender.now() + sender.delay - 10us;
	sender.bufferStart = again;
	CHECK(sender.send().time == again);
}

TEST_CASE("A source on the OBS clock has no correction to get again")
{
	// The buffer ran short up to when the packet arrived.
	Sender sender;
	sender.bufferStart = kStart;
	sender.send();
	sender.send();
	sender.bufferStart = kStart + 2 * kLength + kDelay;
	sender.moveSourceClock(30ms);
	CHECK(sender.send().time == kStart + 2 * kLength + kTick);
	// The next one is expected after the 30 ms were left out, so 45 more put it by itself.
	sender.moveSourceClock(45ms);
	CHECK(sender.send().time == kStart + 3 * kLength + 75ms);
}

TEST_CASE("Audio that starts again after a jump leaves no tick behind")
{
	// Another offset at the jump puts the audio later in the emptied buffer.
	const Nanoseconds offset = GENERATE(as<Nanoseconds>{}, 200ms, 100ms);
	Sender sender(kFarAhead);
	sender.bufferStart = kStart + kDelay + 200ms;
	sender.send(200ms);
	sender.skip(300ms);
	sender.moveSourceClock(7200s);
	// The buffer starts at the arrival, which is no end of a tick.
	const Nanoseconds restarted = sender.now() + kDelay;
	sender.bufferStart = restarted;
	CHECK(sender.send(offset).time == restarted + (offset == 200ms ? 0ns : offset));
	// So the end of the first tick after it is not taken for the start of this packet.
	sender.bufferStart = restarted + kLength - 500us;
	CHECK(sender.send(500us).time == restarted + kLength + 500us);
}

TEST_CASE("Long audio that starts again after a jump goes on where it ends")
{
	const Nanoseconds offset = GENERATE(as<Nanoseconds>{}, 0ns, 1ms);
	constexpr Nanoseconds kLong = 100ms;
	AudioClock clock;
	CapturedAudio packet = packetAt(raw(kStart + kFarAhead), kStart, offset);
	packet.frames = 4800;
	packet.bufferStart = kStart + offset;
	REQUIRE(clock.place(packet));

	// The buffer starts again shortly before the packet is seen, and with it the audio.
	const Nanoseconds restarted = kStart + 10s;
	packet.rawTime += raw(7200s);
	packet.arrival = restarted + 20us;
	packet.bufferStart = restarted;
	auto timed = clock.place(packet);
	REQUIRE(timed);
	CHECK(timed->time == restarted);
	CHECK(timed->syncOffset == 0ns);

	packet.rawTime += raw(kLong);
	packet.arrival += kLong;
	if (offset == 0ns) {
		// Set from zero, it waits for a packet that is not appended.
		packet.syncOffset = 300ms;
	}
	timed = clock.place(packet);
	REQUIRE(timed);
	CHECK(timed->time == restarted + kLong);
	CHECK_FALSE(timed->discontinuity);
}

TEST_CASE("A gap of 70 ms after audio that starts again is kept")
{
	Sender sender(kFarAhead);
	sender.bufferStart = kStart + kDelay;
	sender.send();
	sender.skip(10s);
	sender.moveSourceClock(7200s);
	// The threshold counts from where the audio is, and not from where the arrival put it.
	const Nanoseconds restarted = sender.now() + kDelay - 1ms;
	sender.bufferStart = restarted;
	CHECK(sender.send().time == restarted);
	sender.skip(70ms);
	const TimedAudio later = sender.send();
	CHECK(later.time == restarted + kLength + 70ms);
	CHECK(later.discontinuity);
}

TEST_CASE("Audio dropped before a jump starts again with its sync offset")
{
	Sender sender(kFarAhead);
	sender.bufferStart = kStart + kDelay + 300ms;
	sender.send(300ms);
	sender.skip(10s);
	sender.moveSourceClock(7200s);
	const Nanoseconds place = sender.now() + kDelay + 300ms;
	sender.bufferStart = place;
	const TimedAudio timed = sender.send(300ms);
	CHECK(timed.time == place);
	CHECK(timed.syncOffset == 300ms);
}

TEST_CASE("Audio dropped before a jump takes its correction again also when it is the same")
{
	// libobs reads the clock 10 us before the callback does, and every packet is as late.
	const Nanoseconds offset = GENERATE(as<Nanoseconds>{}, -950ms, 100ms);
	Sender sender(kFarAhead);
	sender.bufferStart = kStart + kDelay + offset - 10us;
	sender.send(offset);
	sender.skip(3s);
	const Nanoseconds again = sender.now() + kDelay + offset - 10us;
	sender.bufferStart = again;
	const TimedAudio timed = sender.send(offset);
	CHECK(timed.time == again);
	CHECK(timed.syncOffset == offset);
	CHECK(sender.send(offset).time == again + kLength);
}

TEST_CASE("Audio dropped when the source's zero was expected starts at its arrival")
{
	AudioClock clock;
	CapturedAudio packet = packetAt(0 - raw(kLength), kStart);
	packet.bufferStart = kStart;
	REQUIRE(clock.place(packet));
	// Over two seconds from the zero, and less from where the last packet went.
	packet.rawTime = 0 - raw(2005ms);
	packet.arrival = kStart + 10s;
	packet.bufferStart = packet.arrival;
	const auto timed = clock.place(packet);
	REQUIRE(timed);
	CHECK(timed->time == packet.arrival);
}

TEST_CASE("The audio is timed as before without the start of the buffer")
{
	const Nanoseconds unknown = GENERATE(as<Nanoseconds>{}, -1ns, -kStart, Nanoseconds::min());
	const Nanoseconds ahead = GENERATE(as<Nanoseconds>{}, 0ns, kFarAhead);
	Sender plain(ahead);
	Sender sender(ahead);
	sender.bufferStart = unknown;
	for (int i = 0; i < 60; ++i) {
		const Nanoseconds offset = i < 30 ? 0ns : 5s;
		if (i % 7 == 6) {
			plain.skip(i * 3ms);
			sender.skip(i * 3ms);
		}
		if (i == 20 || i == 50) {
			plain.moveSourceClock(3s);
			sender.moveSourceClock(3s);
		}
		const TimedAudio expected = plain.send(offset);
		const TimedAudio timed = sender.send(offset);
		CHECK(timed.time == expected.time);
		CHECK(timed.syncOffset == expected.syncOffset);
		CHECK(timed.run == expected.run);
		CHECK(timed.discontinuity == expected.discontinuity);
	}
}

TEST_CASE("A start of the buffer before the zero of the OBS clock is not known")
{
	const bool told = GENERATE(false, true);
	Sender sender;
	sender.send(-200s);
	CHECK(sender.send(-200s).time == kStart + kLength + kDelay - 200s);
	if (told) {
		sender.bufferStart = sender.now() - 200s;
	}
	const TimedAudio timed = sender.send(-200s);
	CHECK(timed.time == kStart + 2 * kLength + kDelay - 200s);
	CHECK_FALSE(timed.discontinuity);
}

TEST_CASE("The start of the buffer is remembered while it is unknown")
{
	Sender sender;
	sender.bufferStart = kStart;
	sender.send();
	sender.bufferStart = GENERATE(as<Nanoseconds>{}, 0ns, -1ns, Nanoseconds::min());
	CHECK(sender.send().time == kStart + kLength);
	sender.bufferStart = kStart + kTick;
	CHECK(sender.send().time == kStart + 2 * kLength + kTick);
}

TEST_CASE("The first start of the buffer known does not say that it ran short")
{
	Sender sender;
	sender.send();
	sender.bufferStart = kStart + 1h;
	const TimedAudio timed = sender.send();
	CHECK(timed.time == kStart + kLength);
	CHECK_FALSE(timed.discontinuity);
}

TEST_CASE("No start of the buffer moves the audio back within its run")
{
	const Nanoseconds start = GENERATE(as<Nanoseconds>{}, 1ns, kStart - 1h, kStart + kLength, kStart + 1h,
					   Nanoseconds::max() - 1ns, Nanoseconds::max());
	const Nanoseconds before = GENERATE(as<Nanoseconds>{}, 1ns, kStart, Nanoseconds::max());
	Sender sender;
	sender.bufferStart = kStart;
	TimedAudio last = sender.send();
	for (const Nanoseconds next : {before, start, before, start, kStart, 0ns, start}) {
		sender.bufferStart = next;
		const TimedAudio timed = sender.send();
		CHECK(timed.time >= last.time);
		CHECK(timed.run == 0);
		last = timed;
	}
}

TEST_CASE("A start of the buffer at the end of the range puts the audio there")
{
	Sender sender;
	sender.bufferStart = 1ns;
	sender.send();
	sender.bufferStart = Nanoseconds::max();
	CHECK(sender.send().time == Nanoseconds::max());
	sender.bufferStart = kStart;
	CHECK(sender.send().time == Nanoseconds::max());
}

TEST_CASE("The start of the buffer can go from one end of the range to the other")
{
	Sender sender;
	for (const Nanoseconds start : {1ns, 2ns}) {
		sender.bufferStart = start;
		sender.send();
	}
	sender.bufferStart = Nanoseconds::max();
	CHECK(sender.send().time >= kStart);
}

TEST_CASE("Another source has another buffer")
{
	Sender sender;
	sender.bufferStart = kStart;
	sender.send();
	sender.source = 1;
	sender.bufferStart = kStart + 1h;
	CHECK(sender.send().time == kStart + kLength);
}

TEST_CASE("Placing a packet allocates nothing")
{
	// The first one, one that goes on, a jump, another format, another offset, one without
	// frames, another source, one that cannot be read, one after a short buffer and one that
	// starts it again.
	std::array<CapturedAudio, 11> packets;
	for (size_t i = 0; i < packets.size(); ++i) {
		const Nanoseconds time = kStart + static_cast<int64_t>(i) * kLength;
		packets[i] = packetAt(raw(time + kFarAhead), time, 200ms);
	}
	for (size_t i = 2; i < packets.size(); ++i) {
		packets[i].rawTime += raw(7200s);
	}
	packets[3].format = {44100, 1, 1};
	packets[4].syncOffset = 300ms;
	packets[5].frames = 0;
	packets[6].source = 7;
	packets[7].arrival = -1ns;
	packets[8].source = 7;
	packets[8].bufferStart = kStart + 200ms;
	packets[9].source = 7;
	packets[9].bufferStart = kStart + 400ms;
	packets[10].source = 7;
	packets[10].bufferStart = packets[10].arrival + 200ms;

	AudioClock clock;
	size_t placed = 0;
	size_t allocations = 0;
	{
		const tapeloop::test::AllocationCounter counter;
		for (const CapturedAudio &packet : packets) {
			placed += clock.place(packet) ? size_t{1} : size_t{0};
		}
		allocations = counter.count();
	}
	CHECK(placed == 9);
	CHECK(allocations == 0);
}
