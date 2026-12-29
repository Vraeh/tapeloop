// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioTimeline.hpp"

#include "AllocationCounter.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <numbers>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AudioChunk;
using tapeloop::AudioSink;
using tapeloop::AudioTick;
using tapeloop::AudioTimeline;
using tapeloop::AudioTimelineConfig;
using tapeloop::kMaxPcmChannels;
using tapeloop::Nanoseconds;
using tapeloop::PcmFormat;
using tapeloop::PcmProvider;
using tapeloop::Rational;
using tapeloop::rescale;

namespace {

constexpr Nanoseconds kFirstTick = 100s;
constexpr Nanoseconds kInterval{16'666'667};
// Audio that does not continue starts at the tick after.
constexpr Nanoseconds kFirstStart = kFirstTick + kInterval;
constexpr Nanoseconds kClipStart = 40s;
constexpr PcmFormat kStereo{48'000, 2, 2};
// Ten milliseconds at 48 kHz.
constexpr int64_t kFade = 480;
// The frame at 48 kHz where a playing tick starts: half a second and an interval in.
constexpr int64_t kFirstFrame = 24'800;
// What libobs closes by itself, and a margin.
constexpr Nanoseconds kLibobsCloses = 70ms;
constexpr Nanoseconds kGap = kLibobsCloses + 10ms;
constexpr uint32_t kOutputRate = 48'000;
// What goes out ahead of a tick, past the two intervals.
constexpr Nanoseconds kLeadMargin = 1ms;

Nanoseconds timeOf(int64_t frames, uint32_t sampleRate)
{
	return Nanoseconds{rescale(frames, {1, static_cast<int32_t>(sampleRate)}, tapeloop::kNanosecondTimebase)};
}

// What the resampler of libobs holds back at a rate, and loses when the next one is made.
Nanoseconds lostTime(uint32_t sampleRate)
{
	return sampleRate == kOutputRate ? 0ns : timeOf(16, std::min(sampleRate, kOutputRate));
}

Nanoseconds distance(Nanoseconds a, Nanoseconds b)
{
	return a < b ? b - a : a - b;
}

// A raised cosine over a number of frames, from silence.
double fadeLevel(int64_t frame, int64_t frames)
{
	if (frame >= frames) {
		return 1.0;
	}
	return 0.5 -
	       0.5 * std::cos(std::numbers::pi * (static_cast<double>(frame) + 0.5) / static_cast<double>(frames));
}

// The most the gain may change from one frame to the next: the steepest place of the
// cosine, or of two of them that fall at once, which is less than a third steeper.
double steepest(int64_t fadeFrames, bool overlapping = false)
{
	return (overlapping ? 1.3 : 1.0) * std::numbers::pi / (2.0 * static_cast<double>(fadeFrames)) + 1e-6;
}

struct Read {
	int64_t first = 0;
	int64_t frames = 0;
};

// The even channels are constant and the odd ones count the frames, so what comes out tells
// the gain of each sample and the frame it was. A float counts exactly up to 2^24, about
// six minutes at 48 kHz.
class NumberedPcm final : public PcmProvider {
public:
	explicit NumberedPcm(PcmFormat format) : format_(format) {}

	static float scale(size_t channel) { return static_cast<float>(1 + channel / 2); }

	PcmFormat format() const noexcept override { return format_; }
	void read(int64_t first, size_t frames, float *const *planes) noexcept override
	{
		reads.push_back({first, static_cast<int64_t>(frames)});
		for (size_t channel = 0; fill && channel < format_.channels; ++channel) {
			for (size_t frame = 0; frame < frames; ++frame) {
				const int64_t number = first + static_cast<int64_t>(frame) + 1;
				planes[channel][frame] =
					scale(channel) * (channel % 2 == 0 ? 1.0f : static_cast<float>(number));
			}
		}
	}

	// Whether each read starts where the one before it ended.
	bool consecutive() const
	{
		return std::adjacent_find(reads.begin(), reads.end(), [](const Read &a, const Read &b) {
			       return a.first + a.frames != b.first;
		       }) == reads.end();
	}
	int64_t readEnd() const { return reads.back().first + reads.back().frames; }

	bool fill = true;
	std::vector<Read> reads;

private:
	PcmFormat format_;
};

struct Sample {
	Nanoseconds time{0};
	float gain = 0.0f;
	// The frame of the clip, or -1 for silence.
	int64_t frame = -1;
};

class Recorder final : public AudioSink {
public:
	void push(const AudioChunk &chunk) noexcept override
	{
		const PcmFormat format{chunk.sampleRate, chunk.channels, chunk.layout};
		const bool changes = format != format_;
		if (!chunks.empty() && chunk.time != end() - (changes ? lostTime(format_.sampleRate) : 0ns)) {
			contiguous = false;
			shortestGap = std::min(shortestGap, chunk.time - end());
		}
		if (chunks.empty() || chunk.time != end() || changes) {
			pieceStart_ = chunk.time;
			pieceFrames_ = 0;
		}
		pieceFrames_ += chunk.frames;
		frames += chunk.frames;
		format_ = format;
		chunks.push_back(chunk);
		for (uint32_t frame = 0; keepSamples && frame < chunk.frames; ++frame) {
			keep(chunk, frame);
		}
	}
	void clear()
	{
		chunks.clear();
		samples.clear();
		frames = 0;
		contiguous = true;
		shortestGap = Nanoseconds::max();
	}

	Nanoseconds end() const
	{
		return pieceStart_ + (pieceFrames_ == 0 ? 0ns : timeOf(pieceFrames_, format_.sampleRate));
	}
	// The largest change of gain between neighbours, from silence before the first.
	double largestStep() const
	{
		double largest = 0.0;
		float last = 0.0f;
		for (const Sample &sample : samples) {
			largest = std::max(largest, std::abs(static_cast<double>(sample.gain) - last));
			last = sample.gain;
		}
		return largest;
	}
	// The silent samples at the end.
	int64_t tail() const
	{
		const auto sounding = std::find_if(samples.rbegin(), samples.rend(),
						   [](const Sample &sample) { return sample.gain != 0.0f; });
		return sounding - samples.rbegin();
	}
	bool keepSamples = true;
	std::vector<AudioChunk> chunks;
	std::vector<Sample> samples;
	int64_t frames = 0;
	// Whether every chunk starts where the one before it ended, to the nanosecond.
	bool contiguous = true;
	// Negative when a chunk went back in time.
	Nanoseconds shortestGap = Nanoseconds::max();
	// Whether every channel has the gain of the first and the frame of the second.
	bool intact = true;

private:
	void keep(const AudioChunk &chunk, uint32_t frame)
	{
		Sample sample;
		sample.time = chunk.time + timeOf(frame, chunk.sampleRate);
		sample.gain = chunk.planes[0][frame];
		if (sample.gain != 0.0f && chunk.channels > 1) {
			sample.frame = std::llround(chunk.planes[1][frame] / sample.gain) - 1;
		}
		for (size_t channel = 0; channel < chunk.channels; ++channel) {
			const float number = channel % 2 == 0 ? 1.0f : static_cast<float>(sample.frame + 1);
			const float expected = sample.gain * number * NumberedPcm::scale(channel);
			const float actual = chunk.planes[channel][frame];
			intact = intact && std::abs(actual - expected) <= 1e-6f * std::abs(expected);
		}
		samples.push_back(sample);
	}

	Nanoseconds pieceStart_{0};
	int64_t pieceFrames_ = 0;
	PcmFormat format_;
};

// Where libobs takes the audio of a source to end. It moves a chunk stamped close to that
// end onto it, and counts the frames that came out of its resampler.
class LibobsEnd final : public AudioSink {
public:
	void push(const AudioChunk &chunk) noexcept override
	{
		const PcmFormat format{chunk.sampleRate, chunk.channels, chunk.layout};
		if (format != format_) {
			format_ = format;
			in_ = 0;
			out_ = 0;
		}
		const bool first = pushed == 0;
		const Nanoseconds off = distance(chunk.time, end);
		++pushed;
		if (first || off >= kLibobsCloses) {
			++kept;
			end = chunk.time;
		} else {
			furthest = std::max(furthest, off);
		}
		in_ += chunk.frames;
		const int64_t held = rescale(lostTime(chunk.sampleRate).count(), tapeloop::kNanosecondTimebase,
					     {1, static_cast<int32_t>(kOutputRate)});
		const int64_t out = std::max(
			rescale(in_, {static_cast<int32_t>(kOutputRate), static_cast<int32_t>(chunk.sampleRate)},
				{1, 1}) -
				held,
			int64_t{0});
		end += timeOf(out - out_, kOutputRate);
		out_ = out;
		soundEnd = chunk.planes[0][chunk.frames - 1] != 0.0f ? end + timeOf(held, kOutputRate) : soundEnd;
	}

	Nanoseconds end{0};
	// Where the last sound ends, once it is out of the resampler.
	Nanoseconds soundEnd{0};
	int pushed = 0;
	// The chunks that stayed at their own time.
	int kept = 0;
	// The most any other was moved.
	Nanoseconds furthest{0};

private:
	PcmFormat format_;
	int64_t in_ = 0;
	int64_t out_ = 0;
};

// Ten seconds of clip played at 1x and 60 fps from half a second in.
AudioTick playingTick(NumberedPcm &pcm)
{
	AudioTick tick;
	tick.videoTime = kFirstTick;
	tick.interval = kInterval;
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
	tick.position += Nanoseconds{elapsed.count() * tick.rate / 1000};
}

void playTicks(AudioTimeline &timeline, AudioTick &tick, AudioSink &sink, int ticks)
{
	for (int i = 0; i < ticks; ++i) {
		timeline.tick(tick, sink);
		playFor(tick, tick.interval);
	}
}

// Takes the rate from 1x to 0.25x and back, one change every some ticks.
void dragRate(AudioTimeline &timeline, AudioTick &tick, AudioSink &sink, Nanoseconds length, int each)
{
	const int64_t ticks = length / tick.interval;
	for (int64_t i = 0; i < ticks; ++i) {
		if (i % each == 0) {
			tick.rate = static_cast<int32_t>(250 + std::abs(ticks - 2 * i) * 750 / ticks);
		}
		playTicks(timeline, tick, sink, 1);
	}
	tick.rate = 1000;
}

// The frame a playhead at the tick's place reaches at a time.
int64_t frameAt(const AudioTick &tick, Nanoseconds time)
{
	const Nanoseconds ahead{rescale((time - tick.videoTime).count(), {tick.rate, 1000}, {1, 1})};
	return rescale((tick.position + ahead - tick.clipStart).count(), tapeloop::kNanosecondTimebase,
		       {1, static_cast<int32_t>(tick.pcm->format().sampleRate)});
}

} // namespace

TEST_CASE("AudioTimeline plays a clip contiguous to the sample with each frame at its time")
{
	const uint32_t sampleRate = GENERATE(48'000u, 44'100u);
	CAPTURE(sampleRate);
	NumberedPcm pcm({sampleRate, 2, 2});
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);

	int64_t frame = frameAt(tick, kFirstStart);
	for (int i = 0; i < 400; ++i) {
		const size_t before = recorder.chunks.size();
		timeline.tick(tick, recorder);
		REQUIRE(recorder.chunks.size() > before);
		playFor(tick, tick.interval);
	}
	CHECK(recorder.chunks.front().time == kFirstStart);
	CHECK(recorder.contiguous);
	CHECK(recorder.intact);
	CHECK(pcm.consecutive());
	bool inOrder = true;
	for (const Sample &sample : recorder.samples) {
		inOrder = inOrder && sample.frame == frame;
		++frame;
	}
	CHECK(inOrder);
}

TEST_CASE("AudioTimeline does not drift over an hour of ticks")
{
	const uint32_t sampleRate = GENERATE(48'000u, 44'100u);
	const Rational frameTime = GENERATE(Rational{1, 60}, Rational{1001, 60'000});
	CAPTURE(sampleRate, frameTime.den);
	NumberedPcm pcm({sampleRate, 2, 2});
	pcm.fill = false;
	Recorder recorder;
	recorder.keepSamples = false;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.clipEnd = kClipStart + 2h;
	const Nanoseconds position = tick.position;

	// The playhead adds up times that a float carried, a few nanoseconds off each.
	Nanoseconds noise{0};
	Nanoseconds furthest{0};
	const int64_t firstFrame = frameAt(tick, kFirstStart);
	const int64_t fade = sampleRate / 100;
	const int64_t ticks = rescale(3600, {1, 1}, frameTime);
	for (int64_t i = 0; i < ticks; ++i) {
		const Nanoseconds elapsed{rescale(i, frameTime, tapeloop::kNanosecondTimebase)};
		noise += Nanoseconds{i % 3 == 0 ? 2 : -1} + Nanoseconds{i % 2};
		tick.videoTime = kFirstTick + elapsed;
		tick.position = position + elapsed + noise;
		timeline.tick(tick, recorder);
		const Nanoseconds wanted = tick.position + (recorder.end() - tick.videoTime);
		const Nanoseconds played = kClipStart + timeOf(firstFrame + recorder.frames, sampleRate);
		furthest = std::max(furthest, distance(wanted, played));
	}
	CHECK(recorder.contiguous);
	CHECK(pcm.consecutive());
	CHECK(pcm.reads.front().first == firstFrame);
	CHECK(pcm.readEnd() == firstFrame + recorder.frames + fade);
	CHECK(furthest < 1ms);
	const Nanoseconds horizon = tick.videoTime + 2 * tick.interval + kLeadMargin;
	CHECK(distance(kFirstStart + timeOf(recorder.frames, sampleRate), horizon) <= timeOf(1, sampleRate));
}

TEST_CASE("AudioTimeline pushes up to two intervals and a margin after the video time")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	const Nanoseconds frame = timeOf(1, kStereo.sampleRate);

	for (const Nanoseconds interval : {Nanoseconds{16'666'667}, Nanoseconds{33'366'667}, Nanoseconds{8'333'333}}) {
		tick.interval = interval;
		for (int i = 0; i < 20; ++i) {
			const size_t before = recorder.chunks.size();
			timeline.tick(tick, recorder);
			// The first ticks after a shorter interval still have audio ahead.
			if (recorder.chunks.size() > before) {
				CHECK(distance(recorder.end(), tick.videoTime + 2 * interval + kLeadMargin) <= frame);
			} else {
				CHECK(i < 8);
			}
			playFor(tick, interval);
		}
	}
	CHECK(recorder.contiguous);
}

TEST_CASE("AudioTimeline reads each frame once and one fade further than it pushes")
{
	const PcmFormat format = GENERATE(PcmFormat{48'000, 2, 2}, PcmFormat{44'100, 2, 2}, PcmFormat{192'000, 2, 2});
	CAPTURE(format.sampleRate);
	NumberedPcm pcm(format);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);

	const int64_t first = frameAt(tick, kFirstTick + 20ms);
	for (int i = 0; i < 30; ++i) {
		// A shorter interval leaves some ticks with nothing to push.
		tick.interval = i < 15 ? 20ms : 5ms;
		timeline.tick(tick, recorder);
		playFor(tick, tick.interval);
		REQUIRE(pcm.readEnd() == first + recorder.frames + format.sampleRate / 100);
	}
	CHECK(pcm.reads.front().first == first);
	CHECK(pcm.consecutive());
}

TEST_CASE("AudioTimeline brings an interval no video has into range")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);

	SECTION("too short")
	{
		tick.interval = GENERATE(Nanoseconds{0}, Nanoseconds{-1}, Nanoseconds::min());
		timeline.tick(tick, recorder);
		REQUIRE_FALSE(recorder.chunks.empty());
		CHECK(recorder.end() == kFirstTick + 2ms + kLeadMargin);
	}
	SECTION("too long")
	{
		tick.interval = GENERATE(Nanoseconds{10s}, Nanoseconds::max());
		timeline.tick(tick, recorder);
		REQUIRE_FALSE(recorder.chunks.empty());
		CHECK(recorder.end() > kFirstTick + 1s);
		CHECK(recorder.end() < kFirstTick + 2s);
	}
}

TEST_CASE("AudioTimeline splits what it pushes into bounded chunks")
{
	const PcmFormat format = GENERATE(PcmFormat{48'000, 1, 1}, PcmFormat{44'100, 6, 6}, PcmFormat{192'000, 8, 8});
	CAPTURE(format.channels);
	NumberedPcm pcm(format);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.interval = 500ms;

	timeline.tick(tick, recorder);
	CHECK(recorder.frames == format.sampleRate / 2 + format.sampleRate / 1000);
	// The fade out and the silence of a stop are bounded too.
	tick.playing = false;
	timeline.tick(tick, recorder);
	CHECK(recorder.frames >= format.sampleRate / 2 + format.sampleRate / 100 + 1024);
	CHECK(recorder.chunks.front().time == kFirstTick + 500ms);
	CHECK(recorder.contiguous);
	CHECK(recorder.intact);
	for (const AudioChunk &chunk : recorder.chunks) {
		REQUIRE(chunk.frames > 0);
		REQUIRE(chunk.frames <= AudioTimeline::kMaxChunkFrames);
		REQUIRE(chunk.sampleRate == format.sampleRate);
		REQUIRE(chunk.channels == format.channels);
		REQUIRE(chunk.layout == format.layout);
		for (size_t channel = 0; channel < kMaxPcmChannels; ++channel) {
			REQUIRE((chunk.planes[channel] != nullptr) == (channel < format.channels));
		}
	}
}

TEST_CASE("AudioTimeline is silent unless the replay plays forward with audio")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder;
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
	SECTION("at another rate without slow motion")
	{
		tick.rate = GENERATE(0, 250, 500, 999, 1001, -1000, std::numeric_limits<int32_t>::min());
	}
	SECTION("too slow, too fast or in reverse")
	{
		tick.slowMotion = true;
		tick.rate = GENERATE(0, 1, 249, 1001, 2000, -250, -500, -1000, std::numeric_limits<int32_t>::min(),
				     std::numeric_limits<int32_t>::max());
	}
	playTicks(timeline, tick, recorder, 5);
	CHECK(recorder.chunks.empty());
	CHECK(pcm.reads.empty());
}

TEST_CASE("mirrored counts the frames of a clip from its other end")
{
	NumberedPcm pcm(kStereo);
	AudioTick tick = playingTick(pcm);
	// Not a whole number of frames, nor of nanoseconds in each.
	constexpr int64_t kFrames = 479'987;
	tick.clipEnd = kClipStart + timeOf(kFrames, 48'000) + 7us;
	tick.rate = -500;
	const auto frameOf = [&tick](Nanoseconds position) {
		return rescale((position - tick.clipStart).count(), tapeloop::kNanosecondTimebase, {1, 48'000});
	};

	bool opposite = true;
	for (int64_t frame = 0; frame <= kFrames; frame += frame < 1'000 || frame > kFrames - 1'000 ? 1 : 97) {
		tick.position = kClipStart + timeOf(frame, 48'000);
		const int64_t place = frameOf(mirrored(tick).position);
		opposite = opposite && std::abs(place - (kFrames - frame)) <= 1;
	}
	CHECK(opposite);

	tick.position = tick.clipEnd;
	CHECK(mirrored(tick).position == tick.clipStart);
	tick.position = tick.clipStart;
	CHECK(mirrored(tick).position == tick.clipEnd);
	// Where a playhead outside the clip is stays outside it.
	tick.position = tick.clipEnd + 1ns;
	CHECK(mirrored(tick).position == tick.clipStart - 1ns);

	const AudioTick other = mirrored(tick);
	CHECK(other.rate == 500);
	CHECK(other.reversed);
	CHECK(other.clipStart == tick.clipStart);
	CHECK(other.clipEnd == tick.clipEnd);
	CHECK(other.videoTime == tick.videoTime);
	CHECK(other.shown == tick.shown);
	CHECK(other.pcm == tick.pcm);
	const AudioTick back = mirrored(other);
	CHECK(back.position == tick.position);
	CHECK(back.rate == tick.rate);
	CHECK_FALSE(back.reversed);
}

TEST_CASE("mirrored stays within the range of the clock and of the rate")
{
	constexpr Nanoseconds kFirst = Nanoseconds::min();
	constexpr Nanoseconds kLast = Nanoseconds::max();
	AudioTick tick;
	tick.rate = std::numeric_limits<int32_t>::min();
	CHECK(mirrored(tick).rate == std::numeric_limits<int32_t>::max());
	tick.rate = std::numeric_limits<int32_t>::max();
	CHECK(mirrored(tick).rate == -std::numeric_limits<int32_t>::max());

	tick.clipStart = kFirst;
	tick.clipEnd = kLast;
	tick.position = kLast;
	CHECK(mirrored(tick).position == kFirst);
	// The clock does not count as far as this clip is long.
	tick.position = kFirst;
	CHECK(mirrored(tick).position == -1ns);
	tick.clipStart = kLast;
	tick.position = kFirst;
	CHECK(mirrored(tick).position == kLast);
	tick.clipStart = kFirst;
	tick.clipEnd = kFirst;
	tick.position = kLast;
	CHECK(mirrored(tick).position == kFirst);
}

TEST_CASE("AudioTimeline plays a clip backwards when it is mirrored")
{
	const int32_t rate = GENERATE(-1000, -500, -250);
	CAPTURE(rate);
	NumberedPcm pcm(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.slowMotion = true;
	tick.rate = rate;
	tick.position = kClipStart + 9s;
	const AudioTick start = tick;
	for (int i = 0; i < 200; ++i) {
		timeline.tick(mirrored(tick), recorder);
		playFor(tick, tick.interval);
	}
	CHECK(recorder.contiguous);
	CHECK(pcm.consecutive());
	REQUIRE(recorder.samples.size() > 10'000);
	bool inPlace = true;
	int64_t next = recorder.samples.front().frame;
	for (const Sample &sample : recorder.samples) {
		const Nanoseconds place = start.position + (sample.time - start.videoTime) * rate / 1000;
		const int64_t frame = 480'000 - 1 - sample.frame;
		inPlace = inPlace && sample.frame == next++ &&
			  distance(kClipStart + timeOf(frame, 48'000), place) <= timeOf(2, 48'000);
	}
	CHECK(inPlace);
}

TEST_CASE("AudioTimeline is silent with a format it cannot play")
{
	const PcmFormat format = GENERATE(
		PcmFormat{0, 2, 2}, PcmFormat{48'000, 0, 0}, PcmFormat{48'000, 7, 7}, PcmFormat{48'000, 9, 9},
		PcmFormat{48'000, 1, 2}, PcmFormat{48'000, 2, 1}, PcmFormat{48'000, 2, 0}, PcmFormat{48'000, 0, 2},
		PcmFormat{48'000, 6, 8}, PcmFormat{48'000, 9, 2}, PcmFormat{AudioTimeline::kMaxSampleRate + 1, 2, 2},
		PcmFormat{std::numeric_limits<uint32_t>::max(), std::numeric_limits<uint32_t>::max(),
			  std::numeric_limits<uint32_t>::max()});
	CAPTURE(format.sampleRate, format.channels, format.layout);
	NumberedPcm pcm(format);
	Recorder recorder;
	AudioTimeline timeline;

	timeline.tick(playingTick(pcm), recorder);
	CHECK(recorder.chunks.empty());
	CHECK(pcm.reads.empty());
}

TEST_CASE("AudioTimeline plays every layout of libobs")
{
	const uint32_t channels = GENERATE(1u, 2u, 3u, 4u, 5u, 6u, 8u);
	CAPTURE(channels);
	NumberedPcm pcm({48'000, channels, channels});
	Recorder recorder;
	AudioTimeline timeline;
	timeline.tick(playingTick(pcm), recorder);
	REQUIRE_FALSE(recorder.chunks.empty());
	CHECK(recorder.chunks.front().channels == channels);
	CHECK(recorder.chunks.front().layout == channels);
	CHECK(recorder.intact);
}

TEST_CASE("AudioTimeline is silent when the playhead is not within a clip")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder;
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
	CHECK(pcm.reads.empty());
}

TEST_CASE("AudioTimeline fades in from where it starts")
{
	const uint32_t sampleRate = GENERATE(48'000u, 44'100u, 192'000u);
	CAPTURE(sampleRate);
	NumberedPcm pcm({sampleRate, 2, 2});
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);

	playTicks(timeline, tick, recorder, 3);
	bool shaped = true;
	int64_t frame = 0;
	for (const Sample &sample : recorder.samples) {
		shaped = shaped && std::abs(sample.gain - fadeLevel(frame, sampleRate / 100)) < 1e-6;
		++frame;
	}
	CHECK(shaped);
	CHECK(frame > sampleRate / 100);
}

TEST_CASE("AudioTimeline fades out after what it pushed when the audio stops, then pushes silence")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	CHECK(timeline.end() == Nanoseconds::min());
	AudioTick tick = playingTick(pcm);
	playTicks(timeline, tick, recorder, 10);
	CHECK(timeline.end() == recorder.end());
	const int64_t before = recorder.frames;
	const size_t reads = pcm.reads.size();
	NumberedPcm broken({0, 2, 2});

	SECTION("a pause")
	{
		tick.playing = false;
	}
	SECTION("a step")
	{
		tick.playing = false;
		tick.position += 17ms;
	}
	SECTION("a scrub")
	{
		tick.scrubbing = true;
	}
	SECTION("a rate it does not play")
	{
		tick.rate = GENERATE(-1000, 2000);
	}
	SECTION("the audio of the airing turned off")
	{
		tick.withAudio = false;
	}
	SECTION("a provider that goes away")
	{
		tick.pcm = nullptr;
	}
	SECTION("a format it cannot play")
	{
		tick.pcm = &broken;
	}
	SECTION("a place before the clip")
	{
		tick.position = tick.clipStart - 1s;
	}
	SECTION("a place after the clip")
	{
		tick.position = tick.clipEnd + 1s;
	}
	timeline.tick(tick, recorder);

	REQUIRE(recorder.frames == before + kFade + 1024);
	CHECK(recorder.contiguous);
	CHECK(timeline.end() == recorder.end());
	bool shaped = true;
	bool inOrder = true;
	for (int64_t i = 0; i < kFade; ++i) {
		const Sample &sample = recorder.samples[static_cast<size_t>(before + i)];
		shaped = shaped && std::abs(sample.gain - fadeLevel(kFade - 1 - i, kFade)) < 1e-6;
		inOrder = inOrder && sample.frame == kFirstFrame + before + i;
	}
	CHECK(shaped);
	CHECK(inOrder);
	CHECK(recorder.tail() == 1024);
	CHECK(recorder.largestStep() <= steepest(kFade));

	// Once, however long the silence.
	for (int i = 0; i < 10; ++i) {
		tick.videoTime += tick.interval;
		timeline.tick(tick, recorder);
	}
	CHECK(recorder.frames == before + kFade + 1024);
	CHECK(pcm.reads.size() == reads);
	CHECK(broken.reads.empty());
}

TEST_CASE("AudioTimeline ends the audio with a window of libobs at both rates")
{
	const uint32_t clipRate = GENERATE(48'000u, 44'100u, 8'000u, 192'000u);
	const uint32_t outputRate = GENERATE(48'000u, 44'100u);
	const int32_t rate = GENERATE(1000, 999, 333, 250);
	CAPTURE(clipRate, outputRate, rate);
	NumberedPcm pcm({clipRate, 2, 2});
	Recorder recorder;
	AudioTimeline timeline({outputRate, 10ms});
	AudioTick tick = playingTick(pcm);
	tick.slowMotion = true;
	tick.rate = rate;
	playTicks(timeline, tick, recorder, 5);
	tick.playing = false;
	timeline.tick(tick, recorder);

	const uint32_t sampleRate = recorder.chunks.back().sampleRate;
	const double inOutput = static_cast<double>(recorder.tail()) * outputRate / sampleRate;
	CHECK(recorder.tail() >= 1024);
	CHECK(inOutput >= 1024.0);
	if (sampleRate == outputRate) {
		CHECK(recorder.tail() == 1024);
	} else {
		// The resampler holds back 16 or 17 frames of the lower rate.
		const double held = 17.0 * outputRate / std::min(sampleRate, outputRate);
		CHECK(inOutput >= 1024.0 + held);
		CHECK(std::min(static_cast<double>(recorder.tail()), inOutput) < 1024.0 + 6.0 * held);
	}
}

TEST_CASE("AudioTimeline brings its configuration into range")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder;
	AudioTimelineConfig config;
	int64_t fade = 0;
	SECTION("low")
	{
		config.outputRate = 0;
		config.fade = GENERATE(Nanoseconds{0}, Nanoseconds::min());
		fade = 48;
	}
	SECTION("high")
	{
		config.outputRate = std::numeric_limits<uint32_t>::max();
		config.fade = Nanoseconds::max();
		fade = 4'800;
	}
	AudioTimeline timeline(config);
	AudioTick tick = playingTick(pcm);
	playTicks(timeline, tick, recorder, 10);
	const int64_t before = recorder.frames;
	tick.playing = false;
	timeline.tick(tick, recorder);
	CHECK(recorder.frames - before - recorder.tail() == fade);
	CHECK(recorder.tail() >= 1024);
	CHECK(recorder.tail() < 8'000);
	CHECK(recorder.largestStep() <= steepest(fade));
}

TEST_CASE("AudioTimeline fades over a frame at least")
{
	NumberedPcm pcm({20, 2, 2});
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.interval = 100ms;
	playTicks(timeline, tick, recorder, 5);
	CHECK(recorder.tail() == 0);
	CHECK(pcm.consecutive());
	CHECK(pcm.readEnd() == 12 + recorder.frames + 1);
	tick.playing = false;
	timeline.tick(tick, recorder);
	CHECK(recorder.tail() >= 1024);
}

TEST_CASE("AudioTimeline fades out to the end of the clip and then pushes silence")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.position = tick.clipEnd - 100ms;

	// The audio starts an interval into the last 100 ms.
	const int64_t sounding = 4'000;
	for (int i = 0; i < 10; ++i) {
		const int64_t before = recorder.frames;
		timeline.tick(tick, recorder);
		// The silence goes out with the last of the audio.
		CHECK((recorder.frames >= sounding) == (recorder.frames >= sounding + 1024));
		CHECK((recorder.frames == before || before < sounding));
		playFor(tick, tick.interval);
		tick.playing = tick.position < tick.clipEnd;
	}
	REQUIRE(recorder.frames == sounding + 1024);
	CHECK(recorder.tail() == 1024);
	CHECK(recorder.contiguous);
	const Sample &last = recorder.samples[static_cast<size_t>(sounding - 1)];
	CHECK(last.frame == 479'999);
	CHECK(last.time + timeOf(1, kStereo.sampleRate) <= kFirstTick + 100ms + 1us);
	CHECK(pcm.readEnd() == 480'000);
	CHECK(pcm.consecutive());
	bool shaped = true;
	for (int64_t i = 0; i < kFade; ++i) {
		const float gain = recorder.samples[static_cast<size_t>(sounding - 1 - i)].gain;
		shaped = shaped && std::abs(gain - fadeLevel(i, kFade)) < 1e-6;
	}
	CHECK(shaped);
	CHECK(recorder.largestStep() <= steepest(kFade));
}

TEST_CASE("AudioTimeline stays within the range of the clock at its ends")
{
	NumberedPcm pcm(kStereo);
	pcm.fill = false;
	Recorder recorder;
	recorder.keepSamples = false;
	AudioTimeline timeline;
	const std::array extremes{Nanoseconds::min(),      Nanoseconds::min() + 1ns, Nanoseconds{-1},   Nanoseconds{0},
				  Nanoseconds::max() - 1s, Nanoseconds::max() - 1ns, Nanoseconds::max()};

	const int32_t rate = GENERATE(1000, 250);
	for (const Nanoseconds videoTime : extremes) {
		for (const Nanoseconds clipStart : extremes) {
			for (const Nanoseconds position : extremes) {
				for (const Nanoseconds clipEnd : extremes) {
					AudioTick tick = playingTick(pcm);
					tick.videoTime = videoTime;
					tick.clipStart = clipStart;
					tick.position = position;
					tick.clipEnd = clipEnd;
					tick.slowMotion = true;
					tick.rate = rate;
					recorder.clear();
					pcm.reads.clear();
					timeline.tick(tick, recorder);
					REQUIRE(recorder.frames <= 1'649 + kFade + 1024);
					for (const AudioChunk &chunk : recorder.chunks) {
						REQUIRE(chunk.time >= videoTime);
					}
					for (const Read &read : pcm.reads) {
						REQUIRE(read.first >= 0);
					}
				}
			}
		}
	}
}

TEST_CASE("AudioTimeline follows the playhead when it jumps and not when it wavers")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	playTicks(timeline, tick, recorder, 10);
	const int64_t before = recorder.frames;

	SECTION("within the tolerance the frames go on")
	{
		tick.position += GENERATE(Nanoseconds{4'900us}, Nanoseconds{-4'900us});
		timeline.tick(tick, recorder);
		CHECK(pcm.consecutive());
		CHECK(recorder.samples.back().gain == 1.0f);
		CHECK(recorder.samples.back().frame == kFirstFrame + recorder.frames - 1);
	}
	SECTION("past it the audio fades out and comes in from where the playhead will be")
	{
		const Nanoseconds jump =
			GENERATE(Nanoseconds{6ms}, Nanoseconds{-6ms}, Nanoseconds{3s}, Nanoseconds{-400ms});
		tick.position += jump;
		const AudioTick jumped = tick;
		playTicks(timeline, tick, recorder, 3);

		bool shaped = true;
		bool inOrder = true;
		const auto turn = static_cast<size_t>(before + kFade);
		const int64_t first = frameAt(jumped, recorder.samples[turn].time);
		CHECK(std::abs(recorder.samples[turn].frame - first) <= 1);
		for (int64_t i = 0; i < kFade; ++i) {
			const Sample &out = recorder.samples[static_cast<size_t>(before + i)];
			const Sample &in = recorder.samples[turn + static_cast<size_t>(i)];
			shaped = shaped && std::abs(out.gain - fadeLevel(kFade - 1 - i, kFade)) < 1e-6 &&
				 std::abs(in.gain - fadeLevel(i, kFade)) < 1e-6;
			inOrder = inOrder && out.frame == kFirstFrame + before + i &&
				  in.frame == recorder.samples[turn].frame + i;
		}
		CHECK(shaped);
		CHECK(inOrder);
	}
	CHECK(recorder.contiguous);
	CHECK(recorder.largestStep() <= steepest(kFade));
}

TEST_CASE("AudioTimeline fades what is shown next in where the last audio faded out")
{
	const auto pcm = std::make_unique<NumberedPcm>(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(*pcm);
	playTicks(timeline, tick, recorder, 10);
	const int64_t before = recorder.frames;
	const size_t reads = pcm->reads.size();
	const auto turn = static_cast<size_t>(before + kFade);

	SECTION("another clip at the same place of its own")
	{
		// Close enough that only the number tells them apart.
		NumberedPcm other(kStereo);
		tick.shown = 2;
		tick.position += 3ms;
		tick.pcm = &other;
		const AudioTick changed = tick;
		playTicks(timeline, tick, recorder, 3);
		REQUIRE_FALSE(other.reads.empty());
		CHECK(other.consecutive());
		CHECK(recorder.samples[turn].frame == other.reads.front().first);
		CHECK(std::abs(recorder.samples[turn].frame - frameAt(changed, recorder.samples[turn].time)) <= 1);
		CHECK(std::abs(recorder.samples[turn].gain - fadeLevel(0, kFade)) < 1e-6);
	}
	SECTION("the same clip the other way round, where both are at the same place")
	{
		NumberedPcm other(kStereo);
		tick.reversed = true;
		tick.pcm = &other;
		playTicks(timeline, tick, recorder, 3);
		REQUIRE_FALSE(other.reads.empty());
		CHECK(other.consecutive());
		CHECK(recorder.samples[turn].frame == other.reads.front().first);
		CHECK(std::abs(recorder.samples[turn].gain - fadeLevel(0, kFade)) < 1e-6);
	}
	SECTION("the same clip with another end")
	{
		// What is held and the end it fades to belong to the clip as it was.
		NumberedPcm other(kStereo);
		tick.clipEnd = tick.position + 45ms;
		tick.pcm = &other;
		playTicks(timeline, tick, recorder, 3);
		CHECK_FALSE(other.reads.empty());
		CHECK(recorder.tail() == 1024);
		CHECK(recorder.largestStep() <= steepest(kFade));
	}
	SECTION("another format")
	{
		const PcmFormat format = GENERATE(PcmFormat{44'100, 2, 2}, PcmFormat{48'000, 6, 6});
		NumberedPcm other(format);
		tick.shown = GENERATE(uint64_t{1}, uint64_t{2});
		tick.pcm = &other;
		const AudioTick changed = tick;
		playTicks(timeline, tick, recorder, 3);
		const auto first =
			std::find_if(recorder.chunks.begin(), recorder.chunks.end(), [&](const AudioChunk &chunk) {
				return chunk.layout == format.layout && chunk.sampleRate == format.sampleRate;
			});
		REQUIRE(first != recorder.chunks.end());
		CHECK(first->channels == format.channels);
		CHECK(first->time == recorder.samples[turn].time);
		CHECK(std::abs(recorder.samples[turn].frame - frameAt(changed, first->time)) <= 1);
		CHECK(other.consecutive());
	}
	CHECK(pcm->reads.size() == reads);
	bool faded = true;
	for (int64_t i = 0; i < kFade; ++i) {
		const Sample &sample = recorder.samples[static_cast<size_t>(before + i)];
		faded = faded && sample.frame == kFirstFrame + before + i &&
			std::abs(sample.gain - fadeLevel(kFade - 1 - i, kFade)) < 1e-6;
	}
	CHECK(faded);
	CHECK(recorder.contiguous);
	CHECK(recorder.intact);
}

TEST_CASE("AudioTimeline does not need a provider once the audio changes")
{
	auto pcm = std::make_unique<NumberedPcm>(kStereo);
	NumberedPcm next(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(*pcm);
	playTicks(timeline, tick, recorder, 4);
	const int64_t before = recorder.frames;
	pcm.reset();

	tick.pcm = GENERATE(false, true) ? &next : nullptr;
	tick.shown = 2;
	timeline.tick(tick, recorder);
	CHECK(recorder.frames > before + kFade);
	CHECK(recorder.samples[static_cast<size_t>(before)].frame == kFirstFrame + before);
}

TEST_CASE("AudioTimeline never steps the gain when fades overlap")
{
	enum class First { Start, Jump, NearEnd };
	enum class Second { Pause, Jump, Change, Rate };
	const First first = GENERATE(First::Start, First::Jump, First::NearEnd);
	const Second second = GENERATE(Second::Pause, Second::Jump, Second::Change, Second::Rate);
	// Ticks much shorter than a fade, so that the second edge falls in every part of it.
	const Nanoseconds interval = GENERATE(Nanoseconds{1ms}, Nanoseconds{2'300us}, Nanoseconds{8'333'333});
	const int ticks = GENERATE(Catch::Generators::range(1, 16));
	CAPTURE(static_cast<int>(first), static_cast<int>(second), interval.count(), ticks);

	NumberedPcm pcm(kStereo);
	NumberedPcm other(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.interval = interval;
	if (first == First::Jump) {
		playTicks(timeline, tick, recorder, 20);
		tick.position += 1s;
	} else if (first == First::NearEnd) {
		tick.position = tick.clipEnd - 20ms;
	}
	for (int i = 0; i < ticks && tick.position < tick.clipEnd; ++i) {
		playTicks(timeline, tick, recorder, 1);
	}

	if (second == Second::Pause) {
		tick.playing = false;
	} else if (second == Second::Jump) {
		tick.position -= 2s;
	} else if (second == Second::Rate) {
		tick.slowMotion = true;
		tick.rate = 500;
	} else {
		tick.shown = 2;
		tick.pcm = &other;
		tick.position = tick.clipStart + 1s;
	}
	if (tick.playing) {
		playTicks(timeline, tick, recorder, 6);
		tick.playing = false;
	}
	timeline.tick(tick, recorder);

	// At half the rate a fade has half the frames.
	CHECK(recorder.largestStep() <= steepest(second == Second::Rate ? kFade / 2 : kFade, true));
	CHECK(recorder.contiguous);
	CHECK(recorder.intact);
	CHECK(recorder.tail() >= 1024);
}

TEST_CASE("AudioTimeline plays a clip shorter than two fades without a step")
{
	const Nanoseconds length = GENERATE(Nanoseconds{1ms}, Nanoseconds{10ms}, Nanoseconds{15ms});
	CAPTURE(length.count());
	NumberedPcm pcm(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.interval = 1ms;
	tick.position = tick.clipStart;
	tick.clipEnd = tick.clipStart + tick.interval + length;

	const int64_t frames = length / 1ms * 48;
	playTicks(timeline, tick, recorder, 20);
	REQUIRE(recorder.frames == frames + 1024);
	bool shaped = true;
	for (int64_t i = 0; i < frames; ++i) {
		const double gain = fadeLevel(i, kFade) * fadeLevel(frames - 1 - i, kFade);
		shaped = shaped && std::abs(recorder.samples[static_cast<size_t>(i)].gain - gain) < 1e-6;
	}
	CHECK(shaped);
	CHECK(recorder.largestStep() <= steepest(kFade));
}

TEST_CASE("AudioTimeline fades out once when it jumps at every tick")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.interval = GENERATE(Nanoseconds{8'333'333}, Nanoseconds{16'666'667});
	Nanoseconds furthest{0};
	for (int i = 0; i < 100; ++i) {
		tick.position = tick.clipStart + (i % 2 == 0 ? 1s : 3s);
		timeline.tick(tick, recorder);
		furthest = std::max(furthest, recorder.end() - tick.videoTime);
		tick.videoTime += tick.interval;
	}
	CHECK(recorder.contiguous);
	CHECK(recorder.largestStep() <= steepest(kFade, true));
	// What a fade adds does not pile up.
	CHECK(furthest <= 2 * tick.interval + kLeadMargin + 11ms);

	tick.playing = false;
	timeline.tick(tick, recorder);
	CHECK(recorder.tail() == 1024);
}

TEST_CASE("AudioTimeline pushes silence after a jump to a place without audio")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	playTicks(timeline, tick, recorder, 10);
	const int64_t before = recorder.frames;
	const size_t reads = pcm.reads.size();
	// The clip is over before the fade out is.
	tick.position = tick.clipEnd - 5ms;
	timeline.tick(tick, recorder);
	CHECK(recorder.frames == before + kFade + 1024);
	CHECK(recorder.tail() == 1024);
	CHECK(pcm.reads.size() == reads);
}

TEST_CASE("AudioTimeline ends the audio when it stops before what follows a jump is due")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.interval = 5ms;
	playTicks(timeline, tick, recorder, 10);
	const int64_t before = recorder.frames;
	const size_t reads = pcm.reads.size();
	tick.position += 1s;
	timeline.tick(tick, recorder);
	CHECK(recorder.frames == before + kFade);
	CHECK(pcm.reads.size() == reads);
	playFor(tick, tick.interval);
	tick.playing = false;
	timeline.tick(tick, recorder);
	CHECK(recorder.frames == before + kFade + 1024);
	CHECK(recorder.contiguous);
}

TEST_CASE("AudioTimeline starts again at the next tick and never goes back in time")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	playTicks(timeline, tick, recorder, 5);

	Nanoseconds start{0};
	SECTION("a pause shorter than the audio already pushed")
	{
		tick.playing = false;
		timeline.tick(tick, recorder);
		const Nanoseconds end = recorder.end();
		const int64_t before = recorder.frames;
		tick.playing = true;
		tick.videoTime += 1ms;
		// The silence lasts until some ticks later, and is not cut short.
		while (recorder.frames == before) {
			REQUIRE(tick.videoTime < end);
			timeline.tick(tick, recorder);
			playFor(tick, tick.interval);
		}
		playFor(tick, -tick.interval);
		CHECK(recorder.contiguous);
		recorder.samples.erase(recorder.samples.begin(), recorder.samples.begin() + before);
		start = end;
	}
	SECTION("a longer pause")
	{
		tick.playing = false;
		timeline.tick(tick, recorder);
		recorder.clear();
		tick.videoTime += 1s;
		tick.playing = true;
		timeline.tick(tick, recorder);
		start = tick.videoTime + tick.interval;
	}
	SECTION("a stall while playing")
	{
		recorder.clear();
		playFor(tick, 1s);
		timeline.tick(tick, recorder);
		start = tick.videoTime + tick.interval;
	}
	REQUIRE_FALSE(recorder.samples.empty());
	const Sample &first = recorder.samples.front();
	CHECK(first.time == start);
	CHECK(std::abs(first.frame - frameAt(tick, start)) <= 1);
	CHECK(std::abs(first.gain - fadeLevel(0, kFade)) < 1e-6);
}

TEST_CASE("AudioTimeline starts at the next tick after one with the clip just over")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	// The first frame would be the one past the last.
	tick.position = tick.clipEnd - tick.interval;
	timeline.tick(tick, recorder);
	REQUIRE(recorder.chunks.empty());

	playFor(tick, tick.interval);
	tick.position = tick.clipStart;
	timeline.tick(tick, recorder);
	REQUIRE_FALSE(recorder.chunks.empty());
	CHECK(recorder.chunks.front().time == tick.videoTime + tick.interval);
}

TEST_CASE("AudioTimeline pushes nothing behind a tick that comes after its audio ran out")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	playTicks(timeline, tick, recorder, 5);
	const int64_t before = recorder.frames;
	playFor(tick, GENERATE(Nanoseconds{18ms}, Nanoseconds{1s}));
	tick.playing = false;
	for (int i = 0; i < 3; ++i) {
		timeline.tick(tick, recorder);
		tick.videoTime += tick.interval;
	}
	CHECK(recorder.frames == before);
}

TEST_CASE("AudioTimeline plays through one skipped frame at the rates of video")
{
	const Nanoseconds interval = GENERATE(Nanoseconds{16'666'666}, Nanoseconds{16'683'333}, Nanoseconds{20ms},
					      Nanoseconds{33'333'333}, Nanoseconds{33'366'666}, Nanoseconds{40ms});
	const uint32_t sampleRate = GENERATE(48'000u, 44'100u);
	CAPTURE(interval.count(), sampleRate);

	int broken = 0;
	int unbroken = 0;
	for (int i = 0; i < 300; ++i) {
		NumberedPcm pcm({sampleRate, 2, 2});
		Recorder recorder;
		recorder.keepSamples = false;
		AudioTimeline timeline;
		AudioTick tick = playingTick(pcm);
		tick.interval = interval;
		// Neither time falls on a frame, nor always at the same place of one.
		tick.videoTime += i * 7'654'321ns;
		tick.position += i * 1'234'567ns;
		tick.slowMotion = true;
		tick.rate = i % 2 == 0 ? 1000 : 250 + i;
		playTicks(timeline, tick, recorder, 5 + i % 37);

		playFor(tick, interval);
		playTicks(timeline, tick, recorder, 5);
		broken += recorder.contiguous && pcm.consecutive() ? 0 : 1;

		playFor(tick, 2 * interval);
		playTicks(timeline, tick, recorder, 5);
		unbroken += recorder.contiguous || recorder.shortestGap < kGap ? 1 : 0;
	}
	CHECK(broken == 0);
	CHECK(unbroken == 0);
}

TEST_CASE("AudioTimeline continues audio that has not played yet and leaves a gap after any other")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	playTicks(timeline, tick, recorder, 5);
	const bool paused = GENERATE(true, false);
	if (paused) {
		tick.playing = false;
		timeline.tick(tick, recorder);
		tick.playing = true;
	}
	const Nanoseconds end = recorder.end();
	const size_t reads = pcm.reads.size();

	// How long after the end of the audio the first tick comes.
	const Nanoseconds late = GENERATE(Nanoseconds{-30ms}, Nanoseconds{-1ms}, Nanoseconds{-1}, Nanoseconds{0},
					  Nanoseconds{1}, Nanoseconds{40ms}, Nanoseconds{69ms}, Nanoseconds{70ms},
					  kGap - 1ns, kGap, kGap + 1ns, Nanoseconds{1s});
	CAPTURE(paused, late.count());
	// Audio that goes on through a late tick is not a start.
	if (!paused && late < 0ns) {
		return;
	}
	playFor(tick, end + late - tick.videoTime);
	recorder.samples.clear();
	for (int i = 0; recorder.samples.empty() && i < 10; ++i) {
		REQUIRE(pcm.reads.size() == reads);
		timeline.tick(tick, recorder);
		playFor(tick, tick.interval);
	}
	REQUIRE_FALSE(recorder.samples.empty());

	const Nanoseconds start = late < 0ns ? end : std::max(end + late + tick.interval, end + kGap);
	const Sample &first = recorder.samples.front();
	CHECK(first.time == start);
	CHECK(std::abs(first.frame - frameAt(tick, start)) <= 1);
	CHECK(std::abs(first.gain - fadeLevel(0, kFade)) < 1e-6);
	playTicks(timeline, tick, recorder, 10);
	CHECK(recorder.contiguous == (start == end));
	CHECK((start == end || recorder.shortestGap == start - end));
	CHECK(recorder.intact);
	CHECK(recorder.largestStep() <= steepest(kFade));
}

TEST_CASE("AudioTimeline keeps its bounds through repeated stalls")
{
	// Intervals between each tick and the next. Two of them use up all the audio ahead.
	const std::vector<int> steps = GENERATE(std::vector<int>{3}, std::vector<int>{3, 1, 1}, std::vector<int>{5, 1},
						std::vector<int>{1, 2, 3, 1, 7, 1, 1, 4, 1, 1, 1, 1, 1, 1, 3});
	const bool pauses = GENERATE(false, true);
	const int32_t rate = GENERATE(1000, 250);
	CAPTURE(steps, pauses, rate);
	NumberedPcm pcm(kStereo);
	pcm.fill = false;
	Recorder recorder;
	recorder.keepSamples = false;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.clipEnd = kClipStart + 1h;
	tick.slowMotion = true;
	tick.rate = rate;
	const uint32_t sampleRate = rate == 1000 ? 48'000 : 12'000;
	const Nanoseconds frame = timeOf(1, sampleRate);
	const Nanoseconds ending = pauses ? 10ms + timeOf(1024 + 32, sampleRate) : 0ns;

	int64_t mostFrames = 0;
	bool behind = false;
	bool late = false;
	bool farAhead = false;
	int starts = 0;
	for (size_t i = 0; i < 1'000; ++i) {
		tick.playing = !pauses || i % 7 != 6;
		const size_t chunks = recorder.chunks.size();
		const int64_t frames = recorder.frames;
		const Nanoseconds end = recorder.end();
		timeline.tick(tick, recorder);
		mostFrames = std::max(mostFrames, recorder.frames - frames);
		if (recorder.chunks.size() > chunks) {
			const Nanoseconds time = recorder.chunks[chunks].time;
			behind = behind || time < tick.videoTime;
			const Nanoseconds furthest = tick.videoTime + 2 * tick.interval + kLeadMargin + ending + frame;
			farAhead = farAhead || recorder.end() > furthest;
			if (time != end) {
				++starts;
				late = late || time < tick.videoTime + tick.interval;
			}
		}
		playFor(tick, steps[i % steps.size()] * tick.interval);
	}
	CHECK_FALSE(behind);
	CHECK_FALSE(late);
	CHECK_FALSE(farAhead);
	CHECK(mostFrames <= 1'649 + (pauses ? kFade + 1024 : 0));
	CHECK(starts > 50);
	CHECK(recorder.shortestGap >= kGap);
}

TEST_CASE("AudioTimeline starts its first audio at the next tick")
{
	const Nanoseconds videoTime =
		GENERATE(Nanoseconds::min(), Nanoseconds::min() + 1ns, Nanoseconds{-1}, Nanoseconds{0}, kFirstTick);
	CAPTURE(videoTime.count());
	NumberedPcm pcm(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.videoTime = videoTime;
	tick.playing = false;
	timeline.tick(tick, recorder);
	REQUIRE(recorder.chunks.empty());
	tick.playing = true;
	timeline.tick(tick, recorder);
	REQUIRE_FALSE(recorder.chunks.empty());
	CHECK(recorder.chunks.front().time == videoTime + kInterval);
	CHECK(recorder.samples.front().frame == kFirstFrame);
}

TEST_CASE("AudioTimeline pushes nothing when the gap reaches past the last time of the clock")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.videoTime = Nanoseconds::max() - 100ms;
	timeline.tick(tick, recorder);
	REQUIRE_FALSE(recorder.chunks.empty());
	const int64_t before = recorder.frames;
	const size_t reads = pcm.reads.size();
	playFor(tick, 40ms);
	for (int i = 0; i < 3; ++i) {
		timeline.tick(tick, recorder);
		playFor(tick, tick.interval);
	}
	CHECK(recorder.frames == before);
	CHECK(pcm.reads.size() == reads);
}

TEST_CASE("AudioTimeline decides what to play when its start is due and not before")
{
	auto old = std::make_unique<NumberedPcm>(kStereo);
	NumberedPcm next(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(*old);
	playTicks(timeline, tick, recorder, 5);
	const Nanoseconds end = recorder.end();
	const size_t reads = old->reads.size();

	Recorder after;
	playFor(tick, end + 10ms - tick.videoTime);
	timeline.tick(tick, after);
	REQUIRE(after.chunks.empty());
	REQUIRE(old->reads.size() == reads);
	playFor(tick, tick.interval);

	SECTION("the playhead moves")
	{
		tick.position += 2s;
	}
	SECTION("another clip is shown and the provider of the last is gone")
	{
		old.reset();
		tick.pcm = &next;
		tick.shown = 2;
		tick.position = tick.clipStart + 3s;
	}
	SECTION("the replay pauses")
	{
		tick.playing = false;
		for (int i = 0; i < 10; ++i) {
			timeline.tick(tick, after);
			tick.videoTime += tick.interval;
		}
		CHECK(after.chunks.empty());
		CHECK(old->reads.size() == reads);
		return;
	}
	for (int i = 0; after.chunks.empty() && i < 10; ++i) {
		timeline.tick(tick, after);
		playFor(tick, tick.interval);
	}
	REQUIRE_FALSE(after.chunks.empty());
	CHECK(after.samples.front().time == end + kGap);
	CHECK(std::abs(after.samples.front().frame - frameAt(tick, end + kGap)) <= 1);
	CHECK(after.intact);
}

TEST_CASE("AudioTimeline leaves the gap it is configured with")
{
	struct Case {
		Nanoseconds gap;
		Nanoseconds margin;
		Nanoseconds expected;
	};
	const Case gaps = GENERATE(Case{0ns, 0ns, 1ms}, Case{0ns, 3ms, 3ms}, Case{200ms, 0ns, 200ms},
				   Case{200ms, 5ms, 205ms}, Case{Nanoseconds::min(), 3ms, 3ms},
				   Case{3ms, Nanoseconds::min(), 3ms}, Case{Nanoseconds::max(), 0ns, 1s},
				   Case{0ns, Nanoseconds::max(), 1s}, Case{Nanoseconds::max(), Nanoseconds::max(), 2s});
	CAPTURE(gaps.gap.count(), gaps.margin.count());
	NumberedPcm pcm(kStereo);
	Recorder recorder;
	AudioTimelineConfig config;
	config.gap = gaps.gap;
	config.gapMargin = gaps.margin;
	AudioTimeline timeline(config);
	AudioTick tick = playingTick(pcm);
	// No start is sooner than the next tick.
	tick.interval = 1ms;
	playTicks(timeline, tick, recorder, 5);
	const Nanoseconds end = recorder.end();
	playFor(tick, end - tick.videoTime);
	Recorder after;
	for (int i = 0; after.chunks.empty() && i < 2'100; ++i) {
		timeline.tick(tick, after);
		playFor(tick, tick.interval);
	}
	REQUIRE_FALSE(after.chunks.empty());
	CHECK(after.chunks.front().time == end + gaps.expected);
}

TEST_CASE("AudioTimeline passes on samples that are not numbers")
{
	class Broken final : public PcmProvider {
	public:
		PcmFormat format() const noexcept override { return kStereo; }
		void read(int64_t, size_t frames, float *const *planes) noexcept override
		{
			std::fill_n(planes[0], frames, std::numeric_limits<float>::infinity());
			std::fill_n(planes[1], frames, std::numeric_limits<float>::quiet_NaN());
		}
	};
	class Count final : public AudioSink {
	public:
		void push(const AudioChunk &chunk) noexcept override
		{
			for (uint32_t frame = 0; frame < chunk.frames; ++frame) {
				infinite += std::isinf(chunk.planes[0][frame]) ? 1 : 0;
				invalid += std::isnan(chunk.planes[1][frame]) ? 1 : 0;
				silent += chunk.planes[0][frame] == 0.0f && chunk.planes[1][frame] == 0.0f ? 1 : 0;
			}
		}
		int64_t infinite = 0;
		int64_t invalid = 0;
		int64_t silent = 0;
	};
	NumberedPcm unused(kStereo);
	Broken broken;
	Count count;
	AudioTimeline timeline;
	AudioTick tick = playingTick(unused);
	tick.interval = 20ms;
	tick.pcm = &broken;
	timeline.tick(tick, count);
	tick.playing = false;
	timeline.tick(tick, count);
	CHECK(count.infinite == 1'008 + kFade);
	CHECK(count.invalid == 1'008 + kFade);
	// None of it stays behind in the silence.
	CHECK(count.silent == 1024);
}

TEST_CASE("AudioTimeline plays slowed down at a lower rate with each frame at its time")
{
	struct Case {
		uint32_t sampleRate;
		int32_t rate;
		uint32_t declared;
	};
	const Case slow = GENERATE(Case{48'000, 250, 12'000}, Case{48'000, 333, 15'984}, Case{44'100, 250, 11'025},
				   Case{44'100, 333, 14'685}, Case{44'100, 500, 22'050}, Case{44'100, 999, 44'056},
				   Case{192'000, 667, 128'064});
	CAPTURE(slow.sampleRate, slow.rate);
	NumberedPcm pcm({slow.sampleRate, 2, 2});
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.slowMotion = true;
	tick.rate = slow.rate;
	const AudioTick start = tick;

	const int64_t first = frameAt(tick, kFirstStart);
	const int64_t fade = rescale(slow.declared, {1, 100}, {1, 1});
	for (int i = 0; i < 100; ++i) {
		timeline.tick(tick, recorder);
		REQUIRE_FALSE(recorder.chunks.empty());
		const Nanoseconds horizon = tick.videoTime + 2 * tick.interval + kLeadMargin;
		REQUIRE(distance(recorder.end(), horizon) <= timeOf(1, slow.declared));
		REQUIRE(pcm.readEnd() == first + recorder.frames + fade);
		playFor(tick, tick.interval);
	}
	CHECK(std::ranges::all_of(recorder.chunks,
				  [&](const AudioChunk &chunk) { return chunk.sampleRate == slow.declared; }));
	CHECK(recorder.chunks.front().time == kFirstStart);
	CHECK(recorder.contiguous);
	CHECK(recorder.intact);
	CHECK(pcm.consecutive());
	int64_t frame = 0;
	bool inOrder = true;
	bool inPlace = true;
	bool shaped = true;
	for (const Sample &sample : recorder.samples) {
		inOrder = inOrder && sample.frame == first + frame;
		inPlace = inPlace && std::abs(sample.frame - frameAt(start, sample.time)) <= 2;
		shaped = shaped && std::abs(sample.gain - fadeLevel(frame, fade)) < 1e-6;
		++frame;
	}
	CHECK(inOrder);
	CHECK(inPlace);
	CHECK(shaped);
}

TEST_CASE("AudioTimeline fades out to the end of a clip slowed down")
{
	struct Case {
		uint32_t sampleRate;
		int32_t rate;
		// The last 50 ms of the clip, how long they last and the fade at their end.
		int64_t frames;
		Nanoseconds heard;
		int64_t fade;
	};
	const Case slow = GENERATE(Case{48'000, 500, 2'400, 100ms, 240}, Case{48'000, 250, 2'400, 200ms, 120},
				   Case{44'100, 333, 2'205, 150'150us, 147});
	CAPTURE(slow.sampleRate, slow.rate);
	NumberedPcm pcm({slow.sampleRate, 2, 2});
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.slowMotion = true;
	tick.rate = slow.rate;
	tick.position = tick.clipEnd - 50ms - kInterval * slow.rate / 1000;
	for (int i = 0; i < 20; ++i) {
		timeline.tick(tick, recorder);
		playFor(tick, tick.interval);
		tick.playing = tick.position < tick.clipEnd;
	}

	REQUIRE(recorder.frames == slow.frames + 1024 + 32);
	CHECK(recorder.tail() == 1024 + 32);
	CHECK(recorder.contiguous);
	const Sample &last = recorder.samples[static_cast<size_t>(slow.frames - 1)];
	CHECK(last.frame == 10 * int64_t{slow.sampleRate} - 1);
	CHECK(distance(last.time, kFirstStart + slow.heard) <= 2 * timeOf(1, recorder.chunks.front().sampleRate));
	bool shaped = true;
	for (int64_t i = 0; i < slow.frames; ++i) {
		const double gain = fadeLevel(i, slow.fade) * fadeLevel(slow.frames - 1 - i, slow.fade);
		shaped = shaped && std::abs(recorder.samples[static_cast<size_t>(i)].gain - gain) < 1e-6;
	}
	CHECK(shaped);
}

TEST_CASE("AudioTimeline fades from one rate or format to another")
{
	struct Case {
		PcmFormat from;
		int32_t rateFrom;
		PcmFormat to;
		int32_t rateTo;
		Nanoseconds jump;
		int64_t fadeOut;
		// What the resampler of the first holds back, twice.
		int64_t silence;
		int64_t fadeIn;
	};
	constexpr PcmFormat kLow{44'100, 2, 2};
	constexpr PcmFormat kHigh{96'000, 2, 2};
	const Case change = GENERATE_COPY(
		// Nothing is held at the rate of the output.
		Case{kStereo, 1000, kStereo, 500, 0ns, 480, 0, 240}, Case{kHigh, 500, kHigh, 1000, 0ns, 480, 0, 960},
		Case{kStereo, 1000, PcmFormat{48'000, 6, 6}, 1000, 0ns, 480, 0, 480},
		Case{kStereo, 500, kStereo, 1000, 0ns, 240, 32, 480},
		Case{kStereo, 250, kStereo, 251, 0ns, 120, 32, 120}, Case{kLow, 1000, kLow, 333, 0ns, 441, 32, 147},
		Case{kLow, 333, kLow, 750, 0ns, 147, 32, 331}, Case{kHigh, 1000, kHigh, 500, 0ns, 960, 64, 480},
		Case{kLow, 1000, kStereo, 1000, 0ns, 441, 32, 480},
		Case{kLow, 500, PcmFormat{44'100, 1, 1}, 500, 0ns, 221, 32, 221},
		// A jump at one rate goes on through the same resampler.
		Case{kLow, 500, kLow, 500, 1s, 221, 0, 221},
		// So do frames of another rate when they declare the same one.
		Case{kStereo, 500, kHigh, 250, 0ns, 240, 0, 240}, Case{kHigh, 250, kStereo, 500, 0ns, 240, 0, 240});
	CAPTURE(change.from.sampleRate, change.rateFrom, change.to.sampleRate, change.to.channels, change.rateTo);
	const Nanoseconds interval = GENERATE(Nanoseconds{16'666'667}, Nanoseconds{5ms});
	NumberedPcm from(change.from);
	NumberedPcm to(change.to);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(from);
	tick.interval = interval;
	tick.slowMotion = true;
	tick.rate = change.rateFrom;
	playTicks(timeline, tick, recorder, 10);
	const auto before = static_cast<size_t>(recorder.frames);
	const size_t reads = from.reads.size();

	tick.pcm = &to;
	tick.rate = change.rateTo;
	tick.position += change.jump;
	const AudioTick changed = tick;
	// With the shorter interval what follows is not due for some ticks.
	playTicks(timeline, tick, recorder, 12);

	CHECK(from.reads.size() == reads);
	CHECK(to.consecutive());
	CHECK(recorder.contiguous);
	const size_t silence = before + static_cast<size_t>(change.fadeOut);
	const size_t turn = silence + static_cast<size_t>(change.silence);
	REQUIRE(recorder.samples.size() > turn + static_cast<size_t>(change.fadeIn));
	bool shaped = true;
	for (size_t i = before; i < recorder.samples.size(); ++i) {
		double gain = 0.0;
		if (i < silence) {
			gain = fadeLevel(static_cast<int64_t>(silence - 1 - i), change.fadeOut);
		} else if (i >= turn) {
			gain = fadeLevel(static_cast<int64_t>(i - turn), change.fadeIn);
		}
		shaped = shaped && std::abs(recorder.samples[i].gain - gain) < 1e-6;
	}
	CHECK(shaped);
	const auto next = std::ranges::find(recorder.chunks, recorder.samples[turn].time, &AudioChunk::time);
	REQUIRE(next != recorder.chunks.end());
	CHECK(next->channels == change.to.channels);
	CHECK(next->sampleRate == rescale(change.to.sampleRate, {change.rateTo, 1000}, {1, 1}));
	REQUIRE(next != recorder.chunks.begin());
	CHECK(std::prev(next)->sampleRate == rescale(change.from.sampleRate, {change.rateFrom, 1000}, {1, 1}));
	CHECK(std::all_of(recorder.chunks.begin(), next, [&](const AudioChunk &chunk) {
		return chunk.channels == change.from.channels && chunk.layout == change.from.layout;
	}));
	CHECK(std::abs(to.reads.front().first - frameAt(changed, next->time)) <= 1);
}

TEST_CASE("AudioTimeline counts the silence between two rates in that which ends the audio")
{
	NumberedPcm pcm({44'100, 2, 2});
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.interval = 5ms;
	tick.slowMotion = true;
	playTicks(timeline, tick, recorder, 10);
	const int64_t before = recorder.frames;
	tick.rate = 500;

	SECTION("a stop before what follows is due")
	{
		playTicks(timeline, tick, recorder, 1);
		REQUIRE(recorder.frames == before + 441 + 32);
		playTicks(timeline, tick, recorder, 1);
		REQUIRE(recorder.frames == before + 441 + 32);
		tick.playing = false;
	}
	SECTION("a place without audio")
	{
		tick.position = tick.clipEnd - 5ms;
	}
	timeline.tick(tick, recorder);
	CHECK(recorder.frames == before + 441 + 1024 + 32);
	CHECK(recorder.tail() == 1024 + 32);
	CHECK(recorder.contiguous);
	CHECK(recorder.chunks.back().sampleRate == 44'100);
}

TEST_CASE("AudioTimeline stops and starts when slow motion loses and gets its audio")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.rate = 500;
	playTicks(timeline, tick, recorder, 5);
	REQUIRE(recorder.chunks.empty());
	tick.slowMotion = true;
	const Nanoseconds first = tick.videoTime + tick.interval;
	playTicks(timeline, tick, recorder, 10);
	REQUIRE_FALSE(recorder.chunks.empty());
	CHECK(recorder.chunks.front().time == first);

	const int64_t before = recorder.frames;
	const size_t reads = pcm.reads.size();
	tick.slowMotion = false;
	playTicks(timeline, tick, recorder, 1);
	const int64_t stopped = before + kFade / 2 + 1024 + 32;
	REQUIRE(recorder.frames == stopped);
	CHECK(recorder.tail() == 1024 + 32);
	const Nanoseconds end = recorder.end();
	const bool atOnce = GENERATE(true, false);
	playTicks(timeline, tick, recorder, atOnce ? 1 : 30);
	CHECK(recorder.frames == stopped);
	CHECK(pcm.reads.size() == reads);

	// The silence is over whatever the rate that follows it.
	tick.slowMotion = true;
	tick.rate = GENERATE(500, 750);
	const Nanoseconds lost = tick.rate == 500 ? 0ns : lostTime(24'000);
	const Nanoseconds start = atOnce ? end - lost : tick.videoTime + tick.interval;
	const AudioTick again = tick;
	playTicks(timeline, tick, recorder, 10);
	REQUIRE(recorder.frames > stopped);
	const Sample &sample = recorder.samples[static_cast<size_t>(stopped)];
	CHECK(sample.time == start);
	CHECK(std::abs(sample.frame - frameAt(again, start)) <= 1);
	CHECK(recorder.contiguous == atOnce);
	CHECK(recorder.largestStep() <= steepest(kFade / 2));
}

TEST_CASE("AudioTimeline keeps its bounds while the rate is dragged")
{
	const uint32_t sampleRate = GENERATE(48'000u, 44'100u);
	const Nanoseconds interval =
		GENERATE(Nanoseconds{4'166'667}, Nanoseconds{8'333'333}, Nanoseconds{16'666'667}, Nanoseconds{40ms});
	const int each = GENERATE(1, 2, 5);
	CAPTURE(sampleRate, interval.count(), each);
	NumberedPcm pcm({sampleRate, 2, 2});
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.interval = interval;
	tick.slowMotion = true;

	// The slowest rate has the longest frames and the fewest of them in a fade.
	const uint32_t slowest = sampleRate / 4;
	const Nanoseconds ending = 10ms + timeOf(32 + 1, slowest);
	Nanoseconds furthest{0};
	bool behind = false;
	for (int i = 0; i < 200; ++i) {
		tick.rate = 250 + i / each * 137 % 751;
		const size_t chunks = recorder.chunks.size();
		timeline.tick(tick, recorder);
		furthest = std::max(furthest, recorder.end() - tick.videoTime);
		behind = behind || (recorder.chunks.size() > chunks && recorder.chunks[chunks].time < tick.videoTime);
		playFor(tick, interval);
	}
	CHECK_FALSE(behind);
	CHECK(furthest <= 2 * interval + kLeadMargin + ending);
	CHECK(recorder.contiguous);
	CHECK(recorder.intact);
	CHECK(recorder.largestStep() <= steepest(slowest / 100, true));
	int silent = 0;
	int longest = 0;
	for (const Sample &sample : recorder.samples) {
		silent = sample.gain == 0.0f ? silent + 1 : 0;
		longest = std::max(longest, silent);
	}
	CHECK(longest == 32);

	// Once the rate rests the audio is whole again.
	playTicks(timeline, tick, recorder, 20);
	CHECK(recorder.samples.back().gain == 1.0f);
	CHECK(std::abs(recorder.samples.back().frame - frameAt(tick, recorder.samples.back().time)) <= 2);
}

TEST_CASE("AudioTimeline stays with the end of libobs while the rate is dragged")
{
	const uint32_t sampleRate = GENERATE(48'000u, 44'100u);
	const Nanoseconds interval = GENERATE(Nanoseconds{8'333'333}, Nanoseconds{16'666'667}, Nanoseconds{33'333'333});
	const Nanoseconds length = GENERATE(Nanoseconds{500ms}, Nanoseconds{2s}, Nanoseconds{5s});
	const int each = GENERATE(1, 3);
	CAPTURE(sampleRate, interval.count(), length.count(), each);
	NumberedPcm pcm({sampleRate, 2, 2});
	LibobsEnd libobs;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.interval = interval;
	tick.slowMotion = true;
	playTicks(timeline, tick, libobs, 10);
	dragRate(timeline, tick, libobs, length, each);
	// One hole or one overlap of any of the changes would be a click.
	CHECK(libobs.kept == 1);
	CHECK(libobs.furthest < 2ms);

	SECTION("then it plays on")
	{
		playTicks(timeline, tick, libobs, 20);
		CHECK(libobs.kept == 1);
	}
	SECTION("then it pauses")
	{
		tick.playing = false;
		playTicks(timeline, tick, libobs, 1);
		CHECK(libobs.end - libobs.soundEnd >= timeOf(1024, kOutputRate) - 1us);
		playTicks(timeline, tick, libobs, 30);
		tick.playing = true;
		playTicks(timeline, tick, libobs, 10);
		CHECK(libobs.kept == 2);
	}
	SECTION("then it stalls")
	{
		// The first of these leave no more than the gap before what comes next.
		const Nanoseconds late = GENERATE(Nanoseconds{2ms}, Nanoseconds{40ms}, Nanoseconds{1s});
		playFor(tick, libobs.end + late - tick.videoTime);
		playTicks(timeline, tick, libobs, 20);
		CHECK(libobs.kept == 2);
	}
	CHECK(libobs.furthest < 2ms);
}

TEST_CASE("AudioTimeline changes its rate on the tick at the soonest")
{
	NumberedPcm pcm(kStereo);
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.slowMotion = true;
	tick.rate = 250;
	playTicks(timeline, tick, recorder, 5);
	tick.playing = false;
	timeline.tick(tick, recorder);
	const Nanoseconds end = recorder.end();
	recorder.clear();

	const Nanoseconds lost = lostTime(12'000);
	const Nanoseconds before = GENERATE_COPY(Nanoseconds{1}, lost - 1ns, lost, lost + 1ns, Nanoseconds{5ms});
	CAPTURE(before.count());
	tick.playing = true;
	tick.rate = 500;
	tick.videoTime = end - before;
	timeline.tick(tick, recorder);
	REQUIRE_FALSE(recorder.chunks.empty());
	CHECK(recorder.chunks.front().time == std::max(tick.videoTime, end - lost));
	CHECK(std::abs(recorder.samples.front().frame - frameAt(tick, recorder.chunks.front().time)) <= 1);
}

TEST_CASE("AudioTimeline follows a rate that rounds to the one it plays at")
{
	// 200 Hz both at 0.5x and at 0.501x, where 200.4 would be right.
	NumberedPcm pcm({400, 2, 2});
	Recorder recorder;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.clipEnd = kClipStart + 1min;
	tick.slowMotion = true;
	tick.rate = 500;
	playTicks(timeline, tick, recorder, 20);
	const auto before = static_cast<size_t>(recorder.frames);
	CHECK(pcm.consecutive());

	tick.rate = 501;
	const AudioTick changed = tick;
	playTicks(timeline, tick, recorder, 60);
	CHECK(pcm.consecutive());
	CHECK(std::all_of(recorder.samples.begin() + static_cast<std::ptrdiff_t>(before), recorder.samples.end(),
			  [](const Sample &sample) { return sample.gain == 1.0f; }));
	playTicks(timeline, tick, recorder, 1'140);
	CHECK_FALSE(pcm.consecutive());
	CHECK(recorder.contiguous);
	int64_t furthest = 0;
	for (size_t i = before; i < recorder.samples.size(); ++i) {
		const Sample &sample = recorder.samples[i];
		furthest = std::max(furthest, std::abs(sample.frame - frameAt(changed, sample.time)));
	}
	// Five milliseconds are two frames, and each side rounds.
	CHECK(furthest <= 3);
}

TEST_CASE("AudioTimeline stays with the playhead through a long clip at a rounded rate")
{
	struct Case {
		uint32_t sampleRate;
		int32_t rate;
		int resyncs;
	};
	// 14,685.3 Hz loses five milliseconds of the clip in about twelve minutes.
	const Case slow = GENERATE(Case{48'000, 333, 0}, Case{44'100, 333, 2});
	CAPTURE(slow.sampleRate, slow.rate);
	NumberedPcm pcm({slow.sampleRate, 2, 2});
	pcm.fill = false;
	Recorder recorder;
	recorder.keepSamples = false;
	AudioTimeline timeline;
	AudioTick tick = playingTick(pcm);
	tick.clipEnd = kClipStart + 1h;
	tick.slowMotion = true;
	tick.rate = slow.rate;
	const AudioTick start = tick;

	const Rational frameTime{1, 30};
	tick.interval = Nanoseconds{33'333'333};
	const int64_t fade = rescale(slow.sampleRate, {slow.rate, 100'000}, {1, 1});
	Nanoseconds furthest{0};
	for (int64_t i = 0; i < 30 * 60 * 30; ++i) {
		const Nanoseconds elapsed{rescale(i, frameTime, tapeloop::kNanosecondTimebase)};
		tick.videoTime = start.videoTime + elapsed;
		tick.position = start.position + Nanoseconds{elapsed.count() * slow.rate / 1000};
		timeline.tick(tick, recorder);
		const Nanoseconds wanted =
			tick.position + Nanoseconds{(recorder.end() - tick.videoTime).count() * slow.rate / 1000};
		const Nanoseconds played = kClipStart + timeOf(pcm.readEnd() - fade, slow.sampleRate);
		furthest = std::max(furthest, distance(wanted, played));
	}
	CHECK(recorder.contiguous);
	CHECK(furthest <= 5ms + timeOf(1, slow.sampleRate));
	int resyncs = 0;
	for (size_t i = 1; i < pcm.reads.size(); ++i) {
		resyncs += pcm.reads[i - 1].first + pcm.reads[i - 1].frames != pcm.reads[i].first ? 1 : 0;
	}
	CHECK(resyncs == slow.resyncs);
}

TEST_CASE("AudioTimeline does not allocate in a tick")
{
	NumberedPcm pcm({192'000, 8, 8});
	NumberedPcm other(kStereo);
	pcm.reads.reserve(4096);
	other.reads.reserve(4096);
	Recorder recorder;
	recorder.keepSamples = false;
	recorder.chunks.reserve(8192);
	// The longest fade needs the most memory.
	AudioTimeline timeline({44'100, GENERATE(Nanoseconds{10ms}, Nanoseconds::max())});
	AudioTick tick = playingTick(pcm);
	tick.interval = 100ms;
	tick.slowMotion = true;

	size_t allocations = 0;
	{
		const tapeloop::test::AllocationCounter counter;
		for (int i = 0; i < 40; ++i) {
			timeline.tick(tick, recorder);
			playFor(tick, i == 5 ? Nanoseconds{1s} : tick.interval);
			tick.playing = i % 12 != 10;
			tick.rate = i % 9 < 5 ? 1000 : 250 + 7 * i;
			tick.position += i == 15 ? 2s : 0s;
			tick.shown = i < 20 ? 1 : 2;
			tick.pcm = i < 30 ? &pcm : &other;
			if (i == 25) {
				tick.position = tick.clipEnd - 300ms;
			} else if (i == 32) {
				tick.position = tick.clipStart;
			}
		}
		allocations = counter.count();
	}
	CHECK(allocations == 0);
	CHECK_FALSE(recorder.chunks.empty());
	CHECK_FALSE(other.reads.empty());
}
