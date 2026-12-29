// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioWindow.hpp"

#include "AllocationCounter.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <numbers>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AudioChunk;
using tapeloop::AudioSink;
using tapeloop::AudioTick;
using tapeloop::AudioTimeline;
using tapeloop::AudioWindow;
using tapeloop::FrameRange;
using tapeloop::framesNeeded;
using tapeloop::kMaxPcmChannels;
using tapeloop::Nanoseconds;
using tapeloop::PcmFormat;
using tapeloop::PcmProvider;
using tapeloop::rescale;
using Follow = tapeloop::AudioWindow::Follow;

namespace {

constexpr Nanoseconds kClipStart = 40s;
constexpr PcmFormat kStereo{48'000, 2, 2};
// Ten seconds at 48 kHz.
constexpr int64_t kClipFrames = 480'000;
constexpr int64_t kFade = 480;
constexpr int64_t kBehind = 4'800;
// What the window has room for when it is made for a second ahead.
constexpr int64_t kRoom = kBehind + 48'000 + kFade;
// What rounding adds to each end of the frames that a tick needs.
constexpr int64_t kRounding = 3;
constexpr int64_t kMinFrame = std::numeric_limits<int64_t>::min();
constexpr int64_t kMaxFrame = std::numeric_limits<int64_t>::max();

int64_t framesAt(Nanoseconds time, uint32_t sampleRate = 48'000)
{
	return rescale(time.count(), tapeloop::kNanosecondTimebase, {1, static_cast<int32_t>(sampleRate)});
}

Nanoseconds timeOf(int64_t frames, uint32_t sampleRate = 48'000)
{
	return Nanoseconds{rescale(frames, {1, static_cast<int32_t>(sampleRate)}, tapeloop::kNanosecondTimebase)};
}

double fadeLevel(int64_t framesFromSilence)
{
	if (framesFromSilence >= kFade) {
		return 1.0;
	}
	return 0.5 - 0.5 * std::cos(std::numbers::pi * (static_cast<double>(framesFromSilence) + 0.5) /
				    static_cast<double>(kFade));
}

// A clip of ten seconds that plays at 50 fps, with the playhead at a frame.
AudioTick tickAt(int64_t frame)
{
	AudioTick tick;
	tick.videoTime = 100s;
	tick.interval = 20ms;
	tick.withAudio = true;
	tick.shown = 1;
	tick.clipStart = kClipStart;
	tick.clipEnd = kClipStart + 10s;
	tick.position = kClipStart + timeOf(frame);
	tick.playing = true;
	return tick;
}

// Audio of [first, last) without a join. Its frames are numbered from `number` on.
struct Stretch {
	int64_t first = 0;
	int64_t last = 0;
	bool fadesIn = false;
	bool fadesOut = false;
	int64_t number = 0;

	double gainAt(int64_t frame) const
	{
		return (fadesIn ? fadeLevel(frame - first) : 1.0) * (fadesOut ? fadeLevel(last - frame - 1) : 1.0);
	}
};

Stretch stretch(int64_t first, int64_t last, bool fadesIn, bool fadesOut)
{
	return {first, last, fadesIn, fadesOut, first};
}

struct Sample {
	float gain = 0.0f;
	// Of the frame it was given as, or -1 for silence.
	int64_t number = -1;
};

// The window limits what is louder than 4, so frames are counted in steps this small. A float
// counts exactly up to 2^24 of them.
constexpr float kStep = 0x1p-22f;

// Audio whose first channel is constant, so that it carries the gain, and whose second counts
// the frames.
size_t give(AudioWindow &window, int64_t first, int64_t frames, std::optional<int64_t> number = {})
{
	const std::vector<float> ones(static_cast<size_t>(frames), 1.0f);
	std::vector<float> numbers(static_cast<size_t>(frames));
	for (size_t frame = 0; frame < numbers.size(); ++frame) {
		numbers[frame] = kStep * static_cast<float>(number.value_or(first) + static_cast<int64_t>(frame) + 1);
	}
	const std::array<const float *, 2> planes{ones.data(), numbers.data()};
	return window.write(first, ones.size(), planes.data());
}

std::vector<Sample> samplesOf(const std::vector<float> &gains, const std::vector<float> &numbers)
{
	std::vector<Sample> samples(gains.size());
	for (size_t frame = 0; frame < samples.size(); ++frame) {
		samples[frame].gain = gains[frame];
		if (gains[frame] != 0.0f) {
			samples[frame].number = std::llround(numbers[frame] / (kStep * gains[frame])) - 1;
		}
	}
	return samples;
}

std::vector<Sample> readFrom(AudioWindow::Reading &reading, int64_t first, int64_t frames)
{
	// The memory starts out as noise, which a read has to replace.
	std::vector<float> gains(static_cast<size_t>(frames), 7.0f);
	std::vector<float> numbers(static_cast<size_t>(frames), 7.0f);
	const std::array<float *, 2> planes{gains.data(), numbers.data()};
	reading.read(first, gains.size(), planes.data());
	return samplesOf(gains, numbers);
}

std::vector<Sample> read(AudioWindow &window, const AudioTick &tick, FrameRange range)
{
	AudioWindow::Reading reading(window, tick);
	return readFrom(reading, range.begin, range.end - range.begin);
}

FrameRange covered(AudioWindow &window, const AudioTick &tick)
{
	return AudioWindow::Reading(window, tick).covered();
}

bool plays(AudioWindow &window, const AudioTick &tick)
{
	return AudioWindow::Reading(window, tick).pcm() != nullptr;
}

Follow follow(AudioWindow &window, const AudioTick &tick)
{
	{
		const AudioWindow::Reading reading(window, tick);
	}
	return window.follow(tick.shown);
}

// A window for a second of audio ahead of the playhead, started there.
void start(AudioWindow &window, const AudioTick &tick)
{
	REQUIRE(window.prepare(kStereo, 1s));
	REQUIRE(follow(window, tick) == Follow::StartedOver);
}

// The first frame, counted from the clip's start, that is not as these stretches say, with
// silence between them.
std::optional<int64_t> firstWrong(const std::vector<Sample> &samples, int64_t first,
				  const std::vector<Stretch> &stretches)
{
	for (size_t i = 0; i < samples.size(); ++i) {
		const int64_t frame = first + static_cast<int64_t>(i);
		const auto in = std::ranges::find_if(stretches, [frame](const Stretch &stretch) {
			return frame >= stretch.first && frame < stretch.last;
		});
		const Sample &sample = samples[i];
		if (in == stretches.end()) {
			if (sample.gain != 0.0f) {
				return frame;
			}
		} else if (sample.number != in->number + frame - in->first ||
			   std::abs(sample.gain - in->gainAt(frame)) > 1e-6) {
			return frame;
		}
	}
	return std::nullopt;
}

// The same for all that the window covers.
std::optional<int64_t> firstWrong(AudioWindow &window, const AudioTick &tick, const std::vector<Stretch> &stretches)
{
	const FrameRange range = covered(window, tick);
	return firstWrong(read(window, tick, range), range.begin, stretches);
}

} // namespace

TEST_CASE("framesNeeded is what a tick documents, in frames of the clip")
{
	AudioTick tick = tickAt(24'000);

	SECTION("at the normal rate")
	{
		CHECK(framesNeeded(tick, 48'000) ==
		      FrameRange{24'000 - 240 - kRounding, 24'000 + 48 * 41 + 240 + 480 + kRounding});
	}
	SECTION("at another sample rate")
	{
		CHECK(framesNeeded(tick, 192'000) ==
		      FrameRange{4 * (24'000 - 240) - kRounding, 4 * (24'000 + 48 * 41 + 240 + 480) + kRounding});
	}
	SECTION("slowed down")
	{
		tick.rate = 250;
		CHECK(framesNeeded(tick, 48'000) ==
		      FrameRange{24'000 - 240 - kRounding, 24'000 + 12 * 41 + 240 + 480 + kRounding});
	}
	SECTION("while nothing plays")
	{
		const FrameRange playing = framesNeeded(tick, 48'000);
		tick.playing = false;
		tick.withAudio = false;
		tick.scrubbing = true;
		CHECK(framesNeeded(tick, 48'000) == playing);
	}
	SECTION("backwards, as if it stood")
	{
		tick.rate = GENERATE(0, -1, -1000, std::numeric_limits<int32_t>::min());
		CHECK(framesNeeded(tick, 48'000) ==
		      FrameRange{24'000 - 240 - kRounding, 24'000 + 240 + 480 + kRounding});
	}
	SECTION("within the clip")
	{
		tick = tickAt(100);
		CHECK(framesNeeded(tick, 48'000).begin == 0);
		tick = tickAt(kClipFrames - 100);
		CHECK(framesNeeded(tick, 48'000) == FrameRange{kClipFrames - 340 - kRounding, kClipFrames});
	}
	SECTION("outside the clip")
	{
		tick = tickAt(-48'000);
		CHECK(framesNeeded(tick, 48'000) == FrameRange{0, 0});
		tick = tickAt(kClipFrames + 48'000);
		CHECK(framesNeeded(tick, 48'000) == FrameRange{kClipFrames, kClipFrames});
		tick.clipEnd = kClipStart - 1s;
		CHECK(framesNeeded(tick, 48'000) == FrameRange{0, 0});
	}
	SECTION("with an interval no video has")
	{
		tick.interval = GENERATE(Nanoseconds{0}, Nanoseconds::min());
		CHECK(framesNeeded(tick, 48'000).end == 24'000 + 48 * 3 + 240 + 480 + kRounding);
		tick.interval = Nanoseconds::max();
		CHECK(framesNeeded(tick, 48'000).end == 24'000 + 48 * 1501 + 240 + 480 + kRounding);
	}
	SECTION("without a sample rate")
	{
		CHECK(framesNeeded(tick, 0) == FrameRange{});
		CHECK(framesNeeded(tick, std::numeric_limits<uint32_t>::max()) == FrameRange{});
	}
}

TEST_CASE("framesNeeded stays within the clip at the ends of the clock")
{
	AudioTick longest;
	longest.clipStart = Nanoseconds::min();
	longest.clipEnd = Nanoseconds::max();
	longest.position = Nanoseconds::max();
	const int64_t frames = framesAt(Nanoseconds::max());
	CHECK(framesNeeded(longest, 48'000) == FrameRange{frames - 240 - kRounding, frames});
	longest.position = Nanoseconds::min();
	CHECK(framesNeeded(longest, 48'000).begin == 0);

	const std::array<Nanoseconds, 5> times{Nanoseconds::min(), Nanoseconds{-1}, Nanoseconds{0}, kClipStart,
					       Nanoseconds::max()};
	const uint32_t sampleRate = GENERATE(1u, 48'000u, 192'000u);
	for (const Nanoseconds position : times) {
		for (const Nanoseconds clipStart : times) {
			for (const Nanoseconds clipEnd : times) {
				AudioTick tick;
				tick.interval = Nanoseconds::max();
				tick.rate = std::numeric_limits<int32_t>::max();
				tick.position = position;
				tick.clipStart = clipStart;
				tick.clipEnd = clipEnd;
				const FrameRange range = framesNeeded(tick, sampleRate);
				const int64_t clip = framesAt(tapeloop::saturatingSub(clipEnd, clipStart), sampleRate);
				CHECK(range.begin >= 0);
				CHECK(range.begin <= range.end);
				CHECK(range.end <= std::max(clip, int64_t{0}));
			}
		}
	}
}

namespace {

// Tells what was read of it.
class CountingPcm final : public PcmProvider {
public:
	explicit CountingPcm(PcmFormat format) : format_(format) {}

	PcmFormat format() const noexcept override { return format_; }
	void read(int64_t first, size_t frames, float *const *planes) noexcept override
	{
		range.begin = std::min(range.begin, first);
		range.end = std::max(range.end, first + static_cast<int64_t>(frames));
		for (size_t channel = 0; channel < format_.channels; ++channel) {
			std::fill_n(planes[channel], frames, 1.0f);
		}
	}

	FrameRange range{kMaxFrame, kMinFrame};

private:
	PcmFormat format_;
};

class ChunkCounter final : public AudioSink {
public:
	void push(const AudioChunk &) noexcept override { ++chunks; }

	int chunks = 0;
};

} // namespace

TEST_CASE("framesNeeded holds all that a timeline reads and little more")
{
	const uint32_t sampleRate = GENERATE(48'000u, 44'100u, 11'025u, 192'000u, 1'000u);
	const Nanoseconds interval = GENERATE(Nanoseconds{16'666'667}, Nanoseconds{33'366'667}, Nanoseconds{750ms});
	const int32_t rate = GENERATE(1000, 787, 333, 250);
	CAPTURE(sampleRate, interval, rate);

	// Everywhere in a frame, and as far from the audio as the timeline lets the playhead go.
	Nanoseconds furthestBehind{0};
	Nanoseconds furthestAhead{0};
	const Nanoseconds oneFrame = timeOf(1, sampleRate);
	for (const Nanoseconds off : {Nanoseconds{0ns}, Nanoseconds{4'999'990ns}, Nanoseconds{-4'999'990ns}}) {
		for (int64_t phase = 0; phase < 97; ++phase) {
			CountingPcm pcm({sampleRate, 1, 1});
			ChunkCounter sink;
			AudioTimeline timeline;
			AudioTick tick = tickAt(0);
			tick.interval = interval;
			tick.clipEnd = kClipStart + 1000s;
			tick.position = kClipStart + 100s + oneFrame * phase / 97;
			tick.rate = rate;
			tick.slowMotion = true;
			tick.pcm = &pcm;
			for (int i = 0; i < 4; ++i) {
				pcm.range = {kMaxFrame, kMinFrame};
				timeline.tick(tick, sink);
				const FrameRange needed = framesNeeded(tick, sampleRate);
				if (pcm.range.begin < pcm.range.end) {
					REQUIRE(pcm.range.begin >= needed.begin);
					REQUIRE(pcm.range.end <= needed.end);
					const Nanoseconds before = timeOf(needed.end - pcm.range.end, sampleRate);
					furthestAhead = std::max(furthestAhead, before);
				}
				furthestBehind = std::max(furthestBehind, tick.position - kClipStart -
										  timeOf(needed.begin, sampleRate));
				tick.videoTime += interval;
				tick.position += Nanoseconds{interval.count() * rate / 1000} + (i == 0 ? off : 0ns);
			}
		}
	}
	// The tolerance on both sides, and the part of a fade that lasts longer slowed down.
	CHECK(furthestBehind <= 5ms + 5 * oneFrame);
	CHECK(furthestAhead <= 10ms + 10us * (1000 - rate) + 8 * oneFrame);
}

TEST_CASE("AudioWindow covers what was written but for the last fade of it")
{
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	start(window, tick);
	CHECK(window.next() == 0);
	CHECK(window.room() == kRoom);
	CHECK(covered(window, tick) == FrameRange{0, 0});

	// Less than a fade could still have to fade out from its first frame.
	CHECK(give(window, 0, 400) == 400);
	CHECK(window.next() == 400);
	CHECK(window.room() == kRoom - 400);
	CHECK(covered(window, tick) == FrameRange{0, 0});
	CHECK(give(window, 400, 1'024) == 1'024);
	CHECK(covered(window, tick) == FrameRange{0, 1'424 - kFade});
	CHECK(give(window, 1'424, 1'024) == 1'024);
	CHECK(covered(window, tick) == FrameRange{0, 2'448 - kFade});
	CHECK(firstWrong(window, tick, {stretch(0, 2'448, false, false)}) == std::nullopt);
}

TEST_CASE("AudioWindow is only for the timeline once it covers all that a tick needs")
{
	AudioWindow window;
	const AudioTick tick = tickAt(24'000);
	CHECK_FALSE(plays(window, tick));
	REQUIRE(window.prepare(kStereo, 1s));
	CHECK_FALSE(plays(window, tick));
	REQUIRE(follow(window, tick) == Follow::StartedOver);
	const FrameRange needed = framesNeeded(tick, 48'000);
	const int64_t first = needed.begin - kBehind;
	REQUIRE(window.next() == first);

	const int64_t all = needed.end + kFade - first;
	REQUIRE(give(window, first, all - 1) == static_cast<size_t>(all - 1));
	CHECK(covered(window, tick) == FrameRange{first, needed.end - 1});
	CHECK_FALSE(plays(window, tick));
	REQUIRE(give(window, needed.end + kFade - 1, 1) == 1);
	CHECK(plays(window, tick));

	// From its first frame on.
	CHECK(plays(window, tickAt(24'000 - kBehind)));
	CHECK_FALSE(plays(window, tickAt(24'000 - kBehind - 1)));

	AudioTick other = tick;
	other.shown = 2;
	CHECK_FALSE(plays(window, other));
	CHECK(covered(window, other) == FrameRange{});
}

TEST_CASE("AudioWindow joins audio that goes on, give or take the rounding of its times")
{
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	start(window, tick);

	const int64_t off = GENERATE(-1, 0, 1);
	give(window, 0, 2'000);
	CHECK(give(window, 2'000 + off, 1'000, 2'000) == 1'000);
	CHECK(window.next() == 3'000);
	// The first piece too, when it starts a frame late.
	CHECK(firstWrong(window, tick, {stretch(0, 3'000, false, false)}) == std::nullopt);
}

TEST_CASE("AudioWindow does not add up the rounding of a long clip")
{
	const uint32_t sampleRate = 44'100;
	AudioWindow window;
	AudioTick tick = tickAt(0);
	tick.clipEnd = kClipStart + 600s;
	REQUIRE(window.prepare({sampleRate, 2, 2}, 1s));
	REQUIRE(follow(window, tick) == Follow::StartedOver);

	// Packets counted from a time that falls between two frames of the clip, rounded down to a
	// nanosecond each.
	const Nanoseconds phase = GENERATE(Nanoseconds{0}, Nanoseconds{11'338}, Nanoseconds{11'337});
	int64_t late = 0;
	int64_t early = 0;
	bool joined = true;
	for (int64_t packet = 0; packet < 600 * 44'100 / 1024; ++packet) {
		const Nanoseconds time = phase + Nanoseconds{packet * 1024 * 1'000'000'000 / sampleRate};
		const int64_t frame = framesAt(time, sampleRate);
		late = std::max(late, window.next() - frame);
		early = std::max(early, frame - window.next());
		// Any fade would leave less covered than this.
		give(window, frame, 1024, 0);
		tick.position = kClipStart + time;
		REQUIRE(follow(window, tick) == Follow::GoesOn);
		const FrameRange range = covered(window, tick);
		joined = joined && window.next() - range.end == 441;
		for (const Sample &sample : read(window, tick, {std::max(range.begin, range.end - 1024), range.end})) {
			joined = joined && sample.gain == 1.0f;
		}
	}
	CHECK(joined);
	CHECK(late <= 1);
	CHECK(early <= 1);
}

TEST_CASE("AudioWindow does not hide that audio drifts from its times")
{
	AudioWindow window;
	AudioTick tick = tickAt(0);
	start(window, tick);

	// Each piece starts a frame later than the one before it ended.
	give(window, 0, 1'000);
	give(window, 1'001, 1'000);
	give(window, 2'002, 1'000);
	CHECK(window.next() == 3'002);
	CHECK(firstWrong(window, tick,
			 {{0, 1'000, false, false, 0},
			  {1'000, 2'000, false, true, 1'001},
			  {2'002, 3'002, true, false, 2'002}}) == std::nullopt);
}

TEST_CASE("AudioWindow fades around a hole of any length")
{
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	start(window, tick);
	const int64_t hole = GENERATE(2, 100, 480, 5'000);
	const bool said = GENERATE(false, true);
	CAPTURE(hole, said);

	give(window, 0, 3'000);
	if (said) {
		CHECK(window.silence(3'000 + hole));
		// All of it is known: only audio follows silence, and it fades in.
		CHECK(covered(window, tick) == FrameRange{0, 3'000 + hole});
		CHECK(window.silence(3'000));
		CHECK(window.next() == 3'000 + hole);
	}
	CHECK(give(window, 3'000 + hole, 2'000) == 2'000);
	CHECK(covered(window, tick) == FrameRange{0, 5'000 + hole - kFade});
	CHECK(firstWrong(window, tick,
			 {stretch(0, 3'000, false, true), stretch(3'000 + hole, 5'000 + hole, true, false)}) ==
	      std::nullopt);
}

TEST_CASE("AudioWindow takes silence of a frame for rounding")
{
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	start(window, tick);

	CHECK(window.silence(1));
	give(window, 1, 2'000, 0);
	CHECK(window.silence(2'001));
	CHECK(window.next() == 2'000);
	give(window, 2'001, 1'000, 2'000);
	CHECK(firstWrong(window, tick, {stretch(0, 3'000, false, false)}) == std::nullopt);
}

TEST_CASE("AudioWindow fades audio shorter than a fade both in and out")
{
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	start(window, tick);

	give(window, 0, 1'000);
	give(window, 1'100, 200);
	CHECK(covered(window, tick) == FrameRange{0, 1'100});
	give(window, 1'310, 1);
	give(window, 1'320, 300);
	give(window, 1'620, 300);
	CHECK(window.silence(4'000));
	CHECK(covered(window, tick) == FrameRange{0, 4'000});
	CHECK(firstWrong(window, tick,
			 {stretch(0, 1'000, false, true), stretch(1'100, 1'300, true, true),
			  stretch(1'310, 1'311, true, true), stretch(1'320, 1'920, true, true)}) == std::nullopt);
}

TEST_CASE("AudioWindow lets the later of two pieces that overlap win")
{
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	start(window, tick);
	const int64_t overlap = GENERATE(2, 300, 1'024, 6'000);
	CAPTURE(overlap);

	give(window, 0, 10'000);
	const int64_t join = 10'000 - overlap;
	// The numbers of the later one differ, to tell them apart.
	SECTION("and goes on from it")
	{
		CHECK(give(window, join, 1'000, 50'000) == 1'000);
		CHECK(window.next() == join + 1'000);
		CHECK(covered(window, tick) == FrameRange{0, join + 1'000 - kFade});
		CHECK(give(window, join + 1'000, 2'000, 51'000) == 2'000);
		CHECK(firstWrong(window, tick,
				 {stretch(0, join, false, true), {join, join + 3'000, true, false, 50'000}}) ==
		      std::nullopt);
	}
	SECTION("when it is short")
	{
		CHECK(give(window, join, 1, 50'000) == 1);
		CHECK(covered(window, tick) == FrameRange{0, join});
		CHECK(give(window, join + 1, 2'000, 50'001) == 2'000);
		CHECK(firstWrong(window, tick,
				 {stretch(0, join, false, true), {join, join + 2'001, true, false, 50'000}}) ==
		      std::nullopt);
	}
}

TEST_CASE("AudioWindow lets audio that was read go on while it fades out")
{
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	start(window, tick);
	give(window, 0, 10'000);
	CHECK(firstWrong(read(window, tick, {0, 8'000}), 0, {stretch(0, 10'000, false, false)}) == std::nullopt);

	// Its first 480 frames are those that the earlier audio fades out in.
	SECTION("before the later piece")
	{
		CHECK(give(window, 8'000, 2'000, 50'000) == 2'000);
		CHECK(window.next() == 10'000);
		CHECK(firstWrong(read(window, tick, {8'000, 9'520}), 8'000,
				 {stretch(0, 8'480, false, true), {8'480, 10'000, true, false, 50'480}}) ==
		      std::nullopt);
	}
	SECTION("or until it ends")
	{
		CHECK(firstWrong(read(window, tick, {8'000, 9'520}), 8'000, {stretch(0, 10'000, false, false)}) ==
		      std::nullopt);
		CHECK(give(window, 9'000, 2'000, 50'000) == 2'000);
		CHECK(window.next() == 11'000);
		CHECK(firstWrong(read(window, tick, {9'520, 10'520}), 9'520,
				 {stretch(0, 10'000, false, true), {10'000, 11'000, true, false, 51'000}}) ==
		      std::nullopt);
	}
	SECTION("and drops a piece that ends before that")
	{
		CHECK(give(window, 8'000, 480, 50'000) == 480);
		CHECK(give(window, 100, 480, 50'000) == 480);
		CHECK(give(window, kMinFrame, 480, 50'000) == 480);
		CHECK(window.next() == 10'000);
		CHECK(covered(window, tick) == FrameRange{0, 9'520});
		CHECK(firstWrong(window, tick, {stretch(0, 10'000, false, false)}) == std::nullopt);
	}
}

TEST_CASE("AudioWindow lets a piece win over silence and what comes before it")
{
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	start(window, tick);
	give(window, 0, 5'000);
	REQUIRE(window.silence(8'000));

	SECTION("from its first frame")
	{
		CHECK(give(window, 6'000, 1'000) == 1'000);
		CHECK(window.next() == 7'000);
		CHECK(firstWrong(window, tick, {stretch(0, 5'000, false, true), stretch(6'000, 7'000, true, false)}) ==
		      std::nullopt);
	}
	SECTION("from where the silence was read to, without a fade out")
	{
		read(window, tick, {0, 6'500});
		CHECK(give(window, 6'000, 1'000) == 1'000);
		CHECK(window.next() == 7'000);
		CHECK(firstWrong(window, tick, {stretch(0, 5'000, false, true), {6'500, 7'000, true, false, 6'500}}) ==
		      std::nullopt);
	}
	SECTION("from there too when the silence went on in two times")
	{
		read(window, tick, {0, 6'500});
		REQUIRE(give(window, 1'000'000, 1'000) == 0);
		CHECK(give(window, 6'000, 1'000) == 1'000);
		CHECK(firstWrong(window, tick, {stretch(0, 5'000, false, true), {6'500, 7'000, true, false, 6'500}}) ==
		      std::nullopt);
	}
	SECTION("back to the audio before it, which fades out twice where both fades fall")
	{
		read(window, tick, {0, 4'000});
		CHECK(give(window, 4'700, 3'000, 50'000) == 3'000);
		CHECK(window.next() == 7'700);
		const std::vector<Sample> samples = read(window, tick, {4'000, 7'220});
		CHECK(firstWrong({samples.begin() + 700, samples.end()}, 4'700,
				 {{4'700, 7'700, true, false, 50'000}}) == std::nullopt);
		bool right = true;
		for (int64_t frame = 4'000; frame < 4'700; ++frame) {
			const Sample &sample = samples[static_cast<size_t>(frame - 4'000)];
			const double gain = fadeLevel(4'699 - frame) * fadeLevel(4'999 - frame);
			right = right && sample.number == frame && std::abs(sample.gain - gain) < 1e-6;
		}
		CHECK(right);
	}
	SECTION("no further back than what was read of that audio lets it")
	{
		read(window, tick, {0, 4'000});
		CHECK(give(window, 3'000, 4'000) == 4'000);
		CHECK(window.next() == 7'000);
		const std::vector<Sample> samples = read(window, tick, {4'000, 6'520});
		CHECK(firstWrong(samples, 4'000,
				 {stretch(0, 4'480, false, true), {4'480, 7'000, true, false, 4'480}}) == std::nullopt);
	}
	SECTION("up to the silence if that audio was read almost to its end")
	{
		read(window, tick, {0, 4'900});
		CHECK(give(window, 3'000, 4'000) == 4'000);
		CHECK(window.next() == 7'000);
		const std::vector<Sample> samples = read(window, tick, {4'900, 6'520});
		CHECK(firstWrong(samples, 4'900,
				 {stretch(0, 5'000, false, true), {5'000, 7'000, true, false, 5'000}}) == std::nullopt);
	}
	SECTION("back to where the window starts")
	{
		CHECK(give(window, -100, 4'000, 50'000) == 4'000);
		CHECK(window.next() == 3'900);
		CHECK(firstWrong(window, tick, {{0, 3'900, true, false, 50'100}}) == std::nullopt);
	}
}

TEST_CASE("AudioWindow lets a piece win over audio that was only read up to")
{
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	start(window, tick);
	give(window, 0, 3'000);
	REQUIRE(window.silence(5'000));
	read(window, tick, {0, 5'000});
	give(window, 5'000, 2'000);
	CHECK(give(window, 5'100, 2'000, 50'000) == 2'000);
	CHECK(firstWrong(window, tick,
			 {stretch(0, 3'000, false, true),
			  stretch(5'000, 5'100, true, true),
			  {5'100, 7'100, true, false, 50'000}}) == std::nullopt);
}

TEST_CASE("AudioWindow does not fade audio in where it starts in the middle of it")
{
	AudioWindow window;
	const AudioTick tick = tickAt(48'000);
	start(window, tick);
	const int64_t first = window.next();
	REQUIRE(first == 48'000 - 240 - kRounding - kBehind);

	SECTION("with a piece that starts before it")
	{
		CHECK(give(window, first - 2'000, 2'000) == 2'000);
		CHECK(window.next() == first);
		CHECK(give(window, first - 300, 2'000) == 2'000);
		CHECK(window.next() == first + 1'700);
		CHECK(firstWrong(window, tick, {stretch(first, first + 1'700, false, false)}) == std::nullopt);
	}
	SECTION("with one that rounds to a frame later")
	{
		CHECK(give(window, first + 1, 2'000, first) == 2'000);
		CHECK(window.next() == first + 2'000);
		CHECK(firstWrong(window, tick, {stretch(first, first + 2'000, false, false)}) == std::nullopt);
	}
	SECTION("unless it starts in a hole")
	{
		CHECK(give(window, first + 2, 2'000) == 2'000);
		CHECK(firstWrong(window, tick, {stretch(first + 2, first + 2'002, true, false)}) == std::nullopt);
	}
	SECTION("or in silence")
	{
		CHECK(window.silence(first + 700));
		CHECK(covered(window, tick) == FrameRange{first, first + 700});
		CHECK(give(window, first + 700, 2'000) == 2'000);
		CHECK(firstWrong(window, tick, {stretch(first + 700, first + 2'700, true, false)}) == std::nullopt);
	}
}

TEST_CASE("AudioWindow leaves the fade at the end of the clip to the timeline")
{
	AudioWindow window;
	const AudioTick tick = tickAt(kClipFrames - 4'000);
	start(window, tick);
	const int64_t first = window.next();
	const auto giveUntil = [&](int64_t last) {
		REQUIRE(give(window, first, last - first) > 0);
	};

	SECTION("with audio past it")
	{
		giveUntil(kClipFrames + 200);
		CHECK(covered(window, tick).end == kClipFrames + 200 - kFade);
		CHECK(window.finish());
		CHECK(covered(window, tick).end == kClipFrames + 200);
		CHECK(firstWrong(window, tick, {stretch(first, kClipFrames + 200, false, false)}) == std::nullopt);
	}
	SECTION("with audio a frame short of it")
	{
		giveUntil(kClipFrames - 1);
		CHECK(window.finish());
		CHECK(covered(window, tick).end == kClipFrames);
		CHECK(firstWrong(window, tick, {stretch(first, kClipFrames - 1, false, false)}) == std::nullopt);
	}
	SECTION("but not where the audio ends before it")
	{
		giveUntil(kClipFrames - 2);
		CHECK(window.finish());
		CHECK(covered(window, tick).end == kClipFrames);
		CHECK(firstWrong(window, tick, {stretch(first, kClipFrames - 2, false, true)}) == std::nullopt);
	}
	SECTION("nor where there is none")
	{
		CHECK(window.finish());
		CHECK(covered(window, tick) == FrameRange{first, kClipFrames});
		CHECK(firstWrong(window, tick, {}) == std::nullopt);
	}
	SECTION("nor after silence")
	{
		giveUntil(kClipFrames - 1'000);
		CHECK(window.silence(kClipFrames - 1));
		CHECK(window.finish());
		CHECK(covered(window, tick).end == kClipFrames);
		CHECK(firstWrong(window, tick, {stretch(first, kClipFrames - 1'000, false, true)}) == std::nullopt);
	}

	// Nothing after that counts, until it starts over.
	const FrameRange before = covered(window, tick);
	CHECK(window.finish());
	CHECK(give(window, kClipFrames - 3'000, 5'000, 50'000) == 5'000);
	CHECK(window.silence(kClipFrames + 5'000));
	CHECK(covered(window, tick) == before);
	CHECK(plays(window, tick));
	CHECK(plays(window, tickAt(kClipFrames + 48'000)));
	REQUIRE(follow(window, tickAt(0)) == Follow::StartedOver);
	CHECK(give(window, 0, 5'000) == 5'000);
	CHECK(covered(window, tick) == FrameRange{0, 5'000 - kFade});
}

TEST_CASE("AudioWindow takes only what fits and goes on from there")
{
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	start(window, tick);

	SECTION("audio")
	{
		CHECK(give(window, -100, 60'000, 0) == static_cast<size_t>(100 + kRoom));
		CHECK(window.room() == 0);
		CHECK(give(window, kRoom, 1'000) == 0);
		CHECK(covered(window, tick) == FrameRange{0, kRoom - kFade});

		REQUIRE(follow(window, tickAt(20'000)) == Follow::GoesOn);
		const int64_t left = framesNeeded(tickAt(20'000), 48'000).begin - kBehind;
		CHECK(window.room() == left);
		CHECK(give(window, kRoom, 1'000, 100 + kRoom) == 1'000);
		CHECK(covered(window, tick) == FrameRange{left, kRoom + 1'000 - kFade});
		// It goes around the end of the memory without a join.
		CHECK(firstWrong(window, tick, {{0, 100'000, false, false, 100}}) == std::nullopt);
	}
	SECTION("audio after a hole longer than the window")
	{
		give(window, 0, 5'000);
		CHECK(give(window, 100'000, 1'000) == 0);
		CHECK(covered(window, tick) == FrameRange{0, kRoom});
		CHECK(firstWrong(window, tick, {stretch(0, 5'000, false, true)}) == std::nullopt);
		CHECK(give(window, 100'000, 1'000) == 0);
		REQUIRE(follow(window, tickAt(50'000)) == Follow::GoesOn);
		CHECK_FALSE(window.silence(100'000));
		REQUIRE(follow(window, tickAt(90'000)) == Follow::GoesOn);
		CHECK(give(window, 100'000, 1'000) == 1'000);
		CHECK(firstWrong(window, tick, {stretch(100'000, 101'000, true, false)}) == std::nullopt);
	}
	SECTION("silence until the end of the clip")
	{
		give(window, 0, 5'000);
		CHECK_FALSE(window.finish());
		CHECK(covered(window, tick) == FrameRange{0, kRoom});
		int64_t frame = 0;
		while (!window.finish()) {
			frame += 48'000;
			REQUIRE(frame < kClipFrames);
			REQUIRE(follow(window, tickAt(frame)) == Follow::GoesOn);
		}
		CHECK(covered(window, tick).end == kClipFrames);
		CHECK(firstWrong(window, tick, {}) == std::nullopt);
	}
	SECTION("the frame that rounding leaves before the end of the clip")
	{
		REQUIRE(follow(window, tickAt(kClipFrames - 48'000)) == Follow::StartedOver);
		const int64_t first = window.next();
		REQUIRE(first + kRoom >= kClipFrames);
		AudioTick longer = tick;
		longer.clipEnd = kClipStart + timeOf(kRoom + 1);
		longer.shown = 2;
		REQUIRE(follow(window, longer) == Follow::StartedOver);
		CHECK(give(window, 0, kRoom) == static_cast<size_t>(kRoom));
		CHECK_FALSE(window.finish());
		CHECK(covered(window, longer).end == kRoom - kFade);
		longer.position = kClipStart + timeOf(20'000);
		REQUIRE(follow(window, longer) == Follow::GoesOn);
		CHECK(window.finish());
		CHECK(covered(window, longer).end == kRoom + 1);
	}
}

TEST_CASE("AudioWindow lets go of what is well behind the playhead and of nothing ahead of it")
{
	AudioWindow window;
	start(window, tickAt(0));
	give(window, 0, kRoom);
	const FrameRange all = covered(window, tickAt(0));

	for (const int64_t frame : {100, 5'000, 5'043, 5'044, 20'000}) {
		CAPTURE(frame);
		const AudioTick tick = tickAt(frame);
		REQUIRE(follow(window, tick) == Follow::GoesOn);
		const int64_t kept = std::max(frame - 240 - kRounding - kBehind, int64_t{0});
		CHECK(covered(window, tick) == FrameRange{kept, all.end});
		CHECK(window.next() == kRoom);
		CHECK(window.room() == kept);
		CHECK(plays(window, tick));
		CHECK(firstWrong(read(window, tick, {0, kept}), 0, {}) == std::nullopt);
	}

	// Back within what is kept, and forward again: nothing changes.
	const FrameRange before = covered(window, tickAt(20'000));
	for (const int64_t frame : {15'200, 18'000, 20'000}) {
		CAPTURE(frame);
		REQUIRE(follow(window, tickAt(frame)) == Follow::GoesOn);
		CHECK(covered(window, tickAt(frame)) == before);
		CHECK(plays(window, tickAt(frame)));
	}
}

TEST_CASE("AudioWindow starts over where the playhead is when it does not hold that")
{
	AudioWindow window;
	start(window, tickAt(100'000));
	const int64_t first = window.next();
	give(window, first, 20'000);
	AudioTick tick;
	int64_t frame = 0;

	SECTION("a frame before what is kept")
	{
		frame = 100'000 - kBehind - 1;
		tick = tickAt(frame);
	}
	SECTION("well after what is written")
	{
		frame = first + 20'000 + 240 + kRounding + kBehind + 1;
		tick = tickAt(frame);
	}
	SECTION("in another clip")
	{
		frame = 100'000;
		tick = tickAt(frame);
		tick.shown = 2;
	}
	SECTION("in the same clip played the other way")
	{
		frame = 100'000;
		tick = tickAt(frame);
		tick.reversed = true;
	}
	CHECK_FALSE(plays(window, tick));
	CHECK_FALSE(window.reversed());
	REQUIRE(follow(window, tick) == Follow::StartedOver);
	const int64_t begin = frame - 240 - kRounding - kBehind;
	CHECK(window.reversed() == tick.reversed);
	CHECK(window.next() == begin);
	CHECK(window.room() == kRoom);
	CHECK(covered(window, tick) == FrameRange{begin, begin});
	CHECK_FALSE(plays(window, tick));

	// Without a fade, and with nothing of what it held.
	give(window, begin, 20'000, 200'000);
	CHECK(plays(window, tick));
	CHECK(firstWrong(window, tick, {{begin, begin + 20'000, false, false, 200'000}}) == std::nullopt);
	CHECK(window.follow(tick.shown) == Follow::GoesOn);
}

TEST_CASE("AudioWindow can be filled and read from any frame without ticks to follow")
{
	AudioWindow window;
	REQUIRE(window.prepare(kStereo, 200ms));
	CHECK(window.fadeFrames() == kFade);
	for (const int64_t first : {int64_t{0}, int64_t{300'000}, int64_t{7'000}}) {
		CAPTURE(first);
		window.startOver(3, false, first, first + 9'000);
		CHECK(window.next() == first);
		give(window, first, 9'000);
		CHECK(window.finish());
		AudioTick tick;
		tick.shown = 3;
		CHECK(covered(window, tick) == FrameRange{first, first + 9'000});
		CHECK(firstWrong(window, tick, {stretch(first, first + 9'000, false, false)}) == std::nullopt);
	}
}

TEST_CASE("AudioWindow forgets what was read when it starts over")
{
	AudioWindow window;
	start(window, tickAt(0));
	give(window, 0, 30'000);
	read(window, tickAt(0), {0, 29'000});
	AudioTick tick = tickAt(0);
	tick.shown = 2;
	REQUIRE(follow(window, tick) == Follow::StartedOver);
	give(window, 0, 10'000);
	give(window, 5'000, 5'000, 50'000);
	CHECK(firstWrong(window, tick, {stretch(0, 5'000, false, true), {5'000, 10'000, true, false, 50'000}}) ==
	      std::nullopt);
}

TEST_CASE("AudioWindow goes on when the playhead is just past what is written")
{
	AudioWindow window;
	start(window, tickAt(0));
	give(window, 0, 10'000);

	// What is held is within what is kept behind, and also when it is not covered yet.
	for (const int64_t frame : {int64_t{10'000}, int64_t{14'700}, 10'000 + 240 + kRounding + kBehind}) {
		CAPTURE(frame);
		const AudioTick tick = tickAt(frame);
		REQUIRE(follow(window, tick) == Follow::GoesOn);
		CHECK(window.next() == 10'000);
		const FrameRange range = covered(window, tick);
		CHECK(range.begin == std::min(frame - 240 - kRounding - kBehind, 10'000 - kFade));
		CHECK(range.end == 10'000 - kFade);
	}
	const AudioTick tick = tickAt(15'000);
	CHECK(give(window, 10'000, 20'000) == 20'000);
	CHECK(firstWrong(window, tick, {stretch(0, 30'000, false, false)}) == std::nullopt);
	CHECK(plays(window, tick));
}

TEST_CASE("AudioWindow has nothing to fill until a tick shows the clip that is given")
{
	AudioWindow window;
	CHECK(window.follow(1) == Follow::Elsewhere);
	CHECK(follow(window, tickAt(0)) == Follow::Elsewhere);
	REQUIRE(window.prepare(kStereo, 1s));
	CHECK(window.follow(2) == Follow::Elsewhere);

	// Audio of no clip goes nowhere, and does not hold the filler up.
	CHECK(give(window, 0, 5'000) == 5'000);
	CHECK(window.silence(5'000));
	CHECK(window.finish());
	CHECK(window.next() == 0);
	CHECK(window.follow(1) == Follow::StartedOver);
	CHECK(give(window, 0, 5'000) == 5'000);

	// The playhead of another clip moves nothing.
	AudioTick other = tickAt(200'000);
	other.shown = 2;
	{
		const AudioWindow::Reading reading(window, other);
	}
	CHECK(window.follow(1) == Follow::Elsewhere);
	CHECK(window.next() == 5'000);
	CHECK(covered(window, tickAt(0)) == FrameRange{0, 5'000 - kFade});
}

TEST_CASE("AudioWindow tells the last tick that looked at it")
{
	AudioWindow window;
	CHECK_FALSE(window.lastTick());
	AudioTick tick = tickAt(48'000);
	tick.shown = 7;
	{
		const AudioWindow::Reading reading(window, tick);
	}
	REQUIRE(window.lastTick());
	CHECK(window.lastTick()->shown == 7);
	CHECK(window.lastTick()->position == tick.position);

	tick.position += 20ms;
	{
		const AudioWindow::Reading reading(window, tick);
	}
	REQUIRE(window.prepare(kStereo, 1s));
	CHECK(window.lastTick()->position == tick.position);
}

TEST_CASE("AudioWindow reads silence outside what it covers")
{
	AudioWindow window;
	const AudioTick tick = tickAt(48'000);
	start(window, tick);
	const int64_t first = window.next();
	give(window, first, 10'000);
	const FrameRange range = covered(window, tick);
	const std::vector<Stretch> held{stretch(range.begin, range.end, false, false)};

	CHECK(firstWrong(read(window, tick, {first - 1'000, first + 1'000}), first - 1'000, held) == std::nullopt);
	CHECK(firstWrong(read(window, tick, {range.end - 1'000, range.end + 1'000}), range.end - 1'000, held) ==
	      std::nullopt);
	CHECK(firstWrong(read(window, tick, {first - 1'000, range.end + 1'000}), first - 1'000, held) == std::nullopt);
	CHECK(firstWrong(read(window, tick, {first - 1'000, first}), first - 1'000, {}) == std::nullopt);
	CHECK(firstWrong(read(window, tick, {range.end, range.end + 1'000}), range.end, {}) == std::nullopt);
	CHECK(firstWrong(read(window, tick, {kMinFrame, kMinFrame + 1'000}), 0, {}) == std::nullopt);
	CHECK(firstWrong(read(window, tick, {kMaxFrame - 1'000, kMaxFrame}), 0, {}) == std::nullopt);
	CHECK(read(window, tick, {first, first}).empty());

	// Nor does it give one clip the audio of another.
	AudioTick other = tick;
	other.shown = 2;
	CHECK(firstWrong(read(window, other, {first, first + 1'000}), first, {}) == std::nullopt);
	other = tick;
	other.reversed = true;
	CHECK(firstWrong(read(window, other, {first, first + 1'000}), first, {}) == std::nullopt);
	CHECK(covered(window, other) == FrameRange{});
}

TEST_CASE("AudioWindow does not count what it did not cover as read")
{
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	start(window, tick);
	give(window, 0, 10'000);
	read(window, tick, {20'000, 21'000});
	give(window, 5'000, 5'000, 50'000);
	CHECK(firstWrong(window, tick, {stretch(0, 5'000, false, true), {5'000, 10'000, true, false, 50'000}}) ==
	      std::nullopt);
}

TEST_CASE("AudioWindow counts what it covered of a read past it")
{
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	start(window, tick);
	give(window, 0, 2'000);
	REQUIRE(covered(window, tick).end == 2'000 - kFade);
	read(window, tick, {0, 1'700});
	give(window, 2'000, 3'000);
	// The fade out starts where the audio read ends, not where the read does.
	give(window, 1'800, 3'000, 50'000);
	CHECK(firstWrong(window, tick, {stretch(0, 2'000, false, true), {2'000, 4'800, true, false, 50'200}}) ==
	      std::nullopt);
}

namespace {

// The gain of some reads that follow each other, which is the same for every channel.
std::vector<float> gainsOf(AudioWindow &window, const AudioTick &tick, int64_t first, const std::vector<int64_t> &reads)
{
	std::vector<float> gains;
	bool same = true;
	for (const int64_t frames : reads) {
		const std::vector<Sample> samples = read(window, tick, {first, first + frames});
		for (size_t frame = 0; frame < samples.size(); ++frame) {
			gains.push_back(samples[frame].gain);
			same = same && (samples[frame].gain == 0.0f ||
					samples[frame].number == first + static_cast<int64_t>(frame));
		}
		first += frames;
	}
	CHECK(same);
	return gains;
}

double largestStep(const std::vector<float> &gains, float before)
{
	double largest = 0.0;
	for (const float gain : gains) {
		largest = std::max(largest, std::abs(static_cast<double>(gain) - before));
		before = gain;
	}
	return largest;
}

} // namespace

TEST_CASE("AudioWindow ramps a change of level without a step, however it is read")
{
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	start(window, tick);
	give(window, 0, 40'000);
	const std::vector<int64_t> reads = GENERATE(std::vector<int64_t>{1'000}, std::vector<int64_t>{480, 520},
						    std::vector<int64_t>{1, 7, 200, 271, 1, 1, 519},
						    std::vector<int64_t>{100, 100, 800});

	AudioWindow::Reading(window, tick).startGain(0.5f);
	std::vector<float> gains = gainsOf(window, tick, 0, reads);
	CHECK(std::ranges::all_of(gains, [](float gain) { return gain == 0.5f; }));

	AudioWindow::Reading(window, tick).setGain(2.0f);
	gains = gainsOf(window, tick, 1'000, reads);
	bool right = true;
	for (size_t frame = 0; frame < gains.size(); ++frame) {
		const double ramped = std::min(static_cast<double>(frame + 1) / kFade, 1.0);
		right = right && std::abs(gains[frame] - (0.5 + 1.5 * ramped)) < 1e-6;
	}
	CHECK(right);
	CHECK(gains.back() == 2.0f);

	// The same level again is no change, also halfway through a ramp.
	AudioWindow::Reading(window, tick).setGain(0.0f);
	gains = gainsOf(window, tick, 2'000, {100});
	AudioWindow::Reading(window, tick).setGain(0.0f);
	const std::vector<float> rest = gainsOf(window, tick, 2'100, {380, 100});
	gains.insert(gains.end(), rest.begin(), rest.end());
	CHECK(largestStep(gains, 2.0f) < 2.0 / kFade + 1e-6);
	CHECK(gains[479] == 0.0f);
	CHECK(gains[478] > 0.0f);
}

TEST_CASE("AudioWindow goes from where a ramp is when the level changes again")
{
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	start(window, tick);
	give(window, 0, 40'000);

	std::vector<float> gains;
	int64_t first = 0;
	for (const float gain : {0.0f, 1.0f, 0.25f, 0.75f, 0.0f, 1.0f}) {
		AudioWindow::Reading(window, tick).setGain(gain);
		const std::vector<float> part = gainsOf(window, tick, first, {150, 27});
		gains.insert(gains.end(), part.begin(), part.end());
		first += 177;
	}
	CHECK(largestStep(gains, 1.0f) < 1.0 / kFade + 1e-6);
	CHECK(gains[176] < 0.64f);
	CHECK(gains[353] > gains[176]);

	// What starts to play has its own level at once.
	AudioWindow::Reading(window, tick).startGain(0.125f);
	gains = gainsOf(window, tick, first, {500});
	CHECK(std::ranges::all_of(gains, [](float gain) { return gain == 0.125f; }));
}

TEST_CASE("AudioWindow is silent with a level that is none")
{
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	start(window, tick);
	give(window, 0, 40'000);
	const float gain =
		GENERATE(-1.0f, -0.0f, std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity());

	AudioWindow::Reading(window, tick).startGain(gain);
	std::vector<float> gains = gainsOf(window, tick, 0, {100});
	CHECK(std::ranges::all_of(gains, [](float sample) { return sample == 0.0f; }));
	AudioWindow::Reading(window, tick).startGain(1.0f);
	AudioWindow::Reading(window, tick).setGain(gain);
	gains = gainsOf(window, tick, 100, {1'000});
	CHECK(largestStep(gains, 1.0f) < 1.0 / kFade + 1e-6);
	CHECK(gains.back() == 0.0f);
}

TEST_CASE("AudioWindow takes a level before it has any memory")
{
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	AudioWindow::Reading(window, tick).startGain(0.5f);
	AudioWindow::Reading(window, tick).setGain(1.0f);
	start(window, tick);
	give(window, 0, 2'000);
	SECTION("and plays at it")
	{
		CHECK(gainsOf(window, tick, 0, {1'000}).back() == 1.0f);
	}
	SECTION("and ramps to the next")
	{
		AudioWindow::Reading(window, tick).setGain(0.25f);
		const std::vector<float> gains = gainsOf(window, tick, 0, {1'000});
		CHECK(std::ranges::all_of(gains, [](float gain) { return gain >= 0.25f && gain <= 1.0f; }));
		CHECK(gains.back() == 0.25f);
	}
}

TEST_CASE("AudioWindow has memory only for what a timeline plays")
{
	const uint32_t sampleRate =
		GENERATE(0u, 8'000u, 48'000u, 192'000u, 192'001u, std::numeric_limits<uint32_t>::max());
	for (uint32_t channels = 0; channels <= kMaxPcmChannels + 2; ++channels) {
		for (uint32_t layout = 0; layout <= kMaxPcmChannels + 2; ++layout) {
			CAPTURE(sampleRate, channels, layout);
			const PcmFormat format{sampleRate, channels, layout};
			CountingPcm pcm(format);
			ChunkCounter sink;
			AudioTimeline timeline;
			AudioTick tick = tickAt(24'000);
			tick.pcm = &pcm;
			timeline.tick(tick, sink);

			AudioWindow window;
			REQUIRE(window.prepare(kStereo, 100ms));
			REQUIRE(follow(window, tick) == Follow::StartedOver);
			REQUIRE(window.prepare(format, 100ms) == (sink.chunks > 0));
			CHECK((window.bytes() > 0) == (sink.chunks > 0));
			CHECK((window.follow(1) != Follow::Elsewhere) == (sink.chunks > 0));
		}
	}
}

TEST_CASE("AudioWindow plays every channel at any rate")
{
	const PcmFormat format =
		GENERATE(PcmFormat{1, 1, 1}, PcmFormat{100, 3, 3}, PcmFormat{8'000, 8, 8}, PcmFormat{192'000, 8, 8});
	CAPTURE(format.sampleRate);
	AudioWindow window;
	AudioTick tick = tickAt(0);
	tick.interval = 750ms;
	tick.clipEnd = kClipStart + 100s;
	REQUIRE(window.prepare(format, 10s));
	REQUIRE(follow(window, tick) == Follow::StartedOver);
	CHECK(AudioWindow::Reading(window, tick).format() == format);

	const auto frames = static_cast<size_t>(window.room());
	std::vector<std::vector<float>> planes(format.channels);
	std::vector<const float *> given;
	for (size_t channel = 0; channel < planes.size(); ++channel) {
		planes[channel].assign(frames, static_cast<float>(channel + 1) / 8);
		given.push_back(planes[channel].data());
	}
	REQUIRE(window.write(0, frames, given.data()) == frames);
	CHECK(plays(window, tick));
	std::vector<std::vector<float>> out(format.channels, std::vector<float>(frames - 1));
	std::vector<float *> taken;
	for (std::vector<float> &plane : out) {
		taken.push_back(plane.data());
	}
	const int64_t end = covered(window, tick).end;
	AudioWindow::Reading(window, tick).read(0, static_cast<size_t>(end), taken.data());
	for (size_t channel = 0; channel < out.size(); ++channel) {
		CHECK(std::ranges::all_of(out[channel].begin(), out[channel].begin() + end, [channel](float sample) {
			return sample == static_cast<float>(channel + 1) / 8;
		}));
	}
}

TEST_CASE("AudioWindow limits what a damaged packet decodes to")
{
	constexpr float kMost = std::numeric_limits<float>::max();
	const std::array<float, 8> decoded{3.9e8f, -3.9e8f, kMost, -kMost, 4.0f, -4.0f, 1.5f, -1.5f};
	const std::array<float, 8> kept{4.0f, -4.0f, 4.0f, -4.0f, 4.0f, -4.0f, 1.5f, -1.5f};
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	start(window, tick);
	const auto frames = static_cast<size_t>(window.room());
	std::array<std::vector<float>, 2> given{std::vector<float>(frames), std::vector<float>(frames)};
	for (size_t frame = 0; frame < frames; ++frame) {
		given[0][frame] = decoded[frame % decoded.size()];
		given[1][frame] = -given[0][frame];
	}
	const std::array<const float *, 2> planes{given[0].data(), given[1].data()};
	REQUIRE(window.write(0, frames, planes.data()) == frames);

	AudioWindow::Reading reading(window, tick);
	REQUIRE(reading.pcm());
	std::array<std::vector<float>, 2> out{std::vector<float>(960), std::vector<float>(960)};
	const std::array<float *, 2> taken{out[0].data(), out[1].data()};
	reading.read(0, 960, taken.data());
	size_t wrong = 0;
	for (size_t frame = 0; frame < 960; ++frame) {
		const float sample = kept[frame % kept.size()];
		if (out[0][frame] != sample || out[1][frame] != -sample) {
			++wrong;
		}
	}
	CHECK(wrong == 0);

	// Before the level, which can bring down what is a little too loud.
	reading.startGain(0.25f);
	reading.read(0, 960, taken.data());
	CHECK(out[0][0] == 1.0f);
	CHECK(out[0][6] == 0.375f);
}

TEST_CASE("AudioWindow keeps its memory and what it holds for the same format and length")
{
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	CHECK(window.bytes() == 0);
	CHECK(window.room() == 0);
	start(window, tick);
	const size_t bytes = window.bytes();
	CHECK(bytes == static_cast<size_t>(kRoom * 2 + kFade) * sizeof(float));
	give(window, 0, 10'000);

	SECTION("the same")
	{
		const tapeloop::test::AllocationCounter counter;
		REQUIRE(window.prepare(kStereo, 1s));
		if (tapeloop::test::kExactAllocationCounts) {
			CHECK(counter.count() == 0);
		}
		CHECK(covered(window, tick) == FrameRange{0, 10'000 - kFade});
	}
	SECTION("another length")
	{
		REQUIRE(window.prepare(kStereo, 2s));
		CHECK(window.bytes() == bytes + size_t{48'000} * 2 * sizeof(float));
		CHECK(covered(window, tick) == FrameRange{});
		CHECK_FALSE(plays(window, tick));
		REQUIRE(window.follow(1) == Follow::StartedOver);
		CHECK(window.room() == kRoom + 48'000);
	}
	SECTION("another length, from the middle of a clip")
	{
		REQUIRE(follow(window, tickAt(100'000)) == Follow::StartedOver);
		REQUIRE(window.prepare(kStereo, 2s));
		CHECK(window.finish());
		CHECK(window.next() == 0);
		CHECK(window.room() == kRoom + 48'000);
	}
	SECTION("other channels at the same rate")
	{
		REQUIRE(window.prepare({48'000, 1, 1}, 1s));
		CHECK(window.bytes() == static_cast<size_t>(kRoom + kFade) * sizeof(float));
		CHECK(covered(window, tick) == FrameRange{});
	}
	SECTION("another format")
	{
		REQUIRE(window.prepare({44'100, 1, 1}, 1s));
		CHECK(window.bytes() == size_t{4'410 + 44'100 + 441 + 441} * sizeof(float));
		CHECK_FALSE(plays(window, tick));
		CHECK(window.next() == 0);
		CHECK(give(window, 0, 5'000) == 5'000);
		CHECK_FALSE(plays(window, tick));
	}
	SECTION("a length out of range")
	{
		REQUIRE(window.prepare(kStereo, Nanoseconds::max()));
		CHECK(window.room() == kBehind + 480'000 + kFade);
		REQUIRE(window.prepare(kStereo, GENERATE(Nanoseconds::min(), Nanoseconds{-1}, Nanoseconds{0})));
		CHECK(window.room() == kBehind + kFade);
	}
}

TEST_CASE("AudioWindow stays as it was when there is no memory for another")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail here");
	}
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	start(window, tick);
	give(window, 0, 10'000);
	const size_t bytes = window.bytes();
	for (const size_t skip : {size_t{0}, size_t{1}}) {
		const tapeloop::test::AllocationFailure failure(skip);
		CHECK_THROWS_AS(window.prepare({44'100, 1, 1}, 1s), std::bad_alloc);
		CHECK(failure.triggered());
	}
	CHECK(window.bytes() == bytes);
	CHECK(plays(window, tick));
	CHECK(firstWrong(window, tick, {stretch(0, 10'000, false, false)}) == std::nullopt);
}

TEST_CASE("AudioWindow frees its memory when it changes")
{
	if (!tapeloop::test::kAllocationHooks) {
		SKIP("operator new cannot be replaced under this sanitizer");
	}
	AudioWindow window;
	const tapeloop::test::LiveBytes live;
	REQUIRE(window.prepare({192'000, 8, 8}, 1s));
	const int64_t large = live.bytes();
	CHECK(large >= static_cast<int64_t>(window.bytes()));
	REQUIRE(window.prepare({8'000, 1, 1}, 1s));
	CHECK(live.bytes() < large / 10);
	CHECK_FALSE(window.prepare({}, 1s));
	CHECK(window.bytes() == 0);
	CHECK(live.bytes() < 1'000);
}

TEST_CASE("AudioWindow copes with places no audio has")
{
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	start(window, tick);
	give(window, 0, 10'000);

	SECTION("far after")
	{
		CHECK(give(window, kMaxFrame, 100, 0) == 0);
		CHECK_FALSE(window.silence(kMaxFrame));
		CHECK(covered(window, tick) == FrameRange{0, kRoom});
	}
	SECTION("silent until far after")
	{
		CHECK_FALSE(window.silence(kMaxFrame));
		CHECK(covered(window, tick) == FrameRange{0, kRoom});
	}
	SECTION("far before")
	{
		CHECK(give(window, kMinFrame, 100, 0) == 100);
		CHECK(window.silence(kMinFrame));
		CHECK(covered(window, tick) == FrameRange{0, 10'000 - kFade});
	}
	SECTION("in no frames")
	{
		CHECK(window.write(20'000, 0, nullptr) == 0);
		CHECK(covered(window, tick) == FrameRange{0, 10'000 - kFade});
	}
	SECTION("at the end of the clock")
	{
		AudioTick last = tick;
		last.shown = 2;
		last.clipStart = Nanoseconds::min();
		last.clipEnd = Nanoseconds::max();
		last.position = GENERATE(Nanoseconds::min(), Nanoseconds{0}, Nanoseconds::max());
		REQUIRE(follow(window, last) == Follow::StartedOver);
		const int64_t first = window.next();
		CHECK(give(window, first, 20'000, 0) == 20'000);
		CHECK(covered(window, last) == FrameRange{first, first + 20'000 - kFade});
		CHECK(plays(window, last));
		CHECK(firstWrong(window, last, {{first, first + 20'000, false, false, 0}}) == std::nullopt);
		CHECK(give(window, first + 30'000, 10'000) == 10'000);
		CHECK(window.follow(2) == Follow::GoesOn);
	}
}

namespace {

// Packets of one run, numbered by their frames.
struct Packet {
	int64_t first = 0;
	std::array<std::vector<float>, 2> planes;

	int64_t last() const { return first + static_cast<int64_t>(planes[0].size()); }
};

// The audio of a clip as a filler gets it: some runs, a hole, an overlap and damage.
class RecordedClip {
public:
	RecordedClip()
	{
		// Whole packets, so the first one starts before the clip and the last ends after it.
		addRun(-300, 100'000);
		addRun(103'000, 200'000);
		addRun(199'400, 300'000);
		addRun(310'000, kClipFrames + 700);
		addSamples({stretch(0, 100'000, false, true), stretch(103'000, 199'400, true, true),
			    stretch(199'400, 300'000, true, true), stretch(310'000, kClipFrames, true, false)});
	}

	// Fills the window as a player's decoding thread would, one bounded piece of work each time.
	// False when it had nothing to do.
	bool fill(AudioWindow &window, uint64_t shown)
	{
		const Follow followed = window.follow(shown);
		if (followed == Follow::Elsewhere) {
			return false;
		}
		if (followed == Follow::StartedOver) {
			finished_ = false;
			next_ = 0;
			while (next_ < packets_.size() && packets_[next_].last() <= window.next()) {
				++next_;
			}
			given_ = 0;
		}
		if (finished_) {
			return false;
		}
		for (int packets = 0; packets < 10; ++packets) {
			if (next_ == packets_.size()) {
				finished_ = window.finish();
				return finished_;
			}
			const Packet &packet = packets_[next_];
			if (packet.first == 310'000 && !window.silence(packet.first)) {
				return packets > 0;
			}
			const std::array<const float *, 2> planes{packet.planes[0].data() + given_,
								  packet.planes[1].data() + given_};
			given_ += window.write(packet.first + static_cast<int64_t>(given_),
					       packet.planes[0].size() - given_, planes.data());
			if (given_ < packet.planes[0].size()) {
				return packets > 0;
			}
			given_ = 0;
			++next_;
		}
		return true;
	}

	// What a window has to give for a frame.
	const Sample &sample(int64_t frame) const { return samples_[static_cast<size_t>(frame)]; }

private:
	void addRun(int64_t first, int64_t last)
	{
		for (int64_t begin = first; begin < last; begin += 1024) {
			Packet packet;
			packet.first = begin;
			const int64_t end = std::min(begin + 1024, last);
			for (int64_t frame = begin; frame < end; ++frame) {
				packet.planes[0].push_back(1.0f);
				packet.planes[1].push_back(kStep * static_cast<float>(frame + 1));
			}
			packets_.push_back(std::move(packet));
		}
	}
	void addSamples(const std::vector<Stretch> &stretches)
	{
		samples_.resize(static_cast<size_t>(kClipFrames));
		for (const Stretch &stretch : stretches) {
			for (int64_t frame = stretch.first; frame < stretch.last; ++frame) {
				samples_[static_cast<size_t>(frame)] = {static_cast<float>(stretch.gainAt(frame)),
									frame};
			}
		}
	}

	std::vector<Packet> packets_;
	std::vector<Sample> samples_;
	size_t next_ = 0;
	size_t given_ = 0;
	bool finished_ = false;
};

// The whole clip at once.
class WholePcm final : public PcmProvider {
public:
	explicit WholePcm(const RecordedClip &clip) : clip_(clip) {}

	PcmFormat format() const noexcept override { return kStereo; }
	void read(int64_t first, size_t frames, float *const *planes) noexcept override
	{
		for (size_t i = 0; i < frames; ++i) {
			const Sample &sample = clip_.sample(first + static_cast<int64_t>(i));
			planes[0][i] = sample.gain;
			planes[1][i] = sample.gain * kStep * static_cast<float>(sample.number + 1);
		}
	}

private:
	const RecordedClip &clip_;
};

struct Pushed {
	Nanoseconds time{0};
	uint32_t sampleRate = 0;
	Sample sample;
};

class Recorder final : public AudioSink {
public:
	void push(const AudioChunk &chunk) noexcept override
	{
		for (uint32_t frame = 0; frame < chunk.frames; ++frame) {
			Pushed pushed{chunk.time + timeOf(frame, chunk.sampleRate), chunk.sampleRate, {}};
			pushed.sample.gain = chunk.planes[0][frame];
			if (pushed.sample.gain != 0.0f) {
				pushed.sample.number =
					std::llround(chunk.planes[1][frame] / (kStep * pushed.sample.gain)) - 1;
			}
			samples.push_back(pushed);
		}
	}

	std::vector<Pushed> samples;
};

// A player with a window and, for the same ticks, one that has the whole clip.
class Players {
public:
	Players() { REQUIRE(window_.prepare(kStereo, 1s)); }

	// Plays for some ticks, with some work of the filler after each.
	void play(int ticks, int work = 1)
	{
		for (int i = 0; i < ticks; ++i) {
			{
				AudioWindow::Reading reading(window_, tick);
				tick.pcm = reading.pcm();
				missing += tick.pcm ? 0 : 1;
				timeline_.tick(tick, played);
				WholePcm whole(clip_);
				tick.pcm = tick.pcm ? &whole : nullptr;
				modelTimeline_.tick(tick, expected);
			}
			for (int piece = 0; piece < work; ++piece) {
				clip_.fill(window_, tick.shown);
			}
			tick.videoTime += tick.interval;
			if (tick.playing) {
				tick.position += Nanoseconds{tick.interval.count() * tick.rate / 1000};
			}
		}
	}

	AudioTick tick = tickAt(0);
	// The ticks in which the window did not have it all.
	int missing = 0;
	Recorder played;
	Recorder expected;

private:
	RecordedClip clip_;
	AudioWindow window_;
	AudioTimeline timeline_;
	AudioTimeline modelTimeline_;
};

// How many samples differ from those of the clip.
int64_t differences(const Recorder &played, const Recorder &expected)
{
	if (played.samples.size() != expected.samples.size()) {
		return kMaxFrame;
	}
	int64_t different = 0;
	for (size_t i = 0; i < played.samples.size(); ++i) {
		const Pushed &a = played.samples[i];
		const Pushed &b = expected.samples[i];
		// So close to silence the number is lost to rounding.
		const bool sameNumber = a.sample.number == b.sample.number || b.sample.gain < 1e-4f;
		if (a.time != b.time || a.sampleRate != b.sampleRate || !sameNumber ||
		    std::abs(a.sample.gain - b.sample.gain) > 1e-6f) {
			++different;
		}
	}
	return different;
}

// How many samples are not followed by the next one of the clip nor by one of about the same
// gain, silence included.
int64_t clicks(const Recorder &played)
{
	// Three fades can fall together: those of a hole and that of the timeline.
	const double steepest = 2.0 * std::numbers::pi / (2.0 * kFade);
	int64_t clicks = 0;
	Sample last;
	for (const Pushed &pushed : played.samples) {
		const bool jumps = pushed.sample.number != last.number + 1 &&
				   std::min(pushed.sample.gain, last.gain) > static_cast<float>(steepest);
		if (jumps || std::abs(static_cast<double>(pushed.sample.gain) - last.gain) > steepest) {
			++clicks;
		}
		last = pushed.sample;
	}
	return clicks;
}

bool played(const Recorder &recorder, int64_t number)
{
	return std::ranges::any_of(recorder.samples, [number](const Pushed &pushed) {
		return pushed.sample.number == number && pushed.sample.gain > 0.99f;
	});
}

} // namespace

TEST_CASE("AudioWindow gives a timeline a clip from start to end without a click")
{
	Players players;
	players.play(520);
	// Only the first tick, before anything was filled.
	CHECK(players.missing == 1);
	CHECK(differences(players.played, players.expected) == 0);
	CHECK(clicks(players.played) == 0);
	for (const int64_t frame : {5'000, 99'000, 104'000, 198'000, 200'000, 299'000, 311'000, 479'000}) {
		CAPTURE(frame);
		CHECK(played(players.played, frame));
	}
}

TEST_CASE("AudioWindow gives a timeline what it has while the playhead pauses, jumps and slows down")
{
	Players players;
	AudioTick &tick = players.tick;
	tick.interval = Nanoseconds{16'666'667};
	tick.slowMotion = true;

	players.play(60);
	tick.playing = false;
	players.play(10);
	CHECK(players.missing == 1);
	tick.playing = true;
	// Through the hole at 2.08 s.
	players.play(90);
	CHECK(players.missing == 1);
	CHECK(played(players.played, 104'000));

	// A step back stays within the window and a seek does not. Its audio is there a tick later.
	tick.position -= 50ms;
	players.play(20);
	CHECK(players.missing == 1);
	tick.position = kClipStart + timeOf(197'000);
	players.play(20, 2);
	CHECK(players.missing == 2);
	CHECK(played(players.played, 205'000));

	// Slowed down into the damage, and back at the normal rate after it.
	tick.position = kClipStart + timeOf(298'000);
	tick.rate = 500;
	players.play(20);
	CHECK(players.missing == 3);
	tick.rate = 1000;
	players.play(30);
	CHECK(played(players.played, 312'000));

	// Without any work the audio runs out, and it comes back once there is some again.
	players.play(70, 0);
	CHECK(players.missing > 4);
	const int missing = players.missing;
	players.play(20);
	CHECK(players.missing == missing + 1);

	// Another clip, at the same place, and then its end, which the window has already.
	tick.shown = 2;
	players.play(20);
	CHECK(players.missing == missing + 2);
	tick.position = kClipStart + timeOf(kClipFrames - 20'000);
	players.play(60);
	CHECK(players.missing == missing + 2);
	CHECK(played(players.played, kClipFrames - 1'000));

	CHECK(differences(players.played, players.expected) == 0);
	CHECK(clicks(players.played) == 0);
}

TEST_CASE("AudioWindow changes nothing that a tick covers while it reads")
{
	AudioWindow window;
	const AudioTick tick = tickAt(0);
	start(window, tick);
	give(window, 0, 10'000);

	std::atomic<bool> done{false};
	std::thread filler([&] {
		const std::vector<float> samples(1'000, 1.0f);
		const std::array<const float *, 2> planes{samples.data(), samples.data()};
		while (!done) {
			window.write(window.next() - 1'000, samples.size(), planes.data());
			std::this_thread::yield();
		}
	});

	int changed = 0;
	for (int i = 0; i < 2'000; ++i) {
		{
			AudioWindow::Reading reading(window, tick);
			const int64_t end = reading.covered().end;
			const std::vector<Sample> before = readFrom(reading, end - 1'000, 1'000);
			const std::vector<Sample> after = readFrom(reading, end - 1'000, 1'000);
			changed += std::ranges::equal(before, after, {}, &Sample::gain, &Sample::gain) ? 0 : 1;
			// The filler may only replace what comes after the last read.
			readFrom(reading, 0, 1);
		}
		std::this_thread::yield();
	}
	done = true;
	filler.join();
	CHECK(changed == 0);
}

TEST_CASE("AudioWindow keeps its audio whole while one thread fills it and another reads it")
{
	AudioWindow window;
	std::atomic<bool> done{false};
	std::atomic<int> wrong{0};

	std::thread filler([&] {
		RecordedClip clip;
		bool stereo = true;
		for (int work = 0; !done; ++work) {
			// The memory changes now and then too.
			if (work % 400 == 0) {
				stereo = !stereo;
				window.prepare(kStereo, stereo ? 1s : 500ms);
			}
			if (!clip.fill(window, 1)) {
				std::this_thread::yield();
			}
		}
	});

	const RecordedClip clip;
	AudioTick tick = tickAt(0);
	std::vector<float> gains(4'096);
	std::vector<float> numbers(4'096);
	const std::array<float *, 2> planes{gains.data(), numbers.data()};
	int64_t frame = 0;
	for (int complete = 0; complete < 3'000;) {
		tick.position = kClipStart + timeOf(frame);
		{
			AudioWindow::Reading reading(window, tick);
			if (reading.pcm()) {
				++complete;
				const FrameRange needed = framesNeeded(tick, 48'000);
				// Twice, as a timeline can read several times in a tick.
				const int64_t half = (needed.end - needed.begin) / 2;
				for (const FrameRange range : {FrameRange{needed.begin, needed.begin + half},
							       FrameRange{needed.begin + half, needed.end}}) {
					const auto frames = static_cast<size_t>(range.end - range.begin);
					reading.read(range.begin, frames, planes.data());
					for (size_t i = 0; i < frames; ++i) {
						// Where runs overlap, what was read decides which one it is.
						const int64_t at = range.begin + static_cast<int64_t>(i);
						if (at >= 199'400 - kFade && at < 200'000 + kFade) {
							continue;
						}
						const Sample &sample = clip.sample(at);
						const float number = kStep * static_cast<float>(sample.number + 1);
						if (std::abs(gains[i] - sample.gain) > 1e-6f ||
						    std::abs(numbers[i] - gains[i] * number) > kStep) {
							++wrong;
						}
					}
				}
				frame += 960;
			}
		}
		if (complete % 250 == 249) {
			frame = (frame + 170'000) % (kClipFrames - 10'000);
			++complete;
		}
		frame = frame >= kClipFrames ? 0 : frame;
		std::this_thread::yield();
	}
	done = true;
	filler.join();
	CHECK(wrong == 0);
}

TEST_CASE("AudioWindow does not allocate but for a new format")
{
	AudioWindow window;
	RecordedClip clip;
	REQUIRE(window.prepare(kStereo, 1s));
	AudioTick tick = tickAt(0);
	std::vector<float> samples(8'192);
	const std::array<float *, 2> planes{samples.data(), samples.data() + 4'096};
	int complete = 0;

	size_t allocations = 0;
	{
		const tapeloop::test::AllocationCounter counter;
		for (int64_t i = 0; i < 700; ++i) {
			tick.position = kClipStart + timeOf(i < 500 ? i * 960 : (i % 7) * 60'000);
			tick.shown = i < 600 ? 1 : 2;
			{
				AudioWindow::Reading reading(window, tick);
				reading.setGain(i % 20 < 10 ? 1.0f : 0.5f);
				if (reading.pcm()) {
					++complete;
				}
				const FrameRange needed = framesNeeded(tick, 48'000);
				reading.read(needed.begin, static_cast<size_t>(needed.end - needed.begin),
					     planes.data());
			}
			clip.fill(window, tick.shown);
		}
		allocations = counter.count();
	}
	CHECK(allocations == 0);
	CHECK(complete > 490);
}
