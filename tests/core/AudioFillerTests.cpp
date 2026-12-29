// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioFiller.hpp"
#include "core/AudioTimeline.hpp"
#include "core/AudioWindow.hpp"
#include "core/DecodePlanner.hpp"
#include "core/MediaTime.hpp"

#include "AllocationCounter.hpp"
#include "FakeClipAudio.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <optional>
#include <random>
#include <span>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using namespace tapeloop;
using namespace tapeloop::test;
using Again = AudioFill::Again;
using Problem = AudioFill::Problem;

namespace {

constexpr Nanoseconds kClipStart = 7h + 123'456'789ns;
constexpr int64_t kPiece = 9'600;
constexpr int64_t kFade = 480;
constexpr int64_t kSecond = 48'000;

// A paused player at the start of a clip, and what fills its window.
class Player {
public:
	explicit Player(int64_t clipFrames, AudioFillerConfig config = {.clock = FakeClock::read})
		: source(kClipStart),
		  filler(window, turned, source, decoder, 1, config)
	{
		FakeClock::now = 0ns;
		tick.interval = 20ms;
		tick.withAudio = true;
		tick.shown = 1;
		tick.clipStart = kClipStart;
		tick.clipEnd = kClipStart + quadTime(clipFrames);
		moveTo(0);
	}

	void moveTo(int64_t frame)
	{
		tick.position = kClipStart + quadTime(frame);
		look();
	}

	// To play backwards, or forwards again. The frames are always those of the clip.
	void turn()
	{
		reversed = !reversed;
		tick.rate = -tick.rate;
		look();
	}

	// The tick that the window and a timeline are given.
	AudioTick asked() const { return reversed ? mirrored(tick) : tick; }

	// A tick as it is. Whether it could play.
	bool look() { return AudioWindow::Reading(window, asked()).pcm() != nullptr; }

	FrameRange covered()
	{
		const FrameRange range = AudioWindow::Reading(window, asked()).covered();
		return inOrder(range);
	}

	// Works until it is told that there is nothing to do.
	AudioFill rest()
	{
		AudioFill fill{.again = Again::Now};
		for (int works = 0; works < 10'000 && fill.again == Again::Now; ++works) {
			fill = filler.work();
			if (fill.problem != Problem::None) {
				problems.push_back(fill.problem);
			}
		}
		if (fill.again == Again::Now) {
			FAIL("It never rests");
		}
		return fill;
	}

	std::vector<Sound> read(FrameRange range)
	{
		const auto frames = static_cast<size_t>(std::max(range.end - range.begin, int64_t{0}));
		std::array<std::vector<float>, 4> samples;
		std::array<float *, 4> planes{};
		for (size_t channel = 0; channel < planes.size(); ++channel) {
			samples[channel].resize(frames);
			planes[channel] = samples[channel].data();
		}
		const int64_t first = inOrder(range).begin;
		AudioWindow::Reading(window, asked()).read(first, frames, planes.data());
		std::vector<Sound> sounds;
		for (size_t i = 0; i < frames; ++i) {
			sounds.push_back(Sound::of(samples[0][i], samples[1][i], samples[2][i]));
		}
		if (reversed) {
			std::ranges::reverse(sounds);
		}
		return sounds;
	}

	// All that the window has as the clip is played from one end to the other.
	std::vector<Sound> readAll()
	{
		const int64_t frames = clipFrames();
		std::vector<Sound> sounds(static_cast<size_t>(frames));
		for (int64_t place = 0; place < frames + kSecond / 2; place += kSecond / 2) {
			moveTo(reversed ? frames - place : place);
			rest();
			const FrameRange range = covered();
			std::ranges::copy(read(range), sounds.begin() + range.begin);
		}
		return sounds;
	}

	// How many of the frames covered are not what the clip has there, with a fade at each side
	// of where a run starts or ends, give or take a frame.
	int64_t wrong()
	{
		const FrameRange range = covered();
		int64_t wrong = 0;
		const std::vector<Sound> sounds = read(range);
		for (int64_t frame = range.begin; frame < range.end; ++frame) {
			const Sound &sound = sounds[static_cast<size_t>(frame - range.begin)];
			const std::optional<int64_t> run = source.runAt(frame);
			const int64_t away = source.distanceToEdge(frame);
			bool right = false;
			if (!run) {
				right = sound.gain == 0.0f;
			} else if (away > kFade || frame < kFade) {
				right = sound.gain == 1.0f && sound.frame == frame && sound.run == *run;
			} else {
				right = std::abs(sound.gain - fadeGain(away)) < 0.004f &&
					(sound.gain < 0.001f || (sound.frame == frame && sound.run == *run));
			}
			wrong += right ? 0 : 1;
		}
		return wrong;
	}

	static float fadeGain(int64_t away)
	{
		const double place = (static_cast<double>(away) + 0.5) / static_cast<double>(kFade);
		return static_cast<float>(0.5 - 0.5 * std::cos(std::numbers::pi * place));
	}

	bool silent(FrameRange range)
	{
		return std::ranges::all_of(read(range), [](const Sound &sound) { return sound.gain == 0.0f; });
	}

	bool plays(FrameRange range)
	{
		return std::ranges::all_of(read(range), [](const Sound &sound) { return sound.gain == 1.0f; });
	}

	int64_t clipFrames()
	{
		const auto rate = static_cast<int32_t>(AudioWindow::Reading(window, asked()).format().sampleRate);
		return rescale((tick.clipEnd - tick.clipStart).count(), kNanosecondTimebase,
			       {1, rate != 0 ? rate : 48'000});
	}

	FakeClipAudio source;
	FakeAudioDecoder decoder;
	AudioWindow window;
	AudioWindow turned;
	AudioFiller filler;
	AudioTick tick;
	bool reversed = false;
	std::vector<Problem> problems;

private:
	// Frames of the clip as the window counts them, or the other way round.
	FrameRange inOrder(FrameRange range)
	{
		const int64_t frames = clipFrames();
		return reversed ? FrameRange{frames - range.end, frames - range.begin} : range;
	}
};

int64_t different(const std::vector<Sound> &some, const std::vector<Sound> &others)
{
	int64_t frames = 0;
	for (size_t i = 0; i < some.size(); ++i) {
		const Sound &a = some[i];
		const Sound &b = others[i];
		frames += a.gain != b.gain || a.frame != b.frame || a.run != b.run ? 1 : 0;
	}
	return frames;
}

} // namespace

TEST_CASE("AudioFiller fills a clip from its start to its end, ahead of the playhead")
{
	constexpr int64_t kFrames = 5 * kSecond + 345;
	Player player(kFrames);
	// The clip starts and ends within a packet.
	player.source.addRun(-300, kFrames + 700);

	CHECK_FALSE(player.look());
	for (int64_t place = 0; place < kFrames; place += 960) {
		player.moveTo(place);
		CHECK(player.rest().again == Again::AfterTick);
		REQUIRE(player.look());
		REQUIRE(player.wrong() == 0);
		REQUIRE(player.covered().end <= std::min(place + kSecond, kFrames));
		REQUIRE(player.covered().end >= std::min(place + kSecond - kPiece - kFade, kFrames));
	}
	CHECK(player.covered().end == kFrames);
	CHECK(player.problems.empty());

	// One read to find the format, and each piece once.
	CHECK(player.source.reads.size() == 27);
	CHECK(player.decoder.decodes == 26);
	Nanoseconds next = player.tick.clipStart;
	for (size_t i = 1; i < player.source.reads.size(); ++i) {
		const FakeClipAudio::Read &read = player.source.reads[i];
		CHECK(read.from == next);
		CHECK(read.to - read.from <= 200ms);
		next = read.to;
	}
	CHECK(next == player.tick.clipEnd);
}

TEST_CASE("AudioFiller fills a clip in reverse from its end to its start")
{
	constexpr int64_t kFrames = 5 * kSecond + 345;
	Player player(kFrames);
	player.source.addRun(-300, kFrames + 700);
	player.turn();

	CHECK_FALSE(player.look());
	for (int64_t place = kFrames; place > 0; place -= 960) {
		player.moveTo(place);
		CHECK(player.rest().again == Again::AfterTick);
		REQUIRE(player.look());
		REQUIRE(player.wrong() == 0);
		REQUIRE(player.covered().begin >= std::max(place - kSecond, int64_t{0}));
		REQUIRE(player.covered().begin <= std::max(place - kSecond + kPiece + kFade, int64_t{0}));
	}
	CHECK(player.covered().begin == 0);
	CHECK(player.problems.empty());

	// One read to find the format, and each piece once, with what a fade reaches at each side.
	CHECK(player.source.reads.size() == 27);
	CHECK(player.source.reads.front().from == player.tick.clipEnd - 200ms);
	CHECK(player.decoder.decodes == 26);
	Nanoseconds next = player.tick.clipEnd;
	for (size_t i = 1; i < player.source.reads.size(); ++i) {
		const FakeClipAudio::Read &read = player.source.reads[i];
		CHECK(read.to >= next);
		CHECK(read.to <= next + 21ms);
		CHECK(read.to - read.from <= 221ms);
		next = read.from;
	}
	CHECK(next == player.tick.clipStart);
}

TEST_CASE("AudioFiller gives a clip in reverse the frames that it has forwards")
{
	std::minstd_rand random(GENERATE(range(1u, 41u)));
	const auto below = [&random](int64_t end) {
		return static_cast<int64_t>(random()) % end;
	};
	constexpr int64_t kFrames = 4 * kSecond + 7;
	Player player(kFrames);
	for (int64_t first = below(3'000) - 1'500; first < kFrames;) {
		const int64_t last = first + 2'100 + below(kSecond);
		player.source.addRun(first, last, kQuad, 1 + below(4'000));
		// Soon after the last one, or before its end. Of two that meet within the rounding of
		// their starts, where one ends depends on the piece.
		first = last + (below(2) == 0 ? 3 + below(2'000) : -3 - below(997));
	}
	const std::vector<Sound> forwards = player.readAll();
	player.turn();
	const std::vector<Sound> backwards = player.readAll();
	CHECK(different(forwards, backwards) == 0);
	CHECK(std::ranges::count_if(forwards, [](const Sound &sound) { return sound.gain > 0.0f; }) > kFrames / 2);
}

TEST_CASE("AudioFiller gives a clip in reverse what it has forwards before another format")
{
	constexpr int64_t kFrames = 10 * kPiece;
	constexpr int64_t kEdge = 7 * kPiece;
	// From the edge of a piece on. In reverse the 483 frames after it are read with it.
	const int64_t offset = GENERATE(-1, 0, 1, 100, 481, 482, 483, 484, 5'000);
	CAPTURE(offset);
	Player player(kFrames);
	player.source.addRun(-300, kEdge + offset);
	player.source.addRun(kEdge + offset, kFrames + 700, {44'100, 2, 2});
	const std::vector<Sound> forwards = player.readAll();
	// The first one was to find the format.
	const size_t reads = player.source.reads.size() - 1;
	const int decodes = player.decoder.decodes;
	player.turn();
	const std::vector<Sound> backwards = player.readAll();
	CHECK(different(forwards, backwards) == 0);
	const auto heard = std::span(backwards).first(static_cast<size_t>(offset < 0 ? kEdge - kPiece : kEdge) - kFade);
	CHECK(std::ranges::all_of(heard, [](const Sound &sound) { return sound.gain == 1.0f; }));

	// Only the piece before the change is read twice.
	const bool twice = offset >= 0 && offset < 483;
	CHECK(player.source.reads.size() - 1 - reads == reads + (twice ? 1 : 0));
	CHECK(player.decoder.decodes - decodes == decodes);
}

TEST_CASE("AudioFiller gives a clip in reverse a run that starts where a piece reads from")
{
	constexpr int64_t kFrames = 2 * kSecond;
	Player player(kFrames);
	const int64_t offset = GENERATE(range(-3, 5));
	const int64_t first = kFrames - 2 * kPiece - kFade + offset;
	player.source.addRun(first, kFrames + 700);
	player.turn();
	player.moveTo(kFrames);
	player.rest();
	CAPTURE(first);
	CHECK(player.covered().begin < first);
	CHECK(player.wrong() == 0);
}

TEST_CASE("AudioFiller turns around where the playhead does")
{
	Player player(20 * kSecond);
	player.source.addRun(-300, 20 * kSecond + 700);
	player.moveTo(10 * kSecond);
	player.rest();
	for (int turns = 0; turns < 4; ++turns) {
		player.turn();
		// What the window has is for the other direction.
		CHECK_FALSE(player.look());
		CHECK(player.filler.work().again == Again::Now);
		// One piece is enough to play.
		CHECK(player.look());
		CHECK(player.rest().again == Again::AfterTick);
		CHECK(player.wrong() == 0);
		const FrameRange covered = player.covered();
		if (player.reversed) {
			CHECK(covered.begin <= 9 * kSecond + kPiece + kFade);
			CHECK(covered.end >= 10 * kSecond);
			CHECK(covered.end <= 10 * kSecond + kPiece);
		} else {
			CHECK(covered.begin <= 10 * kSecond);
			CHECK(covered.begin >= 10 * kSecond - kPiece);
			CHECK(covered.end >= 11 * kSecond - kPiece - kFade);
		}
	}
	CHECK(player.problems.empty());
}

TEST_CASE("AudioFiller looks for audio the way that the clip is played")
{
	Player player(60 * kSecond);
	const bool reversed = GENERATE(false, true);
	player.source.addRun(reversed ? 58 * kSecond : 0, reversed ? 60 * kSecond : 2 * kSecond);
	if (!reversed) {
		player.turn();
	}
	player.moveTo(30 * kSecond);
	for (int i = 0; i < 10; ++i) {
		CHECK(player.filler.work().again == Again::Now);
	}
	// Half of the clip is where the search went first, until the turn.
	CHECK(player.source.reads.size() == 10);
	player.turn();
	CHECK(player.filler.work().again == Again::Now);
	const FakeClipAudio::Read &read = player.source.reads.back();
	const Nanoseconds place = player.tick.position;
	CHECK((player.reversed ? read.to : read.from) == place);
}

TEST_CASE("AudioFiller takes memory to turn audio around only for a clip in reverse")
{
	Player player(20 * kSecond, {.ahead = 1s, .clock = FakeClock::read});
	player.source.addRun(0, 20 * kSecond);
	player.moveTo(10 * kSecond);
	player.rest();
	CHECK(player.turned.bytes() == 0);
	player.turn();
	player.rest();
	CHECK(player.look());
	const size_t bytes = player.turned.bytes();
	CHECK(bytes > 0);
	// Two fifths of a second of the four channels here.
	CHECK(bytes < 4 * sizeof(float) * kSecond * 2 / 5);
	player.turn();
	player.rest();
	player.turn();
	player.rest();
	CHECK(player.turned.bytes() == bytes);
}

TEST_CASE("AudioFiller fades between runs wherever a piece starts")
{
	// Where the second run starts from the start of a piece, and how far past that the first goes.
	// With a priming that is not whole packets it starts 96 frames inside one, and at 1110 that
	// packet has the very time of one of the first run.
	const int64_t offset = GENERATE(-1'500, -1'025, -1'024, -1'023, -481, -480, -479, -100, -3, -2, -1, 0, 1, 2, 3,
					100, 479, 480, 481, 1'023, 1'024, 1'110, 1'500);
	const int64_t left = GENERATE(-20'000, -2'000, -900, -481, -2, -1, 0, 1, 2, 500, 1'024, 20'000);
	const int64_t priming = GENERATE(96, 1'024, 2'112);
	const bool reversed = GENERATE(false, true);
	CAPTURE(offset, left, priming, reversed);
	const int64_t meeting = 3 * kPiece + offset;
	Player player(5 * kPiece);
	player.source.addRun(-906, meeting + left);
	player.source.addRun(meeting, 3 * kSecond, kQuad, priming);
	if (reversed) {
		player.turn();
		player.moveTo(5 * kPiece);
	}
	player.rest();
	CHECK((player.covered() == FrameRange{0, 5 * kPiece}));
	if (std::abs(left) > 1) {
		CHECK(player.wrong() == 0);
	} else {
		// What rounding leaves between two that go on from each other.
		CHECK(player.plays({kFade, 4 * kPiece - kFade}));
	}
}

TEST_CASE("AudioFiller goes wherever the playhead jumps")
{
	constexpr int64_t kFrames = 20 * kSecond;
	Player player(kFrames);
	player.source.addRun(-300, 5 * kSecond);
	player.source.addRun(5 * kSecond + 3'000, 9 * kSecond);
	player.source.addRun(9 * kSecond - 400, 15 * kSecond);
	player.source.addRun(17 * kSecond, kFrames + 700);
	if (GENERATE(false, true)) {
		player.turn();
	}
	for (const int64_t place : {int64_t{0}, 7 * kSecond, 7 * kSecond - 2'000, 3 * kSecond, kFrames - 500, kFrames,
				    9 * kSecond - 100, 16 * kSecond, 16 * kSecond + 40'000, 5 * kSecond + 1'000,
				    int64_t{100}, kFrames - kSecond, kFrames + kSecond, -kSecond, 5 * kSecond}) {
		CAPTURE(place);
		player.moveTo(place);
		CHECK(player.rest().again == Again::AfterTick);
		CHECK(player.look());
		CHECK(player.wrong() == 0);
	}
	CHECK(player.problems.empty());
}

TEST_CASE("AudioFiller has nothing to do for another clip")
{
	Player player(5 * kSecond);
	player.source.addRun(0, 5 * kSecond);
	player.tick.shown = 2;
	player.look();
	CHECK(player.filler.work().again == Again::AfterTick);
	CHECK(player.source.reads.empty());

	player.tick.shown = 1;
	player.look();
	CHECK(player.filler.work().again == Again::Now);
	player.tick.shown = 2;
	player.look();
	CHECK(player.filler.work().again == Again::AfterTick);
	CHECK(player.source.reads.size() == 1);
}

TEST_CASE("AudioFiller has nothing to do before the first tick")
{
	AudioWindow window;
	AudioWindow turned;
	FakeClipAudio source(kClipStart);
	source.addRun(0, kSecond);
	FakeAudioDecoder decoder;
	AudioFiller filler(window, turned, source, decoder, 0);
	CHECK(filler.work().again == Again::AfterTick);
	CHECK(source.reads.empty());
}

TEST_CASE("AudioFiller reads only what a timeline could play")
{
	struct Case {
		bool withAudio;
		bool scrubbing;
		bool slowMotion;
		int32_t rate;
	};
	const Case playing =
		GENERATE(Case{true, false, false, 1000}, Case{false, false, false, 1000}, Case{true, true, false, 1000},
			 Case{true, false, false, 999}, Case{true, false, true, 999}, Case{true, false, true, 250},
			 Case{true, false, true, 249}, Case{true, false, true, 1001}, Case{true, false, false, -1000},
			 Case{true, false, true, -500}, Case{true, false, true, 0});
	const bool reversed = GENERATE(false, true);
	CAPTURE(playing.withAudio, playing.scrubbing, playing.slowMotion, playing.rate, reversed);
	Player player(5 * kSecond);
	player.source.addRun(0, 5 * kSecond);
	player.tick.withAudio = playing.withAudio;
	player.tick.scrubbing = playing.scrubbing;
	player.tick.slowMotion = playing.slowMotion;
	player.tick.rate = playing.rate;
	if (reversed) {
		player.turn();
	}
	player.moveTo(kSecond);
	CHECK(player.rest().again == Again::AfterTick);

	// The timeline says which ones those are, with all the audio there is.
	class Constant final : public PcmProvider {
	public:
		PcmFormat format() const noexcept override { return {48'000, 1, 1}; }
		void read(int64_t, size_t frames, float *const *planes) noexcept override
		{
			std::fill_n(planes[0], frames, 1.0f);
		}
	} constant;
	class Counter final : public AudioSink {
	public:
		void push(const AudioChunk &) noexcept override { ++chunks; }
		int chunks = 0;
	} counter;
	AudioTimeline timeline;
	player.tick.playing = true;
	player.tick.pcm = &constant;
	player.tick.videoTime = 1s;
	timeline.tick(player.asked(), counter);
	CHECK(player.source.reads.empty() == (counter.chunks == 0));
	player.tick.pcm = nullptr;
	CHECK(player.look() == (counter.chunks != 0));
}

TEST_CASE("AudioFiller says after each tick whether it has work")
{
	constexpr int64_t kFrames = 5 * kSecond + 345;
	Player player(kFrames);
	player.source.addRun(-300, 3 * kSecond);
	player.source.addRun(4 * kSecond, kFrames + 700);
	const bool reversed = GENERATE(false, true);
	const auto played = [reversed](int64_t frames) {
		return reversed ? kFrames - frames : frames;
	};
	if (reversed) {
		player.turn();
		player.moveTo(kFrames);
	}
	const auto hasWork = [&] {
		AudioTick tick = player.asked();
		AudioWindow::Reading reading(player.window, tick);
		tick.pcm = reading.pcm();
		return AudioFiller::hasWork(tick, reading.covered(), AudioFillerConfig{}.ahead);
	};
	CHECK(hasWork());
	CHECK(player.rest().again == Again::AfterTick);
	CHECK_FALSE(hasWork());

	size_t wakes = 0;
	for (int64_t place = 0; place < kFrames; place += 960) {
		player.moveTo(played(place));
		REQUIRE(player.look());
		if (hasWork()) {
			// Never for nothing.
			const size_t reads = player.source.reads.size();
			CHECK(player.rest().again == Again::AfterTick);
			REQUIRE(player.source.reads.size() > reads);
			++wakes;
		}
	}
	// Once for each piece past the first second, and none once the end of the clip is there.
	CHECK(wakes <= 22);
	CHECK((reversed ? player.covered().begin == 0 : player.covered().end == kFrames));

	// Audio that is needed is work wherever the playhead goes, and only if it could be played.
	player.moveTo(played(kSecond));
	CHECK_FALSE(player.look());
	CHECK(hasWork());
	player.tick.withAudio = false;
	CHECK_FALSE(hasWork());
	player.tick.withAudio = true;
	player.tick.scrubbing = true;
	CHECK_FALSE(hasWork());
	player.tick.scrubbing = false;
	player.tick.rate = reversed ? -500 : 500;
	CHECK_FALSE(hasWork());
	player.tick.slowMotion = true;
	CHECK(hasWork());
}

TEST_CASE("AudioFiller finds out once that a clip has no audio")
{
	const int64_t frames = GENERATE(int64_t{0}, int64_t{1}, 5 * kSecond, 3'600 * kSecond);
	CAPTURE(frames);
	Player player(frames);
	// Outside the clip.
	player.source.addRun(-3 * kSecond, -kSecond);
	player.source.addRun(frames + kSecond, frames + 2 * kSecond);
	const bool reversed = GENERATE(false, true);
	if (reversed) {
		player.turn();
	}
	const bool before = GENERATE(false, true);
	player.moveTo(before ? reversed ? frames + kSecond : -kSecond : frames / 2);
	CHECK(player.rest().again == Again::Never);
	CHECK(player.source.reads.size() <= 4'100);
	if (frames > 1 && !before) {
		const FakeClipAudio::Read &read = player.source.reads.front();
		CHECK((reversed ? read.to : read.from) == player.tick.position);
	}

	// All of it was looked at, a part at a time.
	std::ranges::sort(player.source.reads, {}, &FakeClipAudio::Read::from);
	Nanoseconds next = player.tick.clipStart;
	for (const FakeClipAudio::Read &read : player.source.reads) {
		CHECK(read.from == next);
		CHECK(read.to - read.from <= 1s);
		next = read.to;
	}
	CHECK(next == player.tick.clipEnd);

	player.source.reads.clear();
	player.moveTo(0);
	CHECK(player.rest().again == Again::Never);
	CHECK(player.source.reads.empty());
	CHECK(player.decoder.decodes == 0);
	CHECK(player.window.bytes() == 0);
}

TEST_CASE("AudioFiller looks once at each place while it plays")
{
	Player player(10 * kSecond);
	const bool reversed = GENERATE(false, true);
	const auto played = [reversed](int64_t frames) {
		return reversed ? 10 * kSecond - frames : frames;
	};
	if (reversed) {
		player.turn();
	}
	player.source.faults.push_back({std::min(played(kSecond), played(2 * kSecond)),
					std::max(played(kSecond), played(2 * kSecond)), false, 1});
	// Slower than the search, and it gets to the end before what is unavailable is tried again.
	for (int64_t place = 8 * kSecond; place < 10 * kSecond; place += 960) {
		player.moveTo(played(place));
		player.filler.work();
	}
	CHECK(player.source.reads.size() == 16);

	// Where the search has been once it started over.
	player.moveTo(played(kSecond / 2));
	CHECK(player.rest().again == Again::At);
	CHECK(player.source.reads.size() == 16);

	FakeClock::now += 250ms;
	CHECK(player.rest().again == Again::Never);
	CHECK(player.source.reads.size() == 51);
}

TEST_CASE("AudioFiller looks where the playhead goes when what it looks for is unavailable")
{
	Player player(10 * kSecond);
	player.source.addRun(5 * kSecond, 6 * kSecond);
	player.source.faults.push_back({kSecond, 2 * kSecond});
	const bool reversed = GENERATE(false, true);
	if (reversed) {
		player.turn();
	}
	// From here it comes to that first.
	player.moveTo(reversed ? 3 * kSecond : 8 * kSecond);
	CHECK(player.rest().again == Again::At);
	player.moveTo(reversed ? 6 * kSecond : 5 * kSecond);
	CHECK(player.rest().again == Again::AfterTick);
	CHECK(player.look());
	CHECK(player.wrong() == 0);
}

TEST_CASE("AudioFiller finds audio that starts far from the playhead")
{
	const int64_t first = GENERATE(int64_t{0}, 2 * kSecond, 9 * kSecond);
	CAPTURE(first);
	Player player(10 * kSecond);
	player.source.addRun(first, first + 20'000);
	if (GENERATE(false, true)) {
		player.turn();
	}
	player.moveTo(5 * kSecond);
	CHECK(player.rest().again == Again::AfterTick);
	CHECK(player.look());
	CHECK(player.silent(player.covered()));
	player.moveTo(first + (player.reversed ? 20'000 : 0));
	player.rest();
	CHECK(player.look());
	CHECK(player.wrong() == 0);
	CHECK(player.plays({first + kFade, first + 20'000 - kFade}));
}

TEST_CASE("AudioFiller tries audio that is unavailable again, more slowly after a slow read")
{
	Player player(20 * kSecond);
	player.source.addRun(0, 20 * kSecond);
	const Nanoseconds takes = GENERATE(0ms, 10ms, 100ms, 5s, 60s);
	CAPTURE(takes.count());
	const Nanoseconds pause = std::clamp(4 * takes, Nanoseconds{250ms}, Nanoseconds{30s});
	const bool reversed = GENERATE(false, true);
	if (reversed) {
		player.turn();
	}
	int64_t place = 0;

	SECTION("while it is what the search for a format comes to")
	{
		player.source.faults.push_back({0, kPiece, false, 2});
		player.moveTo(reversed ? kPiece : 0);
	}
	SECTION("while it is in a piece")
	{
		player.rest();
		player.source.reads.clear();
		place = 3 * kSecond;
		player.moveTo(place + (reversed ? 20'000 : 0));
		const int64_t from = place + (reversed ? 19'990 : 0);
		player.source.faults.push_back({from, from + 10, false, 2});
	}
	player.source.readTakes = takes;
	for (size_t reads = 1; reads <= 2; ++reads) {
		const AudioFill fill = player.filler.work();
		CHECK(player.source.reads.size() == reads);
		CHECK(fill.again == Again::At);
		CHECK(fill.at == FakeClock::now + pause);
		CHECK(fill.problem == Problem::Unavailable);
		CHECK(std::string_view(fill.reason) == "it is away");
		CHECK_FALSE(player.look());

		FakeClock::now = fill.at - 1ns;
		const AudioFill early = player.filler.work();
		CHECK(early.again == Again::At);
		CHECK(early.at == fill.at);
		CHECK(early.problem == Problem::None);
		CHECK(player.source.reads.size() == reads);
		FakeClock::now = fill.at;
	}
	CHECK(player.rest().again == Again::AfterTick);
	CHECK(player.look());
	CHECK(player.wrong() == 0);
	CHECK(player.plays({place, place + (place == 0 && reversed ? kPiece : 20'000)}));
}

TEST_CASE("AudioFiller does not hold other audio back as long as what was unavailable")
{
	Player player(20 * kSecond);
	player.source.addRun(0, 20 * kSecond);
	if (GENERATE(false, true)) {
		player.turn();
	}
	const bool found = GENERATE(true, false);
	if (found) {
		player.moveTo(5 * kSecond);
		player.rest();
	}
	player.source.faults.push_back({10 * kSecond, 11 * kSecond});
	player.source.readTakes = 2s;
	player.moveTo(10 * kSecond + 10'000);
	const AudioFill fill = player.rest();
	CHECK(fill.again == Again::At);
	const Nanoseconds failed = FakeClock::now;
	CHECK(fill.at == failed + 8s);
	CHECK(player.rest().at == fill.at);

	// Only as long as the read that failed took, so that pictures get their turn.
	player.moveTo(3 * kSecond);
	const AudioFill other = player.rest();
	CHECK(other.again == Again::At);
	CHECK(other.at == failed + 2s);
	FakeClock::now = other.at;
	player.source.readTakes = 0ns;
	CHECK(player.rest().again == Again::AfterTick);
	CHECK(player.look());
	CHECK(player.wrong() == 0);
	player.moveTo(10 * kSecond + 10'000);
	CHECK(player.rest().at == failed + 8s);
}

TEST_CASE("AudioFiller tries audio that is unavailable a few times a second, wherever the playhead goes")
{
	Player player(60 * kSecond);
	player.source.addRun(0, 60 * kSecond);
	const bool reversed = GENERATE(false, true);
	if (reversed) {
		player.turn();
	}
	if (GENERATE(true, false)) {
		player.moveTo(2 * kSecond);
		player.rest();
		player.source.reads.clear();
	}
	player.source.faults.push_back({5 * kSecond, 60 * kSecond});
	const bool jumps = GENERATE(false, true);
	std::minstd_rand random(1);
	for (int64_t gone = 0; gone < 10 * kSecond; gone += 960) {
		const int64_t place = reversed ? 30 * kSecond - gone : 10 * kSecond + gone;
		player.moveTo(jumps ? 10 * kSecond + static_cast<int64_t>(random() % (40 * kSecond)) : place);
		CHECK(player.rest().again == Again::At);
		FakeClock::now += 20ms;
	}
	// In 10 s.
	CHECK(player.source.reads.size() >= 20);
	CHECK(player.source.reads.size() <= 42);

	// What is available need not wait for long.
	const Nanoseconds before = FakeClock::now;
	player.moveTo(2 * kSecond);
	for (AudioFill fill = player.rest(); fill.again == Again::At; fill = player.rest()) {
		FakeClock::now = fill.at;
	}
	CHECK(player.look());
	CHECK(FakeClock::now - before <= 500ms);
}

TEST_CASE("AudioFiller waits longer when audio is unavailable at several places")
{
	Player player(20 * kSecond);
	player.source.faults.push_back({0, 20 * kSecond});
	if (GENERATE(false, true)) {
		player.turn();
	}
	player.moveTo(5 * kSecond);
	CHECK(player.rest().at == FakeClock::now + 250ms);
	player.moveTo(10 * kSecond);
	const AudioFill fill = player.rest();
	CHECK(fill.problem == Problem::Unavailable);
	CHECK(fill.at == FakeClock::now + 500ms);
	for (const int64_t place : {5, 10, 15}) {
		player.moveTo(place * kSecond);
		CHECK(player.rest().at == fill.at);
	}
	CHECK(player.source.reads.size() == 2);
}

TEST_CASE("AudioFiller keeps what it has up to audio that is unavailable")
{
	Player player(20 * kSecond);
	player.source.addRun(0, 20 * kSecond);
	player.source.faults.push_back({kPiece * 2 + 50, kPiece * 2 + 60, false, 1});
	const bool reversed = GENERATE(false, true);
	if (reversed) {
		player.turn();
		player.moveTo(4 * kPiece + 100);
	}
	const AudioFill fill = player.rest();
	CHECK(fill.again == Again::At);
	const FrameRange covered = player.covered();
	if (reversed) {
		// What is around a piece is needed for it, but what a fade reaches is little.
		CHECK(covered.begin > 2 * kPiece + 60);
		CHECK(covered.begin < 3 * kPiece + 100 + 3 * kFade);
	} else {
		CHECK(covered.end == 2 * kPiece - kFade);
	}
	FakeClock::now = fill.at;
	player.rest();
	CHECK((reversed ? player.covered().begin == 0 : player.covered().end > 3 * kPiece));
	CHECK(player.wrong() == 0);
}

TEST_CASE("AudioFiller gives silence for audio that is damaged")
{
	Player player(20 * kSecond);
	player.source.addRun(0, 20 * kSecond);

	SECTION("when the source cannot read it")
	{
		if (GENERATE(false, true)) {
			player.turn();
			player.moveTo(5 * kPiece);
		}
		player.source.faults.push_back({20'000, 25'000, true});
		AudioFill fill;
		while (fill.problem == Problem::None) {
			fill = player.filler.work();
			REQUIRE(fill.again == Again::Now);
		}
		CHECK(fill.problem == Problem::Damaged);
		CHECK(std::string_view(fill.reason) == "it is broken");
		CHECK(player.rest().again == Again::AfterTick);
		CHECK(player.look());
		CHECK(player.plays({0, 20'000 - kFade}));
		CHECK(player.silent({21'100, 23'900}));
		// In reverse the piece with the damage does not go on from the one before.
		const auto faded = std::ranges::count_if(player.read({25'000 + kFade, 40'000}),
							 [](const Sound &sound) { return sound.gain < 1.0f; });
		CHECK(faded == (player.reversed ? 2 * kFade + 2 : 0));
	}
	SECTION("when a packet does not decode, for the rest of the piece")
	{
		const auto [status, problem] =
			GENERATE(std::pair{AudioDecodeStatus::InvalidData, Problem::Damaged},
				 std::pair{AudioDecodeStatus::Unsupported, Problem::Unsupported});
		// Of the packet that starts at 12288.
		player.decoder.faults.push_back({12'800, status});
		CHECK(player.rest().again == Again::AfterTick);
		CHECK(player.problems == std::vector{problem});
		CHECK(player.look());
		CHECK(player.plays({0, 12'288 - kFade}));
		CHECK(player.silent({12'288, 2 * kPiece}));
		CHECK(player.plays({2 * kPiece + kFade, 40'000}));
	}
	SECTION("when a packet does not decode in reverse, for the part of the piece that is played first")
	{
		const auto [status, problem] =
			GENERATE(std::pair{AudioDecodeStatus::InvalidData, Problem::Damaged},
				 std::pair{AudioDecodeStatus::Unsupported, Problem::Unsupported});
		constexpr int64_t kEnd = 20 * kSecond;
		// Of the packet that starts at 935936, in the third piece from the end.
		player.decoder.faults.push_back({936'000, status});
		player.turn();
		player.moveTo(kEnd);
		CHECK(player.rest().again == Again::AfterTick);
		CHECK(player.problems == std::vector{problem});
		CHECK(player.look());
		CHECK(player.plays({kEnd - 2 * kPiece + kFade, kEnd}));
		CHECK(player.silent({935'936, kEnd - 2 * kPiece}));
		// The end of what decodes is a fade.
		CHECK(player.plays({kEnd - 4 * kPiece, 935'936 - 2 * kFade}));
		int64_t away = kFade;
		for (const Sound &sound : player.read({935'936 - 2 * kFade, 935'936 - kFade})) {
			CHECK(std::abs(sound.gain - Player::fadeGain(--away)) < 0.001f);
		}
	}
	SECTION("when a packet around a piece in reverse does not decode")
	{
		constexpr int64_t kEnd = 20 * kSecond;
		// Before the second piece from the end, and in the third, which has all that comes first.
		player.decoder.faults.push_back({kEnd - 2 * kPiece - 100, AudioDecodeStatus::InvalidData});
		player.turn();
		player.moveTo(kEnd);
		CHECK(player.rest().again == Again::AfterTick);
		CHECK(player.problems == std::vector{Problem::Damaged, Problem::Damaged});
		CHECK(player.plays({kEnd - kPiece + kFade, kEnd}));
		CHECK(player.silent({kEnd - 2 * kPiece, kEnd - kPiece}));
		CHECK(player.plays({kEnd - 4 * kPiece, kEnd - 2 * kPiece - 1'024 - 2 * kFade}));
	}
	SECTION("when that is all there is")
	{
		player.source.faults.push_back({0, 20 * kSecond + 2'000, true});
		CHECK(player.rest().again == Again::Never);
		CHECK(player.problems.size() == 100);
		CHECK_FALSE(player.look());
	}
}

TEST_CASE("AudioFiller fades next to audio that is damaged, wherever a piece starts")
{
	constexpr int64_t kFrames = 5 * kSecond;
	const int64_t place = kFrames - 3 * kPiece + GENERATE(range(-1'100, 1'100, 50));
	const bool reversed = GENERATE(false, true);
	Player player(kFrames);
	player.source.addRun(-300, kFrames + 700);
	// Less than a piece. Of the packets at its edges, a read has those that it finds sound audio
	// of, which depends on where it starts and ends.
	const bool before = GENERATE(false, true);
	player.source.faults.push_back({before ? place : place - 3'000, before ? place + 3'000 : place, true});
	if (reversed) {
		player.turn();
	}
	player.moveTo(reversed ? kFrames : kFrames - kSecond);
	CHECK(player.rest().again == Again::AfterTick);
	const std::vector<Sound> sounds = player.read(player.covered());
	int64_t clicks = 0;
	int64_t heard = 0;
	for (size_t i = 1; i < sounds.size(); ++i) {
		clicks += std::abs(sounds[i].gain - sounds[i - 1].gain) > 0.004f ? 1 : 0;
		heard += sounds[i].gain == 1.0f ? 1 : 0;
	}
	CHECK(clicks == 0);
	CHECK(heard > kSecond / 2);
}

TEST_CASE("AudioFiller decodes again what there was no memory for")
{
	Player player(20 * kSecond);
	player.source.addRun(0, 20 * kSecond);
	const bool reversed = GENERATE(false, true);
	if (reversed) {
		player.turn();
		player.moveTo(5 * kPiece);
	}
	player.decoder.faults.push_back({12'800, AudioDecodeStatus::OutOfMemory, 2});
	for (int i = 0; i < 2; ++i) {
		const AudioFill fill = player.rest();
		CHECK(fill.again == Again::At);
		CHECK(fill.at == FakeClock::now + 250ms);
		CHECK(fill.problem == Problem::OutOfMemory);
		// What came before it stays, and in reverse the pieces before.
		if (reversed) {
			CHECK(player.covered().begin > 13'312);
			CHECK(player.covered().begin < 15'360 + kPiece);
		} else {
			CHECK(player.covered().end == 12'288 - kFade);
		}
		CHECK(player.wrong() == 0);
		FakeClock::now = fill.at;
	}
	CHECK(player.rest().again == Again::AfterTick);
	CHECK(player.look());
	CHECK(player.wrong() == 0);
}

TEST_CASE("AudioFiller tries again when there is no memory for the window")
{
	if (!kAllocationFailures) {
		SKIP("Allocations cannot fail here");
	}
	Player player(20 * kSecond);
	player.source.addRun(0, 20 * kSecond);
	// What the fake keeps of its reads is not what runs out.
	player.source.reads.reserve(100);
	int unavailable = 0;
	int withoutWindow = 0;
	for (size_t skip = 0;; ++skip) {
		AudioFill fill;
		{
			AllocationFailure failure(skip);
			fill = player.filler.work();
			if (!failure.triggered()) {
				CHECK(fill.again == Again::Now);
				CHECK(fill.problem == Problem::None);
				break;
			}
		}
		REQUIRE(fill.again == Again::At);
		CHECK(player.window.bytes() == 0);
		unavailable += fill.problem == Problem::Unavailable ? 1 : 0;
		withoutWindow += fill.problem == Problem::OutOfMemory ? 1 : 0;
		FakeClock::now = fill.at;
	}
	CHECK(unavailable > 0);
	CHECK(withoutWindow == 2);
	CHECK(player.turned.bytes() == 0);
	player.rest();
	CHECK(player.turned.bytes() == 0);
	CHECK(player.look());
	CHECK(player.wrong() == 0);

	player.turn();
	for (int i = 0; i < 2; ++i) {
		AudioFill fill;
		{
			AllocationFailure failure(static_cast<size_t>(i));
			fill = player.filler.work();
			CHECK(failure.triggered());
		}
		CHECK(fill.again == Again::At);
		CHECK(fill.problem == Problem::OutOfMemory);
		CHECK(player.turned.bytes() == 0);
		FakeClock::now = fill.at;
	}
	player.moveTo(kSecond);
	CHECK(player.rest().again == Again::AfterTick);
	CHECK(player.look());
	CHECK(player.wrong() == 0);
	CHECK(player.turned.bytes() > 0);
}

TEST_CASE("AudioFiller plays the first format it finds in a clip")
{
	const AudioFormat other =
		GENERATE(AudioFormat{48'000, 2, 2}, AudioFormat{44'100, 4, 4}, AudioFormat{48'000, 8, 8});
	Player player(20 * kSecond);
	player.source.addRun(0, 50'000);
	player.source.addRun(50'000, 100'000, other);
	player.source.addRun(100'000, 20 * kSecond);
	player.rest();
	player.moveTo(40'000);
	CHECK(player.rest().again == Again::AfterTick);
	CHECK(player.look());
	// The piece where it changes has only the last format in it.
	CHECK(player.plays({40'000, 5 * kPiece - kFade}));
	CHECK(player.silent({50'000, 100'000}));
	CHECK(std::ranges::count(player.problems, Problem::Unsupported) > 3);

	player.moveTo(90'000);
	player.rest();
	CHECK(player.look());
	CHECK(player.plays({11 * kPiece + kFade, 120'000}));
	CHECK(player.silent({player.covered().begin, 100'000}));
}

TEST_CASE("AudioFiller goes on past a format that is not played")
{
	const AudioFormat unplayable{200'000, 2, 2};
	Player player(5 * kSecond);
	player.source.addRun(0, 60'000, unplayable);
	if (GENERATE(false, true)) {
		player.turn();
		player.moveTo(60'000);
	}
	SECTION("to one that is")
	{
		player.source.addRun(3 * kSecond, 5 * kSecond);
		CHECK(player.rest().again == Again::AfterTick);
		CHECK(player.look());
		CHECK(player.silent(player.covered()));
		player.moveTo(player.reversed ? 4 * kSecond : 3 * kSecond);
		player.rest();
		CHECK(player.plays(player.reversed ? FrameRange{3 * kSecond + kPiece, 4 * kSecond}
						   : FrameRange{3 * kSecond + kFade, 4 * kSecond - kPiece}));
	}
	SECTION("to the end")
	{
		CHECK(player.rest().again == Again::Never);
	}
	CHECK_FALSE(player.problems.empty());
	CHECK(player.problems.front() == Problem::Unsupported);
}

TEST_CASE("AudioFiller hears nothing of a run before it starts")
{
	Player player(5 * kSecond);
	player.source.addRun(0, 30'000);
	// Its first packet starts 700 frames before it.
	player.source.addRun(33'000, 5 * kSecond, kQuad, 1'724);
	if (GENERATE(false, true)) {
		player.turn();
		player.moveTo(kSecond);
	}
	player.rest();
	CHECK(player.look());
	CHECK(player.wrong() == 0);
}

TEST_CASE("AudioFiller decodes a bounded number of packets in a piece")
{
	Player player(5 * kSecond);
	player.source.addRun(0, 12'000);
	// A run has all its priming in the slice where it starts.
	const int64_t packets = GENERATE(int64_t{200}, int64_t{300});
	player.source.addRun(14'000, 5 * kSecond, kQuad, packets * FakeClipAudio::kPacketFrames);
	if (GENERATE(false, true)) {
		player.turn();
		player.moveTo(4 * kPiece);
	}
	player.rest();
	CHECK(player.look());
	if (packets == 200) {
		CHECK(player.problems.empty());
		CHECK(player.wrong() == 0);
	} else {
		CHECK(player.problems == std::vector{Problem::Damaged});
		CHECK(player.silent({12'000, 14'000}));
		CHECK(player.plays({3 * kPiece, 4 * kPiece - kFade}));
	}
}

TEST_CASE("AudioFiller comes to the end of a clip whose last piece is a frame of silence")
{
	constexpr int64_t kFrames = 5 * kPiece + 1;
	Player player(kFrames);
	const bool reversed = GENERATE(false, true);
	if (reversed) {
		player.source.addRun(20'000, kFrames + 700);
		player.turn();
	} else {
		player.source.addRun(0, 20'000);
	}
	player.moveTo(kFrames / 2);
	CHECK(player.rest().again == Again::AfterTick);
	CHECK((reversed ? player.covered().begin == 0 : player.covered().end == kFrames));
	CHECK(player.wrong() == 0);
}

TEST_CASE("AudioFiller fills a window shorter than a piece")
{
	Player player(5 * kSecond, {.ahead = 0ms, .clock = FakeClock::read});
	player.source.addRun(0, 5 * kSecond);
	CHECK(player.rest().again == Again::AfterTick);
	CHECK(player.covered().end == kPiece - kFade);
	player.moveTo(20'000);
	CHECK(player.rest().again == Again::AfterTick);
	CHECK(player.look());
	CHECK(player.wrong() == 0);

	player.turn();
	CHECK(player.rest().again == Again::AfterTick);
	CHECK(player.look());
	CHECK(player.covered().begin > 20'000 - kPiece);
	CHECK(player.wrong() == 0);
}

TEST_CASE("AudioFiller fills a clip at any rate that a timeline plays")
{
	const uint32_t rate = GENERATE(8'000u, 44'100u, 96'000u, 192'000u);
	CAPTURE(rate);
	// Its end falls between two frames of the lower rates.
	Player player(5 * kSecond + 345);
	player.source.addRun(0, 6 * kSecond, {rate, 2, 2});
	CHECK(player.rest().again == Again::AfterTick);
	CHECK(player.look());
	CHECK(player.covered().end >= static_cast<int64_t>(rate) * 7 / 10);
	CHECK(player.source.reads.back().from >= player.tick.clipStart + 600ms);
	player.turn();
	player.moveTo(4 * kSecond);
	CHECK(player.rest().again == Again::AfterTick);
	CHECK(player.look());
	CHECK(player.covered().begin <= static_cast<int64_t>(rate) * 33 / 10);
	CHECK(player.covered().end >= static_cast<int64_t>(rate) * 4);
	player.moveTo(kSecond);
	CHECK(player.rest().again == Again::AfterTick);
	CHECK(player.look());
	CHECK(player.covered().begin == 0);
	CHECK(player.source.reads.back().from == player.tick.clipStart);
	player.turn();
	player.moveTo(4 * kSecond + 345);
	CHECK(player.rest().again == Again::AfterTick);
	CHECK(player.look());
	CHECK(player.covered().end == rescale(5 * kSecond + 345, {1, 48'000}, {1, static_cast<int32_t>(rate)}));
	CHECK(player.source.reads.back().to == player.tick.clipEnd);
}

TEST_CASE("AudioFiller rests at rates that a file can say and nothing has")
{
	const uint32_t rate = GENERATE(range(1u, 31u));
	CAPTURE(rate);
	Player player(100 * kSecond);
	// So many frames of the rate that it ends after 10 s.
	player.source.addRun(0, 10 * static_cast<int64_t>(rate), {rate, 2, 2});
	if (GENERATE(false, true)) {
		player.turn();
	}
	for (int64_t place = 0; place <= 100 * kSecond; place += kSecond / 2) {
		player.moveTo(place);
		CHECK(player.rest().again == Again::AfterTick);
	}
}

namespace {

// What a timeline pushes for a clip, told by the frames that are at full level.
class Recorder final : public AudioSink {
public:
	explicit Recorder(bool reversed = false) : reversed_(reversed) {}

	void push(const AudioChunk &chunk) noexcept override
	{
		for (uint32_t i = 0; i < chunk.frames; ++i) {
			const Sound sound = Sound::of(chunk.planes[0][i], chunk.planes[1][i], chunk.planes[2][i]);
			if (sound.gain == 1.0f) {
				inOrder = inOrder && (!full.has_value() ||
						      (reversed_ ? sound.frame < *full : sound.frame > *full));
				full = sound.frame;
				++frames;
			}
		}
	}

	std::optional<int64_t> full;
	int64_t frames = 0;
	bool inOrder = true;

private:
	bool reversed_;
};

} // namespace

TEST_CASE("AudioFiller gives a timeline a clip from start to end")
{
	constexpr int64_t kFrames = 5 * kSecond + 345;
	Player player(kFrames);
	player.source.addRun(-300, 100'000);
	player.source.addRun(99'500, kFrames + 700);
	CheckedClipPcm checked(player.source, kFrames);
	const bool reversed = GENERATE(false, true);
	if (reversed) {
		player.turn();
		player.moveTo(kFrames);
	}
	AudioTimeline timeline;
	Recorder recorder(reversed);
	player.rest();
	player.tick.playing = true;
	for (int64_t place = 0; place < kFrames; place += 960) {
		player.tick.videoTime = 1h + quadTime(place);
		player.tick.position = kClipStart + quadTime(reversed ? kFrames - place : place);
		{
			AudioTick tick = player.asked();
			AudioWindow::Reading reading(player.window, tick);
			tick.pcm = checked.through(reading, reversed);
			REQUIRE(tick.pcm != nullptr);
			timeline.tick(tick, recorder);
		}
		// Not one of these waits: a piece for each ten ticks is as much as is played.
		if (place % 9'600 == 0) {
			player.filler.work();
		}
	}
	CHECK(checked.wrong == 0);
	CHECK(checked.clicks == 0);
	CHECK(recorder.inOrder);
	// But for the tick that a timeline starts after, the fades at the ends and the two where
	// the runs meet.
	CHECK(recorder.frames >= kFrames - 960 - 4 * kFade - 10);
}

TEST_CASE("AudioFiller gives a timeline only what the clip has, whatever happens to its source")
{
	std::minstd_rand random(GENERATE(range(1u, 41u)));
	const auto below = [&random](int64_t end) {
		return static_cast<int64_t>(random()) % end;
	};
	constexpr int64_t kFrames = 12 * kSecond;
	Player player(kFrames);
	CheckedClipPcm checked(player.source, kFrames);
	for (int64_t first = below(3'000) - 1'500; first < kFrames;) {
		// Of one shorter than a packet, a piece can find only the audio that it replaced.
		const int64_t last = first + 2'100 + below(3 * kSecond);
		player.source.addRun(first, last, kQuad, 1 + below(4'000));
		// Later than the last one, soon after it or before its end.
		first = last +
			std::array{below(20'000), below(5),
				   -below(std::min(last - first, int64_t{1'000}))}[static_cast<size_t>(below(3))];
	}
	AudioTimeline timeline;
	Recorder recorder;
	player.tick.playing = true;
	int64_t place = 0;
	for (int step = 0; step < 1'500; ++step) {
		FakeClock::now += 20ms;
		player.source.readTakes = std::chrono::milliseconds(std::max(below(400) - 370, int64_t{0}));
		const int64_t first = std::clamp(place + below(60'000) - 10'000, int64_t{0}, kFrames);
		const int32_t forwards = player.reversed ? -1 : 1;
		switch (below(62)) {
		case 0:
			place = below(kFrames);
			break;
		case 1:
			player.source.faults.push_back(
				{first, first + 1 + below(10'000), false, 1 + static_cast<int>(below(3))});
			break;
		case 2: {
			const int64_t last = first + 1 + below(5'000);
			player.source.faults.push_back({first, last, true});
			checked.allowSilence(first, last);
			break;
		}
		case 3:
			player.decoder.faults.push_back({first, AudioDecodeStatus::InvalidData});
			checked.allowSilence(first, first + 1);
			break;
		case 4:
			player.decoder.faults.push_back({first, AudioDecodeStatus::OutOfMemory, 1});
			break;
		case 5:
			player.tick.playing = !player.tick.playing;
			break;
		case 6:
			player.tick.scrubbing = !player.tick.scrubbing;
			break;
		case 7:
			player.tick.slowMotion = true;
			player.tick.rate = forwards * std::array{1000, 500, 250, -1000}[static_cast<size_t>(below(4))];
			break;
		case 8:
		case 9:
		case 10:
			player.tick.playing = true;
			player.tick.scrubbing = false;
			player.tick.slowMotion = false;
			player.tick.rate = forwards * 1000;
			break;
		case 11:
		case 12:
			player.turn();
			break;
		default:
			break;
		}
		player.tick.videoTime = 1h + step * 20ms;
		player.tick.position = kClipStart + quadTime(place);
		{
			AudioTick tick = player.asked();
			AudioWindow::Reading reading(player.window, tick);
			tick.pcm = checked.through(reading, player.reversed);
			timeline.tick(tick, recorder);
		}
		place += player.tick.playing ? 960 * player.tick.rate / 1000 : 0;
		if (place < 0 || place >= kFrames) {
			place = player.reversed ? kFrames : 0;
		}
		for (int64_t works = below(4); works > 0; --works) {
			// What was decoded before the memory ran out stays, and the rest is decoded anew. In
			// reverse nothing stays.
			if (player.filler.work().problem == Problem::OutOfMemory && !player.window.reversed()) {
				checked.allowCut(player.window.next());
			}
		}
	}
	CHECK(checked.wrong == 0);
	CHECK(checked.clicks == 0);
	CHECK(checked.heard > kSecond);
}

TEST_CASE("AudioFiller fills in one thread while another plays")
{
	constexpr int64_t kFrames = 5 * kSecond;
	Player player(kFrames);
	player.source.addRun(-300, 100'000);
	player.source.addRun(99'500, kFrames + 700);
	CheckedClipPcm checked(player.source, kFrames);

	std::atomic<bool> done{false};
	std::atomic<int> problems{0};
	std::thread filling([&] {
		while (!done) {
			const AudioFill fill = player.filler.work();
			problems += fill.problem == Problem::None ? 0 : 1;
			if (fill.again != Again::Now) {
				std::this_thread::yield();
			}
		}
	});

	AudioTimeline timeline;
	Recorder recorder;
	player.tick.playing = true;
	int64_t place = 0;
	for (int64_t plays = 0; plays < 1'000;) {
		player.tick.videoTime += 20ms;
		player.tick.position = kClipStart + quadTime(player.reversed ? kFrames - place : place);
		bool turns = false;
		{
			AudioTick tick = player.asked();
			AudioWindow::Reading reading(player.window, tick);
			tick.pcm = checked.through(reading, player.reversed);
			timeline.tick(tick, recorder);
			if (tick.pcm) {
				++plays;
				place = (place + (plays % 125 == 0 ? 170'000 : 960)) % kFrames;
				turns = plays % 200 == 0;
			}
		}
		if (turns) {
			player.reversed = !player.reversed;
			player.tick.rate = -player.tick.rate;
			place = kFrames - place;
		}
		std::this_thread::yield();
	}
	done = true;
	filling.join();
	CHECK(problems == 0);
	CHECK(checked.wrong == 0);
	CHECK(checked.clicks == 0);
	// A tick can come before the audio after a jump is ready, more so on a busy machine.
	CHECK(checked.heard > 500 * 960);
}

TEST_CASE("AudioFiller gives each tick its own direction while another thread turns")
{
	constexpr int64_t kFrames = 5 * kSecond;
	// At each end of what is covered.
	constexpr int64_t kLooked = 3'000;
	Player player(kFrames);
	player.source.addRun(-300, 100'000);
	player.source.addRun(99'500, kFrames + 700);

	std::atomic<bool> done{false};
	std::thread filling([&] {
		while (!done) {
			if (player.filler.work().again != Again::Now) {
				std::this_thread::yield();
			}
		}
	});

	std::minstd_rand random(1);
	const auto below = [&random](int64_t end) {
		return static_cast<int64_t>(random()) % end;
	};
	std::array<std::vector<float>, 4> samples;
	std::array<float *, 4> planes{};
	for (size_t channel = 0; channel < planes.size(); ++channel) {
		samples[channel].resize(static_cast<size_t>(kLooked));
		planes[channel] = samples[channel].data();
	}
	int64_t place = 0;
	int64_t wrong = 0;
	for (int ticks = 0; ticks < 3'000; ++ticks) {
		player.tick.position = kClipStart + quadTime(place);
		{
			AudioWindow::Reading reading(player.window, player.asked());
			const FrameRange covered = reading.covered();
			for (const int64_t from : {covered.begin, std::max(covered.begin, covered.end - kLooked)}) {
				const auto frames = static_cast<size_t>(std::min(kLooked, covered.end - from));
				reading.read(from, frames, planes.data());
				for (size_t i = 0; i < frames; ++i) {
					const Sound sound = Sound::of(samples[0][i], samples[1][i], samples[2][i]);
					const int64_t asked = from + static_cast<int64_t>(i);
					const int64_t frame = player.reversed ? kFrames - 1 - asked : asked;
					// What is almost silent cannot tell.
					wrong += sound.gain >= 0.01f && sound.frame != frame ? 1 : 0;
				}
			}
		}
		place = std::clamp(place + (player.reversed ? -960 : 960), int64_t{0}, kFrames);
		if (below(50) == 0) {
			place = below(kFrames);
		}
		if (below(2) == 0) {
			player.reversed = !player.reversed;
			player.tick.rate = -player.tick.rate;
		}
		if (below(3) == 0) {
			std::this_thread::sleep_for(std::chrono::microseconds(below(400)));
		}
	}
	done = true;
	filling.join();
	CHECK(wrong == 0);
}

TEST_CASE("AudioFiller allocates nothing while it has nothing to do")
{
	Player player(5 * kSecond);
	player.source.addRun(0, 5 * kSecond);
	if (GENERATE(false, true)) {
		player.turn();
		player.moveTo(kSecond);
	}
	CHECK(player.rest().again == Again::AfterTick);

	size_t allocations = 0;
	{
		const AllocationCounter counter;
		for (int i = 0; i < 100; ++i) {
			player.look();
			player.filler.work();
		}
		allocations = counter.count();
	}
	CHECK(allocations == 0);
}
