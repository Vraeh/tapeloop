// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioTimeline.hpp"

#include "AllocationCounter.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AudioChunk;
using tapeloop::AudioSink;
using tapeloop::AudioTick;
using tapeloop::AudioTimeline;
using tapeloop::kMaxPcmChannels;
using tapeloop::Nanoseconds;
using tapeloop::PcmFormat;
using tapeloop::PcmProvider;
using tapeloop::Rational;
using tapeloop::rescale;

namespace {

constexpr Nanoseconds kFirstTick = 100s;
constexpr Nanoseconds kClipStart = 40s;
constexpr PcmFormat kStereo{48'000, 2, 2};

Nanoseconds timeOf(int64_t frames, uint32_t sampleRate)
{
	return Nanoseconds{rescale(frames, {1, static_cast<int32_t>(sampleRate)}, tapeloop::kNanosecondTimebase)};
}

Nanoseconds distance(Nanoseconds a, Nanoseconds b)
{
	return a < b ? b - a : a - b;
}

// The number of a frame as a sample. A float counts exactly up to 2^24, about six minutes
// at 48 kHz.
float encoded(int64_t frame, size_t channel)
{
	return static_cast<float>(frame + 1) * (channel % 2 == 0 ? 1.0f : -1.0f);
}

struct Read {
	int64_t first = 0;
	int64_t frames = 0;
};

// Every sample tells its frame and the sign of its channel.
class NumberedPcm final : public PcmProvider {
public:
	explicit NumberedPcm(PcmFormat format) : format_(format) {}

	PcmFormat format() const noexcept override { return format_; }
	void read(int64_t first, size_t frames, float *const *planes) noexcept override
	{
		++reads;
		lastRead = {first, static_cast<int64_t>(frames)};
		for (size_t channel = 0; fill && channel < format_.channels; ++channel) {
			for (size_t frame = 0; frame < frames; ++frame) {
				planes[channel][frame] = encoded(first + static_cast<int64_t>(frame), channel);
			}
		}
	}

	bool fill = true;
	int reads = 0;
	Read lastRead;

private:
	PcmFormat format_;
};

struct Pushed {
	AudioChunk chunk;
	Read read;
	// Whether every sample is the one that was read for its place.
	bool intact = true;
};

// Keeps the chunks of the last tick, in memory reserved beforehand.
class Recorder final : public AudioSink {
public:
	explicit Recorder(const NumberedPcm &pcm) : pcm_(pcm) { chunks.reserve(512); }

	void push(const AudioChunk &chunk) noexcept override
	{
		if (chunks.size() == chunks.capacity()) {
			++lost;
			return;
		}
		Pushed pushed{chunk, pcm_.lastRead};
		for (size_t channel = 0; pcm_.fill && channel < chunk.channels; ++channel) {
			for (uint32_t frame = 0; frame < chunk.frames; ++frame) {
				pushed.intact = pushed.intact && chunk.planes[channel][frame] ==
									 encoded(pushed.read.first + frame, channel);
			}
		}
		chunks.push_back(pushed);
	}

	Nanoseconds end() const
	{
		const AudioChunk &last = chunks.back().chunk;
		return last.time + timeOf(last.frames, last.sampleRate);
	}
	int64_t frames() const
	{
		int64_t total = 0;
		for (const Pushed &pushed : chunks) {
			total += pushed.chunk.frames;
		}
		return total;
	}

	std::vector<Pushed> chunks;
	int lost = 0;

private:
	const NumberedPcm &pcm_;
};

// Ten seconds of clip played at 1x and 60 fps from half a second in.
AudioTick playingTick(NumberedPcm &pcm)
{
	AudioTick tick;
	tick.videoTime = kFirstTick;
	tick.interval = Nanoseconds{16'666'667};
	tick.withAudio = true;
	tick.shown = 1;
	tick.clipStart = kClipStart;
	tick.clipEnd = kClipStart + 10s;
	tick.position = kClipStart + 500ms;
	tick.playing = true;
	tick.pcm = &pcm;
	return tick;
}

void playFor(AudioTick &tick, Nanoseconds elapsed)
{
	tick.videoTime += elapsed;
	tick.position += elapsed;
}

} // namespace

TEST_CASE("AudioTimeline plays a clip contiguous to the sample with each frame at its time")
{
	const uint32_t sampleRate = GENERATE(48'000u, 44'100u);
	CAPTURE(sampleRate);
	NumberedPcm pcm({sampleRate, 2, 2});
	Recorder recorder(pcm);
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);

	const int64_t firstFrame = sampleRate / 2;
	int64_t frames = 0;
	for (int i = 0; i < 400; ++i) {
		recorder.chunks.clear();
		timeline.tick(tick, recorder);
		REQUIRE_FALSE(recorder.chunks.empty());
		for (const Pushed &pushed : recorder.chunks) {
			REQUIRE(pushed.chunk.sampleRate == sampleRate);
			REQUIRE(pushed.chunk.time == kFirstTick + timeOf(frames, sampleRate));
			REQUIRE(pushed.read.first == firstFrame + frames);
			REQUIRE(pushed.read.frames == pushed.chunk.frames);
			REQUIRE(pushed.intact);
			frames += pushed.chunk.frames;
		}
		playFor(tick, tick.interval);
	}
}

TEST_CASE("AudioTimeline does not drift over an hour of ticks")
{
	const uint32_t sampleRate = GENERATE(48'000u, 44'100u);
	const Rational frameTime = GENERATE(Rational{1, 60}, Rational{1001, 60'000});
	CAPTURE(sampleRate, frameTime.den);
	NumberedPcm pcm({sampleRate, 2, 2});
	pcm.fill = false;
	Recorder recorder(pcm);
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.clipEnd = kClipStart + 2h;
	const Nanoseconds position = tick.position;

	// The playhead adds up times that a float carried, a few nanoseconds off each.
	Nanoseconds noise{0};
	int64_t frames = 0;
	bool contiguous = true;
	bool consecutive = true;
	Nanoseconds furthest{0};
	const int64_t firstFrame = sampleRate / 2;
	const int64_t ticks = rescale(3600, {1, 1}, frameTime);
	for (int64_t i = 0; i < ticks; ++i) {
		const Nanoseconds elapsed{rescale(i, frameTime, tapeloop::kNanosecondTimebase)};
		noise += Nanoseconds{i % 3 == 0 ? 2 : -1} + Nanoseconds{i % 2};
		tick.videoTime = kFirstTick + elapsed;
		tick.position = position + elapsed + noise;
		recorder.chunks.clear();
		timeline.tick(tick, recorder);
		for (const Pushed &pushed : recorder.chunks) {
			contiguous = contiguous && pushed.chunk.time == kFirstTick + timeOf(frames, sampleRate);
			consecutive = consecutive && pushed.read.first == firstFrame + frames;
			frames += pushed.chunk.frames;
			const Nanoseconds wanted = tick.position + (pushed.chunk.time - tick.videoTime);
			const Nanoseconds played = kClipStart + timeOf(pushed.read.first, sampleRate);
			furthest = std::max(furthest, distance(wanted, played));
		}
	}
	CHECK(contiguous);
	CHECK(consecutive);
	CHECK(furthest < 1ms);
	const Nanoseconds horizon = tick.videoTime + 2 * tick.interval;
	CHECK(distance(kFirstTick + timeOf(frames, sampleRate), horizon) <= timeOf(1, sampleRate));
}

TEST_CASE("AudioTimeline pushes up to two intervals after the video time")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder(pcm);
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	const Nanoseconds frame = timeOf(1, kStereo.sampleRate);

	for (const Nanoseconds interval : {Nanoseconds{16'666'667}, Nanoseconds{33'366'667}, Nanoseconds{8'333'333}}) {
		tick.interval = interval;
		for (int i = 0; i < 20; ++i) {
			recorder.chunks.clear();
			timeline.tick(tick, recorder);
			// The first ticks after a shorter interval still have audio ahead.
			if (!recorder.chunks.empty()) {
				CHECK(distance(recorder.end(), tick.videoTime + 2 * interval) <= frame);
			} else {
				CHECK(i < 8);
			}
			playFor(tick, interval);
		}
	}
}

TEST_CASE("AudioTimeline brings an interval no video has into range")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder(pcm);
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);

	SECTION("too short")
	{
		tick.interval = GENERATE(Nanoseconds{0}, Nanoseconds{-1}, Nanoseconds::min());
		timeline.tick(tick, recorder);
		REQUIRE_FALSE(recorder.chunks.empty());
		CHECK(recorder.end() == kFirstTick + 2ms);
	}
	SECTION("too long")
	{
		tick.interval = GENERATE(Nanoseconds{10s}, Nanoseconds::max());
		timeline.tick(tick, recorder);
		REQUIRE_FALSE(recorder.chunks.empty());
		CHECK(recorder.end() > kFirstTick + 1s);
		CHECK(recorder.end() < kFirstTick + 2s);
	}
	CHECK(recorder.lost == 0);
}

TEST_CASE("AudioTimeline splits what it pushes into bounded chunks")
{
	const PcmFormat format = GENERATE(PcmFormat{48'000, 1, 1}, PcmFormat{44'100, 6, 6}, PcmFormat{192'000, 8, 8});
	CAPTURE(format.channels);
	NumberedPcm pcm(format);
	Recorder recorder(pcm);
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.interval = 500ms;

	timeline.tick(tick, recorder);
	CHECK(recorder.lost == 0);
	CHECK(recorder.frames() == format.sampleRate);
	int64_t frames = 0;
	for (const Pushed &pushed : recorder.chunks) {
		REQUIRE(pushed.chunk.frames > 0);
		REQUIRE(pushed.chunk.frames <= AudioTimeline::kMaxChunkFrames);
		REQUIRE(pushed.chunk.time == kFirstTick + timeOf(frames, format.sampleRate));
		REQUIRE(pushed.intact);
		REQUIRE(pushed.chunk.sampleRate == format.sampleRate);
		REQUIRE(pushed.chunk.channels == format.channels);
		REQUIRE(pushed.chunk.layout == format.layout);
		for (size_t channel = 0; channel < kMaxPcmChannels; ++channel) {
			REQUIRE((pushed.chunk.planes[channel] != nullptr) == (channel < format.channels));
		}
		frames += pushed.chunk.frames;
	}
}

TEST_CASE("AudioTimeline is silent unless the replay plays forward at 1x with audio")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder(pcm);
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);

	SECTION("without audio in this airing")
	{
		tick.withAudio = false;
	}
	SECTION("without a provider")
	{
		tick.pcm = nullptr;
	}
	SECTION("paused")
	{
		tick.playing = false;
	}
	SECTION("scrubbing")
	{
		tick.scrubbing = true;
	}
	SECTION("at another rate")
	{
		tick.rate = GENERATE(0, 500, 999, 1001, -1000, std::numeric_limits<int32_t>::min());
	}
	for (int i = 0; i < 5; ++i) {
		timeline.tick(tick, recorder);
		playFor(tick, tick.interval);
	}
	CHECK(recorder.chunks.empty());
	CHECK(pcm.reads == 0);
}

TEST_CASE("AudioTimeline is silent with a format it cannot play")
{
	const PcmFormat format =
		GENERATE(PcmFormat{0, 2, 2}, PcmFormat{48'000, 0, 0}, PcmFormat{48'000, 9, 2},
			 PcmFormat{AudioTimeline::kMaxSampleRate + 1, 2, 2},
			 PcmFormat{std::numeric_limits<uint32_t>::max(), std::numeric_limits<uint32_t>::max(), 2});
	CAPTURE(format.sampleRate, format.channels);
	NumberedPcm pcm(format);
	Recorder recorder(pcm);
	AudioTimeline timeline;

	timeline.tick(playingTick(pcm), recorder);
	CHECK(recorder.chunks.empty());
	CHECK(pcm.reads == 0);
}

TEST_CASE("AudioTimeline is silent when the playhead is not within a clip")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder(pcm);
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);

	SECTION("an empty clip")
	{
		tick.clipEnd = tick.clipStart;
		tick.position = tick.clipStart;
	}
	SECTION("a clip that ends before its start")
	{
		tick.clipEnd = tick.clipStart - 1s;
		tick.position = GENERATE(kClipStart, kClipStart - 500ms, kClipStart - 1s);
	}
	SECTION("before the clip")
	{
		tick.position = tick.clipStart - 1ns;
	}
	SECTION("on its last time")
	{
		tick.position = tick.clipEnd;
	}
	timeline.tick(tick, recorder);
	CHECK(recorder.chunks.empty());
	CHECK(pcm.reads == 0);
}

TEST_CASE("AudioTimeline plays nothing past the end of the clip")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder(pcm);
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.position = tick.clipEnd - 100ms;

	for (int i = 0; i < 10; ++i) {
		timeline.tick(tick, recorder);
		playFor(tick, tick.interval);
	}
	REQUIRE_FALSE(recorder.chunks.empty());
	CHECK(recorder.frames() == 4'800);
	CHECK(recorder.chunks.back().read.first + recorder.chunks.back().read.frames == 480'000);
	CHECK(recorder.end() == kFirstTick + 100ms);
}

TEST_CASE("AudioTimeline stays within the range of the clock at its ends")
{
	NumberedPcm pcm(kStereo);
	pcm.fill = false;
	Recorder recorder(pcm);
	AudioTimeline timeline;
	const std::array extremes{Nanoseconds::min(),      Nanoseconds::min() + 1ns, Nanoseconds{-1},   Nanoseconds{0},
				  Nanoseconds::max() - 1s, Nanoseconds::max() - 1ns, Nanoseconds::max()};

	for (const Nanoseconds videoTime : extremes) {
		for (const Nanoseconds clipStart : extremes) {
			for (const Nanoseconds position : extremes) {
				for (const Nanoseconds clipEnd : extremes) {
					AudioTick tick = playingTick(pcm);
					tick.videoTime = videoTime;
					tick.clipStart = clipStart;
					tick.position = position;
					tick.clipEnd = clipEnd;
					recorder.chunks.clear();
					timeline.tick(tick, recorder);
					REQUIRE(recorder.lost == 0);
					REQUIRE(recorder.frames() <= 1'601);
					for (const Pushed &pushed : recorder.chunks) {
						REQUIRE(pushed.chunk.time >= videoTime);
						REQUIRE(pushed.read.first >= 0);
					}
				}
			}
		}
	}
}

TEST_CASE("AudioTimeline follows the playhead when it jumps and not when it wavers")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder(pcm);
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	timeline.tick(tick, recorder);
	const Nanoseconds end = recorder.end();
	const int64_t next = pcm.lastRead.first + pcm.lastRead.frames;
	playFor(tick, tick.interval);
	recorder.chunks.clear();

	SECTION("within the tolerance the frames go on")
	{
		tick.position += GENERATE(Nanoseconds{4'900us}, Nanoseconds{-4'900us});
		timeline.tick(tick, recorder);
		REQUIRE_FALSE(recorder.chunks.empty());
		CHECK(recorder.chunks.front().read.first == next);
	}
	SECTION("past it they come from where the playhead will be")
	{
		const Nanoseconds jump =
			GENERATE(Nanoseconds{6ms}, Nanoseconds{-6ms}, Nanoseconds{3s}, Nanoseconds{-400ms});
		tick.position += jump;
		timeline.tick(tick, recorder);
		REQUIRE_FALSE(recorder.chunks.empty());
		const Nanoseconds wanted = tick.position + (end - tick.videoTime) - kClipStart;
		CHECK(distance(timeOf(recorder.chunks.front().read.first, kStereo.sampleRate), wanted) <=
		      timeOf(1, kStereo.sampleRate));
	}
	CHECK(recorder.chunks.front().chunk.time == end);
}

TEST_CASE("AudioTimeline starts what is shown next where the last audio ended")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder(pcm);
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	timeline.tick(tick, recorder);
	const Nanoseconds end = recorder.end();
	playFor(tick, tick.interval);
	const Nanoseconds ahead = end - tick.videoTime;

	SECTION("another clip at the same place of its own")
	{
		// Close enough that only the number tells them apart.
		tick.shown = 2;
		tick.position += 3ms;
		recorder.chunks.clear();
		timeline.tick(tick, recorder);
		REQUIRE_FALSE(recorder.chunks.empty());
		CHECK(recorder.chunks.front().chunk.time == end);
		CHECK(distance(timeOf(pcm.lastRead.first, kStereo.sampleRate), tick.position + ahead - kClipStart) <=
		      timeOf(1, kStereo.sampleRate));
	}
	SECTION("another format")
	{
		NumberedPcm other({44'100, 1, 1});
		Recorder others(other);
		tick.shown = GENERATE(uint64_t{1}, uint64_t{2});
		tick.pcm = &other;
		timeline.tick(tick, others);
		REQUIRE_FALSE(others.chunks.empty());
		const Pushed &first = others.chunks.front();
		CHECK(first.chunk.time == end);
		CHECK(first.chunk.sampleRate == 44'100);
		CHECK(first.chunk.channels == 1);
		CHECK(first.intact);
		CHECK(distance(timeOf(first.read.first, 44'100), tick.position + ahead - kClipStart) <=
		      timeOf(1, 44'100));
		CHECK(distance(others.end(), tick.videoTime + 2 * tick.interval) <= timeOf(1, 44'100));
	}
}

TEST_CASE("AudioTimeline starts again on its tick and never goes back in time")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder(pcm);
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	timeline.tick(tick, recorder);
	const Nanoseconds end = recorder.end();
	recorder.chunks.clear();

	Nanoseconds start{0};
	SECTION("a pause shorter than the audio already pushed")
	{
		playFor(tick, tick.interval);
		tick.playing = false;
		timeline.tick(tick, recorder);
		REQUIRE(recorder.chunks.empty());
		tick.videoTime += 1ms;
		tick.playing = true;
		start = end;
	}
	SECTION("a longer pause")
	{
		tick.playing = false;
		timeline.tick(tick, recorder);
		REQUIRE(recorder.chunks.empty());
		tick.videoTime += 1s;
		tick.playing = true;
		start = tick.videoTime;
	}
	SECTION("a stall while playing")
	{
		playFor(tick, 1s);
		start = tick.videoTime;
	}
	timeline.tick(tick, recorder);
	REQUIRE_FALSE(recorder.chunks.empty());
	const Pushed &first = recorder.chunks.front();
	CHECK(first.chunk.time == start);
	CHECK(distance(timeOf(first.read.first, kStereo.sampleRate),
		       tick.position + (start - tick.videoTime) - kClipStart) <= timeOf(1, kStereo.sampleRate));
}

TEST_CASE("AudioTimeline does not allocate in a tick")
{
	NumberedPcm pcm({48'000, 8, 8});
	Recorder recorder(pcm);
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.interval = 100ms;

	size_t allocations = 0;
	{
		const tapeloop::test::AllocationCounter counter;
		for (int i = 0; i < 12; ++i) {
			timeline.tick(tick, recorder);
			playFor(tick, i == 5 ? Nanoseconds{1s} : tick.interval);
			tick.shown = i < 8 ? 1 : 2;
		}
		allocations = counter.count();
	}
	CHECK(allocations == 0);
	CHECK(recorder.lost == 0);
	CHECK_FALSE(recorder.chunks.empty());
}
