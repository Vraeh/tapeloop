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
		  filler(window, source, decoder, 1, config)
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

	// A tick as it is. Whether it could play.
	bool look() { return AudioWindow::Reading(window, tick).pcm() != nullptr; }

	FrameRange covered() { return AudioWindow::Reading(window, tick).covered(); }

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
		AudioWindow::Reading(window, tick).read(range.begin, frames, planes.data());
		std::vector<Sound> sounds;
		for (size_t i = 0; i < frames; ++i) {
			sounds.push_back(Sound::of(samples[0][i], samples[1][i], samples[2][i]));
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

	FakeClipAudio source;
	FakeAudioDecoder decoder;
	AudioWindow window;
	AudioFiller filler;
	AudioTick tick;
	std::vector<Problem> problems;
};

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

TEST_CASE("AudioFiller fades between runs wherever a piece starts")
{
	// Where the second run starts from the start of a piece, and how far past that the first goes.
	// With a priming that is not whole packets it starts 96 frames inside one, and at 1110 that
	// packet has the very time of one of the first run.
	const int64_t offset = GENERATE(-1'500, -1'025, -1'024, -1'023, -481, -480, -479, -100, -3, -2, -1, 0, 1, 2, 3,
					100, 479, 480, 481, 1'023, 1'024, 1'110, 1'500);
	const int64_t left = GENERATE(-20'000, -2'000, -900, -481, -2, -1, 0, 1, 2, 500, 1'024, 20'000);
	const int64_t priming = GENERATE(96, 1'024, 2'112);
	CAPTURE(offset, left, priming);
	const int64_t meeting = 3 * kPiece + offset;
	Player player(2 * kSecond);
	player.source.addRun(-906, meeting + left);
	player.source.addRun(meeting, 3 * kSecond, kQuad, priming);
	player.rest();
	CHECK(player.covered().end > 4 * kPiece);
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
	FakeClipAudio source(kClipStart);
	source.addRun(0, kSecond);
	FakeAudioDecoder decoder;
	AudioFiller filler(window, source, decoder, 0);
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
	CAPTURE(playing.withAudio, playing.scrubbing, playing.slowMotion, playing.rate);
	Player player(5 * kSecond);
	player.source.addRun(0, 5 * kSecond);
	player.tick.withAudio = playing.withAudio;
	player.tick.scrubbing = playing.scrubbing;
	player.tick.slowMotion = playing.slowMotion;
	player.tick.rate = playing.rate;
	player.look();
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
	timeline.tick(player.tick, counter);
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
	const auto hasWork = [&] {
		AudioWindow::Reading reading(player.window, player.tick);
		AudioTick tick = player.tick;
		tick.pcm = reading.pcm();
		return AudioFiller::hasWork(tick, reading.covered(), AudioFillerConfig{}.ahead);
	};
	CHECK(hasWork());
	CHECK(player.rest().again == Again::AfterTick);
	CHECK_FALSE(hasWork());

	size_t wakes = 0;
	for (int64_t place = 0; place < kFrames; place += 960) {
		player.moveTo(place);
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
	CHECK(player.covered().end == kFrames);

	// Audio that is needed is work wherever the playhead goes, and only if it could be played.
	player.moveTo(kSecond);
	CHECK_FALSE(player.look());
	CHECK(hasWork());
	player.tick.withAudio = false;
	CHECK_FALSE(hasWork());
	player.tick.withAudio = true;
	player.tick.scrubbing = true;
	CHECK_FALSE(hasWork());
	player.tick.scrubbing = false;
	player.tick.rate = 500;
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
	const bool before = GENERATE(false, true);
	player.moveTo(before ? -kSecond : frames / 2);
	CHECK(player.rest().again == Again::Never);
	CHECK(player.source.reads.size() <= 4'100);
	if (frames > 1 && !before) {
		CHECK(player.source.reads.front().from == player.tick.position);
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
	player.source.faults.push_back({kSecond, 2 * kSecond, false, 1});
	// Slower than the search, and it gets to the end before what is unavailable is tried again.
	for (int64_t place = 8 * kSecond; place < 10 * kSecond; place += 960) {
		player.moveTo(place);
		player.filler.work();
	}
	CHECK(player.source.reads.size() == 16);

	// Where the search has been from the start of the clip.
	player.moveTo(kSecond / 2);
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
	// From here it goes on from the start of the clip.
	player.moveTo(8 * kSecond);
	CHECK(player.rest().again == Again::At);
	player.moveTo(5 * kSecond);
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
	player.moveTo(5 * kSecond);
	CHECK(player.rest().again == Again::AfterTick);
	CHECK(player.look());
	CHECK(player.silent(player.covered()));
	player.moveTo(first);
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

	SECTION("while it is what the search for a format comes to")
	{
		player.source.faults.push_back({0, kPiece, false, 2});
	}
	SECTION("while it is in a piece")
	{
		player.rest();
		player.source.reads.clear();
		player.moveTo(3 * kSecond);
		player.source.faults.push_back({3 * kSecond, 3 * kSecond + 10, false, 2});
	}
	player.source.readTakes = takes;
	const int64_t place = player.tick.position == kClipStart ? 0 : 3 * kSecond;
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
	CHECK(player.plays({place, place + 20'000}));
}

TEST_CASE("AudioFiller does not hold other audio back as long as what was unavailable")
{
	Player player(20 * kSecond);
	player.source.addRun(0, 20 * kSecond);
	const bool found = GENERATE(true, false);
	if (found) {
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
	if (GENERATE(true, false)) {
		player.rest();
		player.source.reads.clear();
	}
	player.source.faults.push_back({5 * kSecond, 60 * kSecond});
	const bool jumps = GENERATE(false, true);
	std::minstd_rand random(1);
	for (int64_t place = 10 * kSecond; place < 20 * kSecond; place += 960) {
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
	const AudioFill fill = player.rest();
	CHECK(fill.again == Again::At);
	CHECK(player.covered().end == 2 * kPiece - kFade);
	FakeClock::now = fill.at;
	player.rest();
	CHECK(player.covered().end > 3 * kPiece);
	CHECK(player.wrong() == 0);
}

TEST_CASE("AudioFiller gives silence for audio that is damaged")
{
	Player player(20 * kSecond);
	player.source.addRun(0, 20 * kSecond);

	SECTION("when the source cannot read it")
	{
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
		CHECK(player.plays({25'000 + kFade, 40'000}));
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
	SECTION("when that is all there is")
	{
		player.source.faults.push_back({0, 20 * kSecond + 2'000, true});
		CHECK(player.rest().again == Again::Never);
		CHECK(player.problems.size() == 100);
		CHECK_FALSE(player.look());
	}
}

TEST_CASE("AudioFiller decodes again what there was no memory for")
{
	Player player(20 * kSecond);
	player.source.addRun(0, 20 * kSecond);
	player.decoder.faults.push_back({12'800, AudioDecodeStatus::OutOfMemory, 2});
	for (int i = 0; i < 2; ++i) {
		const AudioFill fill = player.rest();
		CHECK(fill.again == Again::At);
		CHECK(fill.at == FakeClock::now + 250ms);
		CHECK(fill.problem == Problem::OutOfMemory);
		// What came before it stays.
		CHECK(player.covered().end == 12'288 - kFade);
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
	player.rest();
	CHECK(player.look());
	CHECK(player.wrong() == 0);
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
	SECTION("to one that is")
	{
		player.source.addRun(3 * kSecond, 5 * kSecond);
		CHECK(player.rest().again == Again::AfterTick);
		CHECK(player.look());
		CHECK(player.silent(player.covered()));
		player.moveTo(3 * kSecond);
		player.rest();
		CHECK(player.plays({3 * kSecond + kFade, 4 * kSecond - kPiece}));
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
	player.rest();
	CHECK(player.look());
	if (packets == 200) {
		CHECK(player.problems.empty());
		CHECK(player.wrong() == 0);
	} else {
		CHECK(player.problems == std::vector{Problem::Damaged});
		CHECK(player.silent({kPiece, 2 * kPiece}));
		CHECK(player.plays({2 * kPiece + kFade, 3 * kPiece}));
	}
}

TEST_CASE("AudioFiller comes to the end of a clip whose last piece is a frame of silence")
{
	constexpr int64_t kFrames = 5 * kPiece + 1;
	Player player(kFrames);
	player.source.addRun(0, 20'000);
	player.moveTo(kFrames / 2);
	CHECK(player.rest().again == Again::AfterTick);
	CHECK(player.covered().end == kFrames);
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
	for (int64_t place = 0; place <= 100 * kSecond; place += kSecond / 2) {
		player.moveTo(place);
		CHECK(player.rest().again == Again::AfterTick);
	}
}

namespace {

// What a timeline pushes for a clip, told by the frames that are at full level.
class Recorder final : public AudioSink {
public:
	void push(const AudioChunk &chunk) noexcept override
	{
		for (uint32_t i = 0; i < chunk.frames; ++i) {
			const Sound sound = Sound::of(chunk.planes[0][i], chunk.planes[1][i], chunk.planes[2][i]);
			if (sound.gain == 1.0f) {
				inOrder = inOrder && (!full.has_value() || sound.frame > *full);
				full = sound.frame;
				++frames;
			}
		}
	}

	std::optional<int64_t> full;
	int64_t frames = 0;
	bool inOrder = true;
};

} // namespace

TEST_CASE("AudioFiller gives a timeline a clip from start to end")
{
	constexpr int64_t kFrames = 5 * kSecond + 345;
	Player player(kFrames);
	player.source.addRun(-300, 100'000);
	player.source.addRun(99'500, kFrames + 700);
	CheckedClipPcm checked(player.source, kFrames);
	AudioTimeline timeline;
	Recorder recorder;
	player.rest();
	player.tick.playing = true;
	for (int64_t place = 0; place < kFrames; place += 960) {
		player.tick.videoTime = 1h + quadTime(place);
		player.tick.position = kClipStart + quadTime(place);
		{
			AudioWindow::Reading reading(player.window, player.tick);
			player.tick.pcm = checked.through(reading);
			REQUIRE(player.tick.pcm != nullptr);
			timeline.tick(player.tick, recorder);
			player.tick.pcm = nullptr;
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
		switch (below(60)) {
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
			player.tick.rate = std::array{1000, 500, 250, -1000}[static_cast<size_t>(below(4))];
			break;
		case 8:
		case 9:
		case 10:
			player.tick.playing = true;
			player.tick.scrubbing = false;
			player.tick.slowMotion = false;
			player.tick.rate = 1000;
			break;
		default:
			break;
		}
		player.tick.videoTime = 1h + step * 20ms;
		player.tick.position = kClipStart + quadTime(place);
		{
			AudioWindow::Reading reading(player.window, player.tick);
			player.tick.pcm = checked.through(reading);
			timeline.tick(player.tick, recorder);
			player.tick.pcm = nullptr;
		}
		place += player.tick.playing ? 960 * player.tick.rate / 1000 : 0;
		place = place < 0 || place >= kFrames ? 0 : place;
		for (int64_t works = below(4); works > 0; --works) {
			// What was decoded before the memory ran out stays, and the rest is decoded anew.
			if (player.filler.work().problem == Problem::OutOfMemory) {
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
		player.tick.position = kClipStart + quadTime(place);
		{
			AudioWindow::Reading reading(player.window, player.tick);
			player.tick.pcm = checked.through(reading);
			timeline.tick(player.tick, recorder);
			if (player.tick.pcm) {
				++plays;
				place = plays % 125 == 0 ? (place + 170'000) % kFrames : (place + 960) % kFrames;
			}
			player.tick.pcm = nullptr;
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

TEST_CASE("AudioFiller allocates nothing while it has nothing to do")
{
	Player player(5 * kSecond);
	player.source.addRun(0, 5 * kSecond);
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
