// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioIntake.hpp"

#include "AllocationCounter.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <random>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AudioFormat;
using tapeloop::AudioIntake;
using tapeloop::AudioIntakeStats;
using tapeloop::CapturedAudio;
using tapeloop::kNoAudioAfter;
using tapeloop::Nanoseconds;
using tapeloop::noAudioReceived;
using tapeloop::RawAudioLosses;
using tapeloop::RawAudioPacket;
using tapeloop::RawAudioRing;
using tapeloop::TimedAudio;
using tapeloop::TimedAudioSink;

namespace {

constexpr AudioFormat kStereo{48000, 2, 2};
constexpr uint32_t kFrames = 480;
constexpr Nanoseconds kLength = 10ms;
constexpr Nanoseconds kStart = 100s;

// A source on the OBS clock whose packets of 10 ms follow each other to the sample.
class Source {
public:
	explicit Source(RawAudioRing &ring) : ring_(ring) {}

	void send(int packets = 1)
	{
		for (int i = 0; i < packets; ++i) {
			push(kFrames);
			now_ += kLength;
		}
	}

	// As long as the others, but its samples do not reach the ring.
	void sendWithoutSamples()
	{
		CapturedAudio packet = next();
		packet.frames = kFrames;
		ring_.push(packet, {});
		now_ += kLength;
	}

	void sendWithoutFrames(Nanoseconds offset = 0ns) { push(0, offset); }

	void sendWithOffset(Nanoseconds offset)
	{
		push(kFrames, offset);
		now_ += kLength;
	}

	// One that the clock cannot place, because it came before the OBS clock started.
	void sendFromNowhere()
	{
		CapturedAudio packet = next();
		packet.frames = kFrames;
		packet.arrival = -1ns;
		ring_.push(packet, planes());
		now_ += kLength;
	}

	Nanoseconds now() const { return now_; }

private:
	void push(uint32_t frames, Nanoseconds offset = 0ns)
	{
		CapturedAudio packet = next();
		packet.frames = frames;
		packet.syncOffset = offset;
		ring_.push(packet, planes());
	}

	CapturedAudio next() const
	{
		CapturedAudio packet;
		packet.rawTime = static_cast<uint64_t>(now_.count());
		packet.arrival = now_;
		return packet;
	}

	std::array<const uint8_t *, 2> planes() const
	{
		const auto *samples = reinterpret_cast<const uint8_t *>(samples_.data());
		return {samples, samples};
	}

	RawAudioRing &ring_;
	std::array<float, kFrames> samples_{};
	Nanoseconds now_ = kStart;
};

} // namespace

TEST_CASE("Audio that follows on is taken in as one run")
{
	AudioIntake intake(kStereo);
	Source source(intake.ring());
	const AudioIntakeStats before = intake.stats();
	CHECK(before.packets == 0);
	CHECK(before.runs == 0);
	CHECK_FALSE(before.lastArrival);
	CHECK_FALSE(before.lastTime);

	source.send(3);
	CHECK(intake.stats().packets == 0);
	intake.drain();
	CHECK(intake.ring().front() == nullptr);
	source.send(2);
	intake.drain();

	const AudioIntakeStats stats = intake.stats();
	CHECK(stats.packets == 5);
	CHECK(stats.frames == 5 * kFrames);
	CHECK(stats.runs == 1);
	CHECK(stats.discontinuities == 1);
	CHECK(stats.losses.samples == 0);
	CHECK(stats.losses.packets == 0);
	CHECK(stats.lastArrival == source.now() - kLength);
	CHECK(stats.lastTime == source.now() - kLength);

	intake.drain();
	CHECK(intake.stats().packets == 5);
}

TEST_CASE("Captured audio can arrive as the OBS clock starts")
{
	AudioIntake intake(kStereo);
	intake.ring().push(CapturedAudio{}, {});
	intake.drain();
	CHECK(intake.stats().lastArrival == 0ns);
}

TEST_CASE("The audio after lost samples is a discontinuity, once")
{
	AudioIntake intake(kStereo);
	Source source(intake.ring());
	source.send(2);
	source.sendWithoutSamples();
	source.sendWithoutSamples();
	intake.drain();

	AudioIntakeStats stats = intake.stats();
	CHECK(stats.packets == 4);
	CHECK(stats.frames == 2 * kFrames);
	CHECK(stats.discontinuities == 1);
	CHECK(stats.losses.samples == 2);
	// The source delivered them all the same.
	CHECK(stats.lastArrival == source.now() - kLength);

	// A packet without frames has nothing to mark, so the one after it still is.
	source.sendWithoutFrames();
	intake.drain();
	CHECK(intake.stats().discontinuities == 1);
	source.send();
	intake.drain();
	CHECK(intake.stats().discontinuities == 2);

	source.send(3);
	intake.drain();
	stats = intake.stats();
	CHECK(stats.frames == 6 * kFrames);
	CHECK(stats.discontinuities == 2);
	CHECK(stats.runs == 1);
}

TEST_CASE("A packet without frames is no discontinuity in captured audio")
{
	AudioIntake intake(kStereo);
	Source source(intake.ring());
	source.sendWithoutFrames();
	intake.drain();
	CHECK(intake.stats().packets == 1);
	CHECK(intake.stats().runs == 0);
	CHECK(intake.stats().lastArrival == kStart);
	CHECK_FALSE(intake.stats().lastTime);

	source.send();
	source.sendWithoutFrames();
	source.send();
	intake.drain();
	const AudioIntakeStats stats = intake.stats();
	CHECK(stats.packets == 4);
	CHECK(stats.frames == 2 * kFrames);
	CHECK(stats.runs == 1);
	CHECK(stats.discontinuities == 1);
}

TEST_CASE("Audio that has no place on the clock leaves a gap in what was captured")
{
	AudioIntake intake(kStereo);
	Source source(intake.ring());
	source.send();
	source.sendFromNowhere();
	intake.drain();
	CHECK(intake.stats().lastTime == kStart);
	source.send(2);
	intake.drain();
	const AudioIntakeStats stats = intake.stats();
	CHECK(stats.packets == 4);
	CHECK(stats.frames == 3 * kFrames);
	CHECK(stats.runs == 1);
	CHECK(stats.discontinuities == 2);
}

TEST_CASE("The audio after a packet of which nothing is left is a new run")
{
	AudioIntake intake(kStereo);
	Source source(intake.ring());
	for (size_t i = 0; i < RawAudioRing::kPacketCapacity; ++i) {
		source.sendWithoutFrames();
	}
	source.send();
	intake.drain();
	CHECK(intake.stats().runs == 0);
	CHECK(intake.stats().losses.packets == 1);

	source.send(2);
	intake.drain();
	CHECK(intake.stats().runs == 1);

	for (size_t i = 0; i < RawAudioRing::kPacketCapacity; ++i) {
		source.sendWithoutFrames();
	}
	source.send();
	intake.drain();
	source.send(2);
	intake.drain();
	const AudioIntakeStats stats = intake.stats();
	CHECK(stats.packets == 2 * RawAudioRing::kPacketCapacity + 4);
	CHECK(stats.frames == 4 * kFrames);
	CHECK(stats.runs == 2);
	CHECK(stats.discontinuities == 2);
	CHECK(stats.losses.packets == 2);
	CHECK(stats.losses.total() == stats.losses.samples + 2);
	CHECK(stats.losses.samples == 0);
}

TEST_CASE("Captured audio of another source is a new run")
{
	AudioIntake intake(kStereo);
	Source source(intake.ring());
	source.send(2);
	intake.ring().startSource();
	source.send(2);
	intake.drain();
	AudioIntakeStats stats = intake.stats();
	CHECK(stats.runs == 2);
	CHECK(stats.discontinuities == 2);

	// One that never got any samples through had a run all the same.
	intake.ring().startSource();
	source.sendWithoutSamples();
	intake.drain();
	CHECK(intake.stats().runs == 3);
	intake.ring().startSource();
	source.send();
	intake.drain();
	stats = intake.stats();
	CHECK(stats.runs == 4);
	CHECK(stats.discontinuities == 3);
	CHECK(stats.frames == 5 * kFrames);
}

TEST_CASE("The clock is told of the captured packets without frames too")
{
	// libobs moves the audio for a new sync offset only if there was another before, and it
	// was the packet without frames that brought the first.
	AudioIntake intake(kStereo);
	Source source(intake.ring());
	source.send();
	source.sendWithoutFrames(5ms);
	source.sendWithOffset(20ms);
	intake.drain();
	CHECK(intake.stats().discontinuities == 2);
}

TEST_CASE("Captured audio goes on with its time while its samples are there")
{
	class Sink final : public TimedAudioSink {
	public:
		explicit Sink(const RawAudioRing &ring) : ring_(ring) {}

		void take(const TimedAudio &audio, const RawAudioPacket &packet) noexcept override
		{
			CHECK(ring_.front() == &packet);
			CHECK(audio.rawTime == packet.captured.rawTime);
			CHECK(audio.time == packet.captured.arrival);
			float sample = 0.0f;
			CHECK(ring_.copySamples(0, 0, {&sample, 1}) == (packet.samplesLost ? 0 : 1));
			taken.push_back({audio.time, audio.discontinuity, packet.samplesLost});
		}

		struct Taken {
			Nanoseconds time{0};
			bool discontinuity = false;
			bool samplesLost = false;

			bool operator==(const Taken &) const = default;
		};
		std::vector<Taken> taken;

	private:
		const RawAudioRing &ring_;
	};

	AudioIntake intake(kStereo);
	Source source(intake.ring());
	Sink sink(intake.ring());
	source.send(2);
	source.sendWithoutSamples();
	source.sendWithoutFrames();
	source.send(2);
	intake.drain(&sink);
	CHECK(sink.taken == std::vector<Sink::Taken>{{kStart, true, false},
						     {kStart + 10ms, false, false},
						     {kStart + 20ms, false, true},
						     {kStart + 30ms, true, false},
						     {kStart + 40ms, false, false}});

	// One without a time is only counted.
	source.sendFromNowhere();
	intake.drain(&sink);
	CHECK(sink.taken.size() == 5);
	CHECK(intake.stats().packets == 7);
}

TEST_CASE("Draining captured audio ends even if more keeps coming")
{
	constexpr uint64_t kFull = RawAudioRing::kPacketCapacity;
	AudioIntake intake(kStereo);
	// A packet got in while a drain still had some of the first ones to take. One that did not
	// stop there would take it too, and end only because the writer sends no more after it.
	std::atomic<bool> cameIn{false};
	std::atomic<bool> done{false};
	std::thread writer([&] {
		Source source(intake.ring());
		while (!cameIn && !done) {
			const uint64_t lost = intake.ring().losses().packets;
			source.sendWithoutFrames();
			cameIn = intake.ring().losses().packets == lost && intake.stats().packets % kFull != 0;
		}
	});
	// On a busy machine the writer can be off the CPU for a whole drain, which then says
	// nothing. With one CPU for both threads that can be every drain.
	uint64_t taken = kFull;
	for (int round = 0; round < 2'000 && taken == kFull; ++round) {
		// The first loss can be of a packet that found the ring full before the last drain
		// and is counted only now. After the second the ring is full.
		const uint64_t lost = intake.ring().losses().packets;
		while (!cameIn && intake.ring().losses().packets < lost + 2) {
			std::this_thread::yield();
		}
		if (cameIn) {
			break;
		}
		const uint64_t before = intake.stats().packets;
		intake.drain();
		taken = intake.stats().packets - before;
	}
	done = true;
	writer.join();
	REQUIRE(taken == kFull);
	if (!cameIn) {
		SKIP("no packet came in during a drain");
	}
}

TEST_CASE("Taking in captured audio allocates nothing and cannot throw")
{
	STATIC_REQUIRE(noexcept(std::declval<AudioIntake &>().drain()));
	STATIC_REQUIRE(noexcept(std::declval<const AudioIntake &>().stats()));
	if (!tapeloop::test::kAllocationHooks) {
		SKIP("the thread sanitizer keeps operator new to itself");
	}
	AudioIntake intake(kStereo);
	Source source(intake.ring());
	size_t allocations = 0;
	{
		const tapeloop::test::AllocationCounter counter;
		for (int i = 0; i < 300; ++i) {
			source.send(2);
			source.sendWithoutSamples();
			source.sendWithoutFrames();
			intake.ring().startSource();
			intake.drain();
		}
		allocations = counter.count();
	}
	CHECK(allocations == 0);
	CHECK(intake.stats().packets == 1200);
}

TEST_CASE("Audio cannot be taken in without a format")
{
	CHECK_THROWS_AS(AudioIntake(AudioFormat{}), std::invalid_argument);
}

TEST_CASE("No audio is received once five seconds pass without a packet")
{
	STATIC_REQUIRE(kNoAudioAfter == 5s);
	STATIC_REQUIRE(noexcept(noAudioReceived(Nanoseconds{}, Nanoseconds{}, std::nullopt)));
	constexpr Nanoseconds kSince = 100s;

	SECTION("from the start, when none has come")
	{
		CHECK_FALSE(noAudioReceived(kSince, kSince, std::nullopt));
		CHECK_FALSE(noAudioReceived(kSince + kNoAudioAfter - 1ns, kSince, std::nullopt));
		CHECK(noAudioReceived(kSince + kNoAudioAfter, kSince, std::nullopt));
		CHECK(noAudioReceived(kSince + 1h, kSince, std::nullopt));
	}
	SECTION("from the last one")
	{
		constexpr Nanoseconds kLast = kSince + 20s;
		CHECK_FALSE(noAudioReceived(kLast, kSince, kLast));
		CHECK_FALSE(noAudioReceived(kLast + kNoAudioAfter - 1ns, kSince, kLast));
		CHECK(noAudioReceived(kLast + kNoAudioAfter, kSince, kLast));
	}
	SECTION("from the start, when the last one was the source before's")
	{
		for (const Nanoseconds last : {kSince - 1ns, kSince - kNoAudioAfter, kSince - 1h, Nanoseconds(0)}) {
			CAPTURE(last.count());
			CHECK_FALSE(noAudioReceived(kSince, kSince, last));
			CHECK_FALSE(noAudioReceived(kSince + kNoAudioAfter - 1ns, kSince, last));
			CHECK(noAudioReceived(kSince + kNoAudioAfter, kSince, last));
		}
	}
	SECTION("and not before the start or the last one")
	{
		CHECK_FALSE(noAudioReceived(kSince - 1h, kSince, std::nullopt));
		CHECK_FALSE(noAudioReceived(kSince + 10s, kSince, kSince + 11s));
	}
	SECTION("when the clock starts at zero")
	{
		CHECK_FALSE(noAudioReceived(0ns, 0ns, std::nullopt));
		CHECK_FALSE(noAudioReceived(0ns, 0ns, 0ns));
		CHECK_FALSE(noAudioReceived(kNoAudioAfter - 1ns, 0ns, 0ns));
		CHECK(noAudioReceived(kNoAudioAfter, 0ns, 0ns));
		CHECK(noAudioReceived(0ns, -kNoAudioAfter, std::nullopt));
	}
	SECTION("at the ends of the clock")
	{
		constexpr Nanoseconds kFirst = Nanoseconds::min();
		constexpr Nanoseconds kEnd = Nanoseconds::max();
		CHECK(noAudioReceived(kEnd, kFirst, std::nullopt));
		CHECK(noAudioReceived(kEnd, kFirst, kFirst));
		CHECK_FALSE(noAudioReceived(kEnd, kFirst, kEnd));
		CHECK_FALSE(noAudioReceived(kFirst, kEnd, std::nullopt));
		CHECK_FALSE(noAudioReceived(kFirst, kFirst, kEnd));
	}
}

TEST_CASE("Captured audio is counted right while others write it and look at the numbers")
{
	constexpr uint32_t kSources = 3;
	constexpr int kPackets = 30'000;

	AudioIntake intake(kStereo);
	std::atomic<bool> written{false};
	std::atomic<bool> drained{false};
	std::thread reader([&] {
		bool lastRound = false;
		while (!lastRound) {
			// Before draining, so that what was written until then is taken.
			lastRound = written.load();
			intake.drain();
			std::this_thread::yield();
		}
		drained.store(true);
	});
	uint64_t backwards = 0;
	std::thread watcher([&] {
		AudioIntakeStats last;
		while (!drained.load()) {
			const AudioIntakeStats stats = intake.stats();
			if (stats.packets < last.packets || stats.frames < last.frames || stats.runs < last.runs ||
			    stats.discontinuities < last.discontinuities || stats.lastArrival < last.lastArrival) {
				++backwards;
			}
			last = stats;
			std::this_thread::yield();
		}
	});

	// What has to come out, told from the losses the ring counts at each packet.
	AudioIntakeStats expected;
	bool newRun = false;
	bool gap = false;
	std::mt19937 random(1);
	Source source(intake.ring());
	for (uint32_t i = 0; i < kSources; ++i) {
		// With the ring full a whole source can be lost, and each has to have its run.
		const auto deadline = std::chrono::steady_clock::now() + 10s;
		while (intake.stats().packets != expected.packets && std::chrono::steady_clock::now() < deadline) {
			std::this_thread::yield();
		}
		intake.ring().startSource();
		newRun = true;
		for (int packet = 0; packet < kPackets; ++packet) {
			const bool hasFrames = random() % 8 != 0;
			if (!hasFrames) {
				source.sendWithoutFrames();
			} else if (random() % 8 == 0) {
				source.sendWithoutSamples();
			} else {
				source.send();
			}
			const RawAudioLosses before = std::exchange(expected.losses, intake.ring().losses());
			if (expected.losses.packets != before.packets) {
				newRun = true;
				continue;
			}
			++expected.packets;
			expected.lastArrival = source.now() - (hasFrames ? kLength : 0ns);
			if (!hasFrames) {
				continue;
			}
			gap = gap || newRun;
			expected.runs += newRun ? 1 : 0;
			newRun = false;
			if (expected.losses.samples != before.samples) {
				gap = true;
				continue;
			}
			expected.frames += kFrames;
			expected.discontinuities += gap ? 1 : 0;
			gap = false;
		}
	}
	written.store(true);
	reader.join();
	watcher.join();

	const AudioIntakeStats stats = intake.stats();
	CHECK(backwards == 0);
	CHECK(stats.packets == expected.packets);
	CHECK(stats.frames == expected.frames);
	CHECK(stats.runs == expected.runs);
	CHECK(stats.discontinuities == expected.discontinuities);
	CHECK(stats.losses.samples == expected.losses.samples);
	CHECK(stats.losses.packets == expected.losses.packets);
	CHECK(stats.lastArrival == expected.lastArrival);
	CHECK(stats.runs >= kSources);
	CHECK(stats.losses.samples > 0);
}
