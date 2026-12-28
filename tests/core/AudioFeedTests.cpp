// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioFeed.hpp"

#include "AllocationCounter.hpp"
#include "FakeAudioEncoder.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AudioBlock;
using tapeloop::AudioEncoder;
using tapeloop::AudioEncodeStatus;
using tapeloop::AudioFeed;
using tapeloop::AudioFeedStats;
using tapeloop::AudioFormat;
using tapeloop::AudioPacketRecord;
using tapeloop::AudioPacketSink;
using tapeloop::AudioRing;
using tapeloop::AudioRun;
using tapeloop::CapturedAudio;
using tapeloop::framesToTime;
using tapeloop::kAudioBlockPackets;
using tapeloop::kAudioRunIdle;
using tapeloop::Nanoseconds;
using tapeloop::RawAudioRing;
using tapeloop::test::AllocationCounter;
using tapeloop::test::AllocationFailure;
using tapeloop::test::FakeAudioEncoder;
using tapeloop::test::HeldSamples;

namespace {

constexpr AudioFormat kStereo{48000, 2, 2};
constexpr uint32_t kFrames = 480;
constexpr Nanoseconds kLength = 10ms;
constexpr Nanoseconds kStart = 100s;
constexpr int64_t kPacket = FakeAudioEncoder::kPacketSamples;

// Every frame a source sends has a number, and every sample says which one it is of and in
// which channel.
float sampleOf(uint64_t frame, uint32_t channel)
{
	return static_cast<float>(frame * 8 + channel);
}

// A source on the OBS clock whose packets, of 10 ms unless told otherwise, arrive when their
// first frame plays and follow each other to the sample.
class Source {
public:
	explicit Source(RawAudioRing &ring) : ring_(ring) {}

	void send(int packets = 1, uint32_t frames = kFrames)
	{
		const uint32_t channels = ring_.format().channels;
		samples_.resize(size_t{channels} * frames);
		planes_.resize(channels);
		for (int i = 0; i < packets; ++i) {
			for (uint32_t channel = 0; channel < channels; ++channel) {
				float *plane = samples_.data() + size_t{channel} * frames;
				for (uint32_t frame = 0; frame < frames; ++frame) {
					plane[frame] = sampleOf(sent_ + frame, channel);
				}
				planes_[channel] = reinterpret_cast<const uint8_t *>(plane);
			}
			push(planes_, frames);
		}
	}

	// As long as the others, but its samples do not reach the ring.
	void sendWithoutSamples() { push({}, kFrames); }

	// Sends nothing for this long.
	void rest(Nanoseconds length) { now_ += length; }

	// As rest(), but what comes then goes on from what came before.
	void stall(Nanoseconds length) { late_ += length; }

	// What comes from here on plays this much later than it arrives. libobs only sees a change
	// from an offset that was not zero.
	void setOffset(Nanoseconds offset) { offset_ = offset; }

	// When the next packet arrives.
	Nanoseconds now() const { return now_ + late_; }

private:
	void push(std::span<const uint8_t *const> planes, uint32_t frames)
	{
		CapturedAudio packet;
		packet.frames = frames;
		packet.rawTime = static_cast<uint64_t>(now_.count());
		packet.arrival = now();
		packet.syncOffset = offset_;
		ring_.push(packet, planes);
		now_ += framesToTime(frames, ring_.format().sampleRate);
		sent_ += frames;
	}

	RawAudioRing &ring_;
	std::vector<float> samples_;
	std::vector<const uint8_t *> planes_;
	Nanoseconds now_ = kStart;
	Nanoseconds late_{0};
	Nanoseconds offset_{0};
	uint64_t sent_ = 0;
};

// The fake encoder with a watch on what it is given, which fails when it is told to.
class WatchedEncoder final : public AudioEncoder {
public:
	// What the calls answer from now on.
	AudioEncodeStatus startAnswer = AudioEncodeStatus::Ok;
	AudioEncodeStatus encodeAnswer = AudioEncodeStatus::Ok;
	AudioEncodeStatus finishAnswer = AudioEncodeStatus::Ok;
	// Before the packets of the next encode() comes one that no ring takes.
	bool givesEmptyPacket = false;
	// Called by every encode() that does not fail.
	std::function<void()> onEncode;
	// Called by every finish(), before the last packets of the run come.
	std::function<void()> onFinish;

	int starts = 0;
	int finishes = 0;
	uint64_t frames = 0;
	// The number of the first frame of the last run that got any.
	uint64_t firstFrame = 0;
	// A sample of a run was not the one after those before it.
	bool wrongSamples = false;

	AudioEncodeStatus start(const AudioFormat &format, Nanoseconds time) noexcept override
	{
		++starts;
		framesInRun_ = 0;
		if (startAnswer != AudioEncodeStatus::Ok) {
			end();
			return startAnswer;
		}
		return fake_.start(format, time);
	}

	std::shared_ptr<const AudioRun> run() const noexcept override { return fake_.run(); }

	AudioEncodeStatus encode(std::span<const float *const> planes, uint32_t count,
				 AudioPacketSink &sink) noexcept override
	{
		if (encodeAnswer != AudioEncodeStatus::Ok) {
			end();
			return encodeAnswer;
		}
		if (framesInRun_ == 0) {
			firstFrame = static_cast<uint64_t>(planes.front()[0]) / 8;
		}
		for (uint32_t channel = 0; channel < planes.size(); ++channel) {
			for (uint32_t frame = 0; frame < count; ++frame) {
				wrongSamples = wrongSamples ||
					       planes[channel][frame] !=
						       sampleOf(firstFrame + framesInRun_ + frame, channel);
			}
		}
		framesInRun_ += count;
		frames += count;
		if (onEncode) {
			onEncode();
		}
		if (givesEmptyPacket) {
			givesEmptyPacket = false;
			sink.take({});
		}
		return fake_.encode(planes, count, sink);
	}

	AudioEncodeStatus finish(AudioPacketSink &sink) noexcept override
	{
		++finishes;
		if (onFinish) {
			onFinish();
		}
		if (finishAnswer != AudioEncodeStatus::Ok) {
			end();
			return finishAnswer;
		}
		return fake_.finish(sink);
	}

private:
	// Ends the run without its last packets, as a failure does.
	void end() noexcept
	{
		tapeloop::test::CollectedAudio lost;
		fake_.encode({}, 0, lost);
	}

	FakeAudioEncoder fake_;
	uint64_t framesInRun_ = 0;
};

// The samples of a run that a ring holds, from the first one heard on.
struct HeldRun {
	Nanoseconds start{0};
	int64_t samples = 0;

	bool operator==(const HeldRun &) const = default;
};

// The runs in the ring, once it has been seen that each packet is under the run it was encoded
// in, at its time, and right after the one before it.
std::vector<HeldRun> heldRuns(const AudioRing &ring)
{
	std::vector<HeldRun> runs;
	const AudioRun *last = nullptr;
	bool right = true;
	for (const std::shared_ptr<const AudioBlock> &block : ring.clip(Nanoseconds::min(), Nanoseconds::max())) {
		if (&block->run() != last) {
			last = &block->run();
			runs.push_back({last->start, -kPacket});
		}
		for (size_t i = 0; i < block->packets().size(); ++i) {
			const AudioPacketRecord &packet = block->packets()[i];
			const std::optional<HeldSamples> held = FakeAudioEncoder::heldSamples(block->packetData(i));
			right = right && held && held->runStart == last->start &&
				packet.time == last->timeOf(held->first) && held->first == runs.back().samples;
			runs.back().samples += packet.samples;
		}
	}
	CHECK(right);
	return runs;
}

// A feed with a source at one end and a ring at the other.
struct Rig {
	explicit Rig(AudioFormat format = kStereo) : feed(format, encoder, ring), source(feed.captured()) {}

	// Drains after each packet, as when the audio thread keeps up.
	void play(int packets)
	{
		for (int i = 0; i < packets; ++i) {
			source.send();
			drain();
		}
	}

	void drain() { feed.drain(source.now()); }

	void switchOn() { feed.setOn(true, source.now()); }

	// Also has the feed take what was captured.
	void switchOff()
	{
		feed.setOn(false, source.now());
		drain();
	}

	AudioRing ring;
	WatchedEncoder encoder;
	AudioFeed feed;
	Source source;
};

} // namespace

TEST_CASE("An audio feed that is off only times the audio")
{
	Rig rig;
	rig.play(200);
	CHECK(rig.feed.intakeStats().packets == 200);
	CHECK(rig.feed.intakeStats().lastTime == rig.source.now() - kLength);
	CHECK(rig.encoder.starts == 0);
	CHECK(rig.ring.stats().packetCount == 0);

	const AudioFeedStats stats = rig.feed.stats();
	CHECK(stats.runs == 0);
	CHECK(stats.packets == 0);
	CHECK(stats.refused == 0);
	CHECK(stats.encoderFailures == 0);
	CHECK(stats.lastFailure == AudioEncodeStatus::Ok);
	CHECK(stats.framesLeftOut == 0);
}

TEST_CASE("Every time an audio feed goes on a run starts, though the source never stopped")
{
	// Else everything waits for one drain, with all the changes.
	const bool drainsOften = GENERATE(true, false);
	Rig rig;
	const auto play = [&](int packets) {
		rig.source.send(packets);
		if (drainsOften) {
			rig.drain();
		}
	};

	play(20);
	const Nanoseconds first = rig.source.now();
	rig.switchOn();
	play(50);
	rig.feed.setOn(false, rig.source.now());
	play(20);
	const Nanoseconds second = rig.source.now();
	rig.switchOn();
	play(50);
	rig.switchOff();

	// The very first packet of the source. Not one of those that started a run.
	CHECK(rig.feed.intakeStats().discontinuities == 1);
	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{first, 50 * kFrames}, {second, 50 * kFrames}});
	CHECK(rig.encoder.starts == 2);
	CHECK(rig.encoder.finishes == 2);
	CHECK_FALSE(rig.encoder.wrongSamples);

	const AudioFeedStats stats = rig.feed.stats();
	CHECK(stats.runs == 2);
	CHECK(stats.packets == rig.ring.stats().packetCount);
	CHECK(stats.framesLeftOut == 0);
}

TEST_CASE("An audio feed is on for what arrives from one change to the next")
{
	Rig rig;
	SECTION("The packet that arrives with the change is after it")
	{
		rig.source.send(5);
		const Nanoseconds on = rig.source.now();
		rig.source.send(20);
		const Nanoseconds off = rig.source.now();
		rig.source.send(5);
		rig.feed.setOn(true, on);
		rig.feed.setOn(false, off);
		rig.drain();
		CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{on, 20 * kFrames}});
	}
	SECTION("The one that arrives just before it is not")
	{
		rig.source.send(5);
		const Nanoseconds on = rig.source.now();
		rig.source.send(20);
		const Nanoseconds off = rig.source.now();
		rig.source.send(5);
		rig.feed.setOn(true, on + 1ns);
		rig.feed.setOn(false, off + 1ns);
		rig.drain();
		CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{on + kLength, 20 * kFrames}});
	}
	SECTION("A packet that arrived before the change can come out after it was seen")
	{
		const Nanoseconds on = rig.source.now() + kLength + 1ns;
		rig.feed.setOn(true, on);
		rig.drain();
		rig.source.send(12);
		rig.switchOff();
		CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{kStart + 2 * kLength, 10 * kFrames}});
	}
	CHECK_FALSE(rig.encoder.wrongSamples);
}

TEST_CASE("Switching an audio feed off gives the ring what the encoder held")
{
	Rig rig;
	rig.switchOn();
	rig.play(100);
	const std::vector<HeldRun> before = heldRuns(rig.ring);
	REQUIRE(before.size() == 1);
	CHECK(before.front().samples < 100 * kFrames);

	// The source sends nothing more.
	rig.switchOff();
	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{kStart, 100 * kFrames}});
	rig.drain();
	CHECK(rig.encoder.finishes == 1);
}

TEST_CASE("The end of the audio reaches the ring once its source falls silent")
{
	Rig rig;
	rig.switchOn();
	rig.play(100);
	const Nanoseconds lastArrival = rig.source.now() - kLength;
	rig.feed.drain(lastArrival + kAudioRunIdle - 1ns);
	CHECK(rig.encoder.finishes == 0);
	CHECK(heldRuns(rig.ring).front().samples < 100 * kFrames);

	rig.feed.drain(lastArrival + kAudioRunIdle);
	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{kStart, 100 * kFrames}});
	rig.feed.drain(lastArrival + 1h);
	CHECK(rig.encoder.finishes == 1);
	CHECK(rig.encoder.starts == 1);
	CHECK(rig.feed.stats().encoderFailures == 0);
}

TEST_CASE("The ring expects more audio until its source has been silent as long as ends a run")
{
	Rig rig;
	CHECK_FALSE(rig.ring.reach().more);
	rig.play(10);
	CHECK_FALSE(rig.ring.reach().more);
	rig.switchOn();
	rig.play(100);
	CHECK(rig.ring.reach().more);
	const Nanoseconds lastArrival = rig.source.now() - kLength;
	rig.feed.drain(lastArrival + kAudioRunIdle - 1ns);
	CHECK(rig.ring.reach().more);

	// By then it has all the audio, but for the nanosecond its packets' times can be rounded by.
	rig.feed.drain(lastArrival + kAudioRunIdle);
	CHECK_FALSE(rig.ring.reach().more);
	CHECK(rig.ring.reach().until >= rig.source.now() - 1ns);

	rig.source.stall(1h);
	rig.play(1);
	CHECK(rig.ring.reach().more);
	rig.switchOff();
	CHECK_FALSE(rig.ring.reach().more);
}

TEST_CASE("The ring expects more audio until the last packets of a run are in it")
{
	Rig rig;
	rig.switchOn();
	rig.play(100);
	bool expectedMore = false;
	rig.encoder.onFinish = [&] {
		expectedMore = rig.ring.reach().more;
	};
	SECTION("as its source falls silent")
	{
		rig.feed.drain(rig.source.now() - kLength + kAudioRunIdle);
	}
	SECTION("as it is switched off")
	{
		rig.switchOff();
	}
	CHECK(rig.encoder.finishes == 1);
	CHECK(expectedMore);
	CHECK_FALSE(rig.ring.reach().more);
}

TEST_CASE("The ring expects more audio while its source sends what has to be left out")
{
	Rig rig;
	rig.switchOn();
	rig.play(100);
	for (int i = 0; i < 100; ++i) {
		rig.source.sendWithoutSamples();
		rig.drain();
	}
	CHECK(rig.feed.stats().framesLeftOut == 100 * kFrames);
	CHECK(rig.ring.reach().more);
}

TEST_CASE("The ring expects no more audio while the encoder waits to be tried again")
{
	Rig rig;
	rig.switchOn();
	rig.play(100);
	rig.encoder.encodeAnswer = AudioEncodeStatus::Failed;
	rig.play(1);
	CHECK_FALSE(rig.ring.reach().more);
	rig.encoder.encodeAnswer = AudioEncodeStatus::Ok;
	rig.play(98);
	CHECK_FALSE(rig.ring.reach().more);
	rig.play(2);
	CHECK(rig.encoder.starts == 2);
	CHECK(rig.ring.reach().more);
}

TEST_CASE("Packets without audio do not keep the end of what came before them")
{
	Rig rig;
	rig.switchOn();
	rig.play(100);
	for (Nanoseconds silent{0}; silent < kAudioRunIdle; silent += kLength) {
		rig.source.send(1, 0);
		rig.source.rest(kLength);
		rig.drain();
	}
	CHECK(rig.feed.intakeStats().packets > 100);
	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{kStart, 100 * kFrames}});
}

TEST_CASE("Audio that goes on after a silence is all kept once, in its place")
{
	// Packets of a whole number of nanoseconds, and others.
	const AudioFormat format = GENERATE(kStereo, AudioFormat{44100, 2, 2});
	const uint32_t frames = GENERATE(kFrames, 500u, 1024u);
	constexpr int kStalls = 20;
	CAPTURE(format.sampleRate, frames);
	Rig rig(format);
	rig.switchOn();
	for (int i = 0; i < kStalls; ++i) {
		rig.source.send(40, frames);
		rig.drain();
		rig.source.stall(kAudioRunIdle);
		rig.drain();
	}
	// The source never said that anything was missing.
	CHECK(rig.feed.intakeStats().discontinuities == 1);
	CHECK(rig.feed.stats().framesLeftOut == 0);
	CHECK_FALSE(rig.encoder.wrongSamples);
	const std::vector<HeldRun> runs = heldRuns(rig.ring);
	REQUIRE(runs.size() == kStalls);
	for (size_t i = 0; i < runs.size(); ++i) {
		CHECK(runs[i].samples == int64_t{40} * frames);
		const Nanoseconds start = kStart + framesToTime(uint64_t{40} * frames * i, format.sampleRate);
		CHECK(runs[i].start == start);
	}
}

TEST_CASE("An audio source that sends in bursts keeps its run")
{
	Rig rig;
	rig.switchOn();
	for (int i = 0; i < 100; ++i) {
		rig.source.send(30);
		rig.drain();
		// Nothing for just less than what ends a run, counted from the last packet.
		rig.source.stall(kAudioRunIdle - kLength - 1ns);
		rig.drain();
	}
	rig.switchOff();
	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{kStart, 3000 * kFrames}});
	CHECK(rig.encoder.starts == 1);
}

TEST_CASE("An audio feed switched off during a drain keeps all that came before")
{
	constexpr int kWaiting = 5;
	constexpr int kPackets = static_cast<int>(RawAudioRing::kPacketCapacity) + kWaiting;
	Rig rig;
	rig.switchOn();
	int sent = kWaiting;
	// One comes for each that is encoded, so the drain ends with some still in the ring.
	rig.encoder.onEncode = [&] {
		if (sent < kPackets) {
			rig.source.send();
			if (++sent == kPackets) {
				rig.feed.setOn(false, rig.source.now());
			}
		}
	};
	rig.source.send(kWaiting);
	rig.drain();
	REQUIRE(sent == kPackets);
	rig.drain();
	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{kStart, int64_t{kPackets} * kFrames}});
	CHECK(rig.encoder.finishes == 1);
}

TEST_CASE("Setting an audio feed to what it is changes nothing")
{
	Rig rig;
	rig.feed.setOn(false, rig.source.now());
	rig.play(5);
	const Nanoseconds start = rig.source.now();
	for (int i = 0; i < 50; ++i) {
		rig.switchOn();
		rig.play(1);
	}
	rig.switchOff();
	rig.switchOff();
	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{start, 50 * kFrames}});
	CHECK(rig.encoder.starts == 1);
	CHECK(rig.encoder.finishes == 1);
}

TEST_CASE("An audio feed ends up as it was last set, however often that was")
{
	for (int changes = 1; changes <= 40; ++changes) {
		CAPTURE(changes);
		Rig rig;
		bool on = false;
		for (int i = 0; i < changes; ++i) {
			on = !on;
			rig.feed.setOn(on, rig.source.now());
			rig.source.send();
		}
		rig.drain();
		// No more than eight changes wait, of which every other one starts a run.
		CHECK(rig.encoder.starts == std::min((changes + 1) / 2, 4));

		const uint64_t before = rig.encoder.frames;
		rig.play(10);
		CHECK(rig.encoder.frames == before + (on ? 10 * kFrames : 0));
		rig.feed.setOn(!on, rig.source.now());
		rig.play(10);
		rig.switchOff();
		CHECK(rig.encoder.frames == before + 10 * kFrames);
	}
}

TEST_CASE("An audio feed starts a run at every hole of the source")
{
	Rig rig;
	rig.switchOn();
	rig.play(50);
	rig.source.rest(200ms);
	const Nanoseconds second = rig.source.now();
	rig.play(30);
	// The samples of this one are missing, so what comes after it does not go on from before.
	rig.source.sendWithoutSamples();
	rig.drain();
	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{kStart, 50 * kFrames}, {second, 30 * kFrames}});
	const Nanoseconds third = rig.source.now();
	rig.play(20);
	rig.switchOff();

	CHECK(heldRuns(rig.ring) ==
	      std::vector<HeldRun>{{kStart, 50 * kFrames}, {second, 30 * kFrames}, {third, 20 * kFrames}});
	CHECK_FALSE(rig.encoder.wrongSamples);
	CHECK(rig.feed.stats().runs == 3);
	CHECK(rig.feed.stats().framesLeftOut == kFrames);
}

TEST_CASE("Audio that moves back takes the place of what the feed gave the ring before")
{
	Rig rig;
	rig.source.setOffset(100ms);
	rig.switchOn();
	rig.play(100);
	const Nanoseconds back = rig.source.now();
	rig.source.setOffset(0ms);
	rig.play(50);
	rig.switchOff();

	// 900 ms and what is left of the packet they end in.
	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{kStart + 100ms, 43 * kPacket}, {back, 50 * kFrames}});
}

TEST_CASE("An audio feed gives the encoder every sample of every channel")
{
	const AudioFormat format = GENERATE(AudioFormat{44100, 1, 1}, kStereo, AudioFormat{48000, 8, 8});
	const uint32_t frames = GENERATE(uint32_t{1}, kFrames, 1024u, 1025u, 5000u);
	CAPTURE(format.channels, frames);
	Rig rig(format);
	rig.switchOn();
	rig.source.send(10, frames);
	rig.switchOff();
	CHECK(rig.encoder.frames == uint64_t{10} * frames);
	CHECK_FALSE(rig.encoder.wrongSamples);
	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{kStart, int64_t{10} * frames}});
}

TEST_CASE("After a packet the ring refuses the next audio starts a run")
{
	Rig rig;
	rig.switchOn();
	rig.play(100);
	const int64_t held = heldRuns(rig.ring).front().samples;
	rig.encoder.givesEmptyPacket = true;
	// It is encoded in five pieces, and only the first of them gets to the encoder.
	rig.source.send(1, 5000);
	const Nanoseconds second = rig.source.now();
	rig.source.send(20);
	rig.switchOff();

	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{kStart, held}, {second, 20 * kFrames}});
	const AudioFeedStats stats = rig.feed.stats();
	CHECK(stats.refused == 1);
	CHECK(stats.runs == 2);
	CHECK(stats.packets == rig.ring.stats().packetCount);
	CHECK(stats.framesLeftOut == 5000 - 1024);
	CHECK(stats.encoderFailures == 0);
	// The encoder still held some of the first run, which no longer had where to go.
	CHECK(rig.encoder.finishes == 1);
}

TEST_CASE("Whatever an audio feed has no memory for, what is in the ring is right")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail one by one here");
	}
	bool refusedPacket = false;
	bool refusedRun = false;
	bool encoderFailed = false;
	bool triggered = true;
	for (size_t skip = 0; triggered; ++skip) {
		CAPTURE(skip);
		Rig rig;
		rig.source.setOffset(100ms);
		rig.switchOn();
		rig.play(100);
		// A run in place of the end of the one before, which takes a copy of what stays.
		rig.source.setOffset(0ms);
		rig.source.send(80);
		{
			const AllocationFailure failure(skip);
			rig.drain();
			triggered = failure.triggered();
		}
		const AudioFeedStats failed = rig.feed.stats();
		rig.play(120);
		rig.switchOff();

		const std::vector<HeldRun> runs = heldRuns(rig.ring);
		REQUIRE(runs.size() >= 2);
		CHECK(runs.front().start == kStart + 100ms);
		// What came after the failure is all there.
		const Nanoseconds length = framesToTime(static_cast<uint64_t>(runs.back().samples), 48000);
		CHECK(runs.back().start + length == rig.source.now());
		CHECK_FALSE(rig.encoder.wrongSamples);
		// It was not given the next packet of a run after one it had no room for.
		CHECK(rig.ring.stats().refusedPackets == 0);
		if (triggered) {
			CHECK(failed.refused + failed.encoderFailures == 1);
			// The run that could not start is tried again with the next packet.
			refusedRun = refusedRun || (failed.refused == 1 && failed.framesLeftOut == kFrames &&
						    runs.back().start == kStart + 1010ms);
			refusedPacket = refusedPacket || (failed.refused == 1 && failed.runs == 3);
			encoderFailed = encoderFailed || failed.lastFailure == AudioEncodeStatus::OutOfMemory;
		} else {
			CHECK(rig.feed.stats().refused == 0);
			CHECK(rig.feed.stats().framesLeftOut == 0);
		}
	}
	CHECK(refusedPacket);
	CHECK(refusedRun);
	CHECK(encoderFailed);
}

TEST_CASE("An audio encoder that cannot start is tried once a second")
{
	Rig rig;
	rig.encoder.startAnswer = AudioEncodeStatus::Unsupported;
	rig.switchOn();
	rig.play(250);
	CHECK(rig.encoder.starts == 3);
	AudioFeedStats stats = rig.feed.stats();
	CHECK(stats.encoderFailures == 3);
	CHECK(stats.lastFailure == AudioEncodeStatus::Unsupported);
	CHECK(stats.runs == 0);
	CHECK(stats.framesLeftOut == 250 * kFrames);
	CHECK(rig.ring.stats().packetCount == 0);

	rig.encoder.startAnswer = AudioEncodeStatus::Ok;
	rig.play(100);
	rig.switchOff();
	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{kStart + 3s, 50 * kFrames}});
	stats = rig.feed.stats();
	CHECK(stats.encoderFailures == 3);
	CHECK(stats.lastFailure == AudioEncodeStatus::Unsupported);
	CHECK(stats.framesLeftOut == 300 * kFrames);
}

TEST_CASE("An audio encoder that fails in a run is tried again a second later")
{
	Rig rig;
	rig.switchOn();
	rig.play(100);
	const int64_t held = heldRuns(rig.ring).front().samples;
	rig.encoder.encodeAnswer = AudioEncodeStatus::Failed;
	rig.play(1);
	rig.encoder.encodeAnswer = AudioEncodeStatus::Ok;
	rig.play(149);
	rig.switchOff();

	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{kStart, held}, {kStart + 2s, 50 * kFrames}});
	const AudioFeedStats stats = rig.feed.stats();
	CHECK(stats.encoderFailures == 1);
	CHECK(stats.lastFailure == AudioEncodeStatus::Failed);
	CHECK(stats.refused == 0);
	CHECK(stats.framesLeftOut == 100 * kFrames);
}

TEST_CASE("An audio encoder that fails to end a run is tried again a second later")
{
	Rig rig;
	rig.switchOn();
	rig.play(100);
	const int64_t held = heldRuns(rig.ring).front().samples;
	rig.encoder.finishAnswer = AudioEncodeStatus::Failed;
	Nanoseconds failed = kStart + 1100ms;
	SECTION("Which the audio after a hole ends")
	{
		rig.source.rest(100ms);
		rig.play(1);
	}
	SECTION("Which ends because nothing comes")
	{
		failed = kStart + 2s;
		rig.source.rest(1s);
		rig.drain();
		rig.play(1);
	}
	rig.encoder.finishAnswer = AudioEncodeStatus::Ok;
	rig.play(149);
	rig.switchOff();

	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{kStart, held}, {failed + 1s, 50 * kFrames}});
	CHECK(rig.feed.stats().encoderFailures == 1);
	CHECK(rig.feed.stats().framesLeftOut == 100 * kFrames);
}

TEST_CASE("Switching an audio feed on forgets that the encoder failed")
{
	Rig rig;
	rig.switchOn();
	rig.encoder.startAnswer = AudioEncodeStatus::Failed;
	rig.play(1);
	rig.encoder.startAnswer = AudioEncodeStatus::Ok;
	rig.switchOff();
	const Nanoseconds second = rig.source.now();
	rig.switchOn();
	rig.play(20);
	rig.switchOff();
	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{second, 20 * kFrames}});
}

TEST_CASE("Audio with a hole at every packet does not start a run at each")
{
	Rig rig;
	const auto playHoles = [&](int packets) {
		for (int i = 0; i < packets; ++i) {
			rig.source.setOffset(i % 2 == 0 ? 20ms : 40ms);
			rig.play(1);
		}
	};
	rig.switchOn();
	playHoles(10);
	CHECK(rig.feed.stats().runs == 10);
	CHECK(rig.feed.stats().framesLeftOut == 0);
	// The ten in a row, and one each time that 100 ms have passed since the first.
	playHoles(990);
	CHECK(rig.feed.intakeStats().discontinuities == 1000);
	CHECK(rig.feed.stats().runs == 109);
	CHECK(rig.encoder.starts == 109);
	CHECK(rig.feed.stats().framesLeftOut == 891 * kFrames);
	playHoles(1);
	CHECK(rig.feed.stats().runs == 110);
	CHECK_FALSE(rig.encoder.wrongSamples);

	// Once the holes stop, all is kept again from the next run on, which can be the first.
	rig.play(110);
	const uint64_t leftOut = rig.feed.stats().framesLeftOut;
	CHECK(leftOut <= 901 * kFrames);
	rig.play(300);
	CHECK(rig.feed.stats().framesLeftOut == leftOut);

	// The time without them allows for ten in a row again, and no more.
	const uint64_t runs = rig.feed.stats().runs;
	playHoles(104);
	CHECK(rig.feed.stats().runs == runs + 20);

	// And the first audio after a change starts one however many there were.
	rig.switchOff();
	const Nanoseconds last = rig.source.now() + 40ms;
	rig.switchOn();
	rig.play(20);
	rig.switchOff();
	CHECK(heldRuns(rig.ring).back() == HeldRun{last, 20 * kFrames});
}

TEST_CASE("Every hole of an audio source that has ten in a second starts a run")
{
	Rig rig;
	rig.switchOn();
	for (int i = 0; i < 300; ++i) {
		rig.source.setOffset(i % 2 == 0 ? 20ms : 40ms);
		rig.play(10);
	}
	rig.switchOff();
	CHECK(rig.feed.stats().runs == 300);
	CHECK(rig.feed.stats().framesLeftOut == 0);
	CHECK(rig.encoder.frames == 3000 * kFrames);
}

TEST_CASE("Audio that is left out takes the place of what the ring held for its time")
{
	Rig rig;
	rig.source.setOffset(100ms);
	rig.switchOn();
	rig.play(100);
	rig.source.setOffset(0ms);
	SECTION("Because the encoder failed")
	{
		rig.encoder.startAnswer = AudioEncodeStatus::Failed;
		rig.play(20);
	}
	SECTION("Because its samples were lost")
	{
		rig.source.sendWithoutSamples();
		rig.drain();
	}
	// The packet that has the end of the 900 ms before it is whole.
	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{kStart + 100ms, 43 * kPacket}});

	rig.encoder.startAnswer = AudioEncodeStatus::Ok;
	rig.source.rest(1s);
	const Nanoseconds next = rig.source.now();
	rig.play(20);
	rig.switchOff();
	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{kStart + 100ms, 43 * kPacket}, {next, 20 * kFrames}});
}

TEST_CASE("Audio that is left out takes the place of a run that had only its priming")
{
	Rig rig;
	rig.source.setOffset(100ms);
	rig.switchOn();
	rig.play(5);
	REQUIRE(rig.ring.stats().packetCount == 1);
	// The run cannot be finished, and what comes next plays 5 ms before where it started.
	rig.encoder.finishAnswer = AudioEncodeStatus::Failed;
	rig.source.setOffset(45ms);
	rig.play(1);
	CHECK(rig.feed.stats().framesLeftOut == kFrames);
	CHECK(rig.ring.stats().packetCount == 0);
}

TEST_CASE("Audio that is left out takes the place of what another feed gave the ring")
{
	Rig rig;
	rig.source.setOffset(100ms);
	rig.switchOn();
	rig.play(100);
	rig.switchOff();
	REQUIRE(heldRuns(rig.ring) == std::vector<HeldRun>{{kStart + 100ms, 100 * kFrames}});

	WatchedEncoder encoder;
	encoder.startAnswer = AudioEncodeStatus::Failed;
	AudioFeed feed(kStereo, encoder, rig.ring);
	Source source(feed.captured());
	source.rest(1s);
	feed.setOn(true, source.now());
	source.send(20);
	feed.drain(source.now());
	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{kStart + 100ms, 43 * kPacket}});
}

TEST_CASE("Audio that is left out takes its place later if there was no memory for it")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail one by one here");
	}
	Rig rig;
	rig.source.setOffset(100ms);
	rig.switchOn();
	rig.play(100);
	rig.source.setOffset(0ms);
	rig.encoder.startAnswer = AudioEncodeStatus::Failed;
	{
		const AllocationFailure failure;
		rig.play(1);
		CHECK(failure.triggered());
	}
	CHECK(rig.feed.stats().refused == 1);
	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{kStart + 100ms, 100 * kFrames}});
	rig.play(1);
	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{kStart + 100ms, 43 * kPacket}});
}

TEST_CASE("Audio that is left out after what the ring holds leaves it as it is")
{
	Rig rig;
	rig.switchOn();
	rig.play(100);
	rig.encoder.startAnswer = AudioEncodeStatus::Failed;
	rig.source.rest(100ms);
	rig.play(20);
	CHECK(heldRuns(rig.ring) == std::vector<HeldRun>{{kStart, 100 * kFrames}});
	// None but that of the audio.
	CHECK(rig.ring.stats().runs == 1);
}

TEST_CASE("An audio feed allocates nothing of its own")
{
	if (!tapeloop::test::kAllocationHooks) {
		SKIP("operator new cannot be replaced under this sanitizer");
	}
	Rig rig;
	rig.source.setOffset(100ms);
	rig.source.send();
	size_t whileOff = 0;
	for (int i = 0; i < 500; ++i) {
		rig.source.send(2);
		const AllocationCounter counter;
		rig.drain();
		whileOff += counter.count();
	}
	CHECK(whileOff == 0);

	rig.switchOn();
	rig.play(100);
	size_t switching = 0;
	size_t blocks = 0;
	size_t most = 0;
	for (int i = 0; i < 5000; ++i) {
		rig.source.send();
		const AllocationCounter counter;
		rig.switchOn();
		switching += counter.count();
		rig.drain();
		if (counter.count() > 0) {
			++blocks;
		}
		most = std::max(most, counter.count());
	}
	CHECK(switching == 0);
	// What the ring needs for each block it fills, and nothing between two of them.
	CHECK(blocks <= 5000 * kFrames / (kPacket * kAudioBlockPackets) + 1);
	if (tapeloop::test::kExactAllocationCounts) {
		CHECK(most <= 5);
	}
	CHECK(rig.feed.stats().framesLeftOut == 0);

	// Audio that is left out in place of what the ring holds takes it away once.
	rig.source.setOffset(0ms);
	rig.encoder.startAnswer = AudioEncodeStatus::Failed;
	rig.play(1);
	rig.source.send(5);
	const AllocationCounter leavingOut;
	rig.drain();
	CHECK(leavingOut.count() == 0);
	CHECK(rig.feed.stats().framesLeftOut == 6 * kFrames);
}

TEST_CASE("An audio feed needs a format")
{
	AudioRing ring;
	WatchedEncoder encoder;
	CHECK_THROWS_AS(AudioFeed(AudioFormat{}, encoder, ring), std::invalid_argument);
}

TEST_CASE("An audio feed is switched, read and drained by a thread each")
{
	constexpr int kPackets = 3000;
	Rig rig;
	std::atomic<bool> captured{false};
	std::atomic<bool> done{false};
	std::atomic<int64_t> now{kStart.count()};

	std::thread writer([&] {
		for (int i = 0; i < kPackets; ++i) {
			if (i % 40 == 0) {
				rig.source.rest(100ms);
			}
			rig.source.send();
			now.store(rig.source.now().count());
			// Never more than the ring can hold, so nothing is lost.
			while (rig.feed.intakeStats().packets + 100 < static_cast<uint64_t>(i)) {
				std::this_thread::yield();
			}
		}
		captured.store(true);
	});
	std::thread drainer([&] {
		while (!done.load()) {
			rig.feed.drain(Nanoseconds{now.load()});
			std::this_thread::yield();
		}
		rig.feed.drain(Nanoseconds{now.load()});
	});

	// The user interface's thread, which also lets go of audio and cuts replays.
	bool on = false;
	uint64_t runs = 0;
	bool counted = true;
	while (!captured.load()) {
		const Nanoseconds time{now.load()};
		on = !on;
		rig.feed.setOn(on, time);
		rig.ring.evict(time - 2s, time);
		const auto clip = rig.ring.clip(time - 1s, time);
		const AudioFeedStats stats = rig.feed.stats();
		counted = counted && stats.runs >= runs && clip.size() < 1000;
		runs = stats.runs;
		std::this_thread::yield();
	}
	rig.feed.setOn(true, Nanoseconds{now.load()});
	rig.feed.setOn(false, Nanoseconds{now.load()} + 1ns);
	done.store(true);
	writer.join();
	drainer.join();

	CHECK(counted);
	CHECK(rig.feed.intakeStats().packets == kPackets);
	CHECK(rig.feed.intakeStats().losses.total() == 0);
	CHECK_FALSE(rig.encoder.wrongSamples);
	const std::vector<HeldRun> held = heldRuns(rig.ring);
	CHECK(rig.feed.stats().refused == 0);
	CHECK(rig.encoder.finishes == rig.encoder.starts);

	// It goes on as before.
	const Nanoseconds last = rig.source.now();
	rig.switchOn();
	rig.play(20);
	rig.switchOff();
	CHECK(heldRuns(rig.ring).back() == HeldRun{last, 20 * kFrames});
	CHECK(heldRuns(rig.ring).size() == held.size() + 1);
}
