// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "AllocationCounter.hpp"
#include "FakeClipAudio.hpp"
#include "LogCounter.hpp"
#include "ObsFixture.hpp"
#include "StoredReplays.hpp"

#include "core/AudioDecoder.hpp"
#include "core/AudioTimeline.hpp"
#include "core/Clip.hpp"
#include "core/DecodeFallback.hpp"
#include "core/FrameDecoder.hpp"
#include "core/GopReader.hpp"
#include "core/GopSource.hpp"
#include "core/MediaTime.hpp"
#include "core/Playhead.hpp"
#include "decode/Picture.hpp"
#include "decode/PictureDecoder.hpp"
#include "obs/GpuPictures.hpp"
#include "obs/ReplayPlayer.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <obs.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AudioChunk;
using tapeloop::AudioDecodeStatus;
using tapeloop::AudioRead;
using tapeloop::Clip;
using tapeloop::ClipGops;
using tapeloop::DecodedFrame;
using tapeloop::DecodeFallback;
using tapeloop::DecodeStatus;
using tapeloop::GopRead;
using tapeloop::kGopRetryInterval;
using tapeloop::Nanoseconds;
using tapeloop::ScrubDirection;
using tapeloop::ScrubHolder;
using tapeloop::VideoCodec;
using tapeloop::decode::Picture;
using tapeloop::obs::AudioOutput;
using tapeloop::obs::kMissingAudioTime;
using tapeloop::obs::ReplayPlayer;
using tapeloop::obs::UntilReady;
using tapeloop::test::AllocationCounter;
using tapeloop::test::AllocationFailure;
using tapeloop::test::FakeAudioDecoder;
using tapeloop::test::FakeClipAudio;
using tapeloop::test::FakeClock;
using tapeloop::test::kAllocationFailures;
using tapeloop::test::LogCounter;
using tapeloop::test::ObsFixture;
using tapeloop::test::quadTime;
using tapeloop::test::Sound;
using tapeloop::test::waitFor;

namespace {

// One frame of a 60 Hz canvas.
constexpr Nanoseconds kTick{16'666'667};
constexpr int64_t kSecond = 48'000;
// Of the clips here, which start here.
constexpr int64_t kClipFrames = 5 * kSecond;
constexpr Nanoseconds kClipStart = 10s;
// What was already pushed when something changes has played by then, and so has its fade.
constexpr Nanoseconds kSettled = 60ms;

// Below it a sound is a fade that begins or ends.
constexpr float kLoud = 0.02f;

const Clip &pictures()
{
	static const Clip clip = [] {
		const auto gops = tapeloop::test::makeGops(60, 600);
		return Clip(gops, gops.front()->startTime(), gops.back()->lastTime());
	}();
	return clip;
}

// What a player does with its clip, a letter for each picture decoded and each read of audio,
// and what a test does in the middle of one.
struct Work {
	std::string order;
	std::function<void()> inPicture;
	std::function<void()> inAudio;

	auto audioReads() const { return std::ranges::count(order, 'a'); }
};

class SoundClip final : public tapeloop::GopSource {
public:
	SoundClip(FakeClipAudio &audio, Work &work, bool mayHaveAudio)
		: audio_(audio),
		  work_(work),
		  mayHaveAudio_(mayHaveAudio)
	{
	}

	size_t gopCount() const noexcept override { return gops_.gopCount(); }
	size_t packetCount(size_t gop) const noexcept override { return gops_.packetCount(gop); }
	tapeloop::FrameLocation locate(Nanoseconds t) const noexcept override { return gops_.locate(t); }
	std::vector<Nanoseconds> frameTimes() const override { return gops_.frameTimes(); }
	GopRead read(size_t gop) noexcept override { return gops_.read(gop); }
	AudioRead readAudio(Nanoseconds from, Nanoseconds to) noexcept override
	{
		work_.order += 'a';
		if (work_.inAudio) {
			work_.inAudio();
		}
		return audio_.readAudio(from, to);
	}
	bool mayHaveAudio() noexcept override { return mayHaveAudio_; }

private:
	ClipGops gops_{pictures()};
	FakeClipAudio &audio_;
	Work &work_;
	const bool mayHaveAudio_;
};

// Pictures of two pixels by two, in memory or on a GPU that only its GpuPictures knows of.
class TinyPictures final : public tapeloop::decode::PictureDecoder {
public:
	TinyPictures(Work &work, bool onGpu) : work_(work), onGpu_(onGpu) {}

	DecodeStatus open(VideoCodec, std::span<const uint8_t>) noexcept override { return DecodeStatus::Ok; }
	DecodeStatus send(std::span<const uint8_t>, int64_t pts, int64_t) noexcept override
	{
		inside_ = pts;
		return DecodeStatus::Ok;
	}
	DecodeStatus receive(DecodedFrame &frame) noexcept override
	{
		if (!inside_) {
			return flushed_ ? DecodeStatus::Drained : DecodeStatus::NeedMore;
		}
		frame = {++made_, *std::exchange(inside_, std::nullopt), 0ns, 6};
		return DecodeStatus::Ok;
	}
	DecodeStatus flush() noexcept override
	{
		flushed_ = true;
		return DecodeStatus::Ok;
	}
	void reset() noexcept override
	{
		inside_.reset();
		flushed_ = false;
	}
	void release(const DecodedFrame &) noexcept override {}
	void close() noexcept override { reset(); }

	std::optional<Picture> picture(const DecodedFrame &) const noexcept override
	{
		work_.order += 'p';
		if (work_.inPicture) {
			work_.inPicture();
		}
		Picture picture{.width = 2, .height = 2};
		picture.planes = {bytes_.data(), bytes_.data() + 4, bytes_.data() + 5};
		picture.strides = {2, 1, 1};
		if (onGpu_) {
			picture.texture = work_.order.data();
		}
		return picture;
	}

private:
	Work &work_;
	const bool onGpu_;
	std::optional<int64_t> inside_;
	bool flushed_ = false;
	uint64_t made_ = 0;
	std::array<uint8_t, 6> bytes_{};
};

// Keeps all that it is given, as OBS would play it.
class Speakers final : public tapeloop::AudioSink {
public:
	struct Heard {
		Nanoseconds time{0};
		Sound sound;
	};

	void push(const AudioChunk &chunk) noexcept override
	{
		++chunks;
		if (inPush) {
			inPush();
		}
		end = chunk.time +
		      Nanoseconds{tapeloop::rescale(chunk.frames, {1, static_cast<int32_t>(chunk.sampleRate)},
						    tapeloop::kNanosecondTimebase)};
		if (!keep) {
			return;
		}
		for (uint32_t i = 0; i < chunk.frames; ++i) {
			const Nanoseconds after{tapeloop::rescale(i, {1, static_cast<int32_t>(chunk.sampleRate)},
								  tapeloop::kNanosecondTimebase)};
			heard.push_back({chunk.time + after,
					 Sound::of(chunk.planes[0][i], chunk.planes[1][i], chunk.planes[2][i])});
		}
	}

	// How long there was something to hear from one time to another.
	Nanoseconds loud(Nanoseconds from, Nanoseconds to = Nanoseconds::max()) const
	{
		Nanoseconds total{0};
		for (size_t i = 1; i < heard.size(); ++i) {
			if (heard[i].time >= from && heard[i].time < to && heard[i - 1].sound.gain > kLoud) {
				total += std::min(heard[i].time - heard[i - 1].time, Nanoseconds{100us});
			}
		}
		return total;
	}

	float loudest(Nanoseconds from) const
	{
		float gain = 0.0f;
		for (const Heard &sample : heard) {
			gain = sample.time >= from ? std::max(gain, sample.sound.gain) : gain;
		}
		return gain;
	}

	// The steps that would click: of the level, or to another place of the clip.
	int64_t clicks() const
	{
		int64_t count = 0;
		Heard last;
		for (const Heard &now : heard) {
			if (now.time - last.time > 1ms) {
				count += last.sound.gain > kLoud ? 1 : 0;
				last = {};
			}
			const bool jumped = last.sound.gain > kLoud && now.sound.gain > kLoud &&
					    std::abs(now.sound.frame - last.sound.frame - 1) > 2;
			count += jumped || std::abs(now.sound.gain - last.sound.gain) > 0.0075f ? 1 : 0;
			last = now;
		}
		return count;
	}

	std::vector<Heard> heard;
	bool keep = true;
	std::function<void()> inPush;
	std::atomic<int64_t> chunks{0};
	Nanoseconds end = Nanoseconds::min();
};

// A player that is ticked as OBS does it, on a clock that only moves with the ticks unless it is
// given another.
struct Playback {
	struct Tick {
		Nanoseconds video{0};
		Nanoseconds place{0};
		int32_t rate = 0;
	};

	explicit Playback(tapeloop::obs::GpuPictures *gpu = nullptr, Nanoseconds (*clock)() noexcept = FakeClock::read)
		: player([this, gpu](bool) { return std::make_unique<TinyPictures>(work, gpu != nullptr); }, {}, gpu,
			 clock,
			 [this]() -> std::unique_ptr<tapeloop::AudioDecoder> {
				 ++audioDecoders;
				 if (makeAudioDecoder) {
					 return makeAudioDecoder();
				 }
				 auto decoder = std::make_unique<FakeAudioDecoder>();
				 decoder->faults = decoderFaults;
				 return decoder;
			 })
	{
		FakeClock::now = 1000s;
		audio.addRun(0, kClipFrames);
		REQUIRE(player.resetAudio(48'000));
	}

	uint64_t load(UntilReady untilReady = UntilReady::DrawNothing) { return load(audio, untilReady); }
	uint64_t load(FakeClipAudio &from, UntilReady untilReady = UntilReady::DrawNothing)
	{
		const uint64_t clip = player.load(std::make_unique<SoundClip>(from, work, mayHaveAudio), untilReady);
		REQUIRE(clip != 0);
		return clip;
	}

	void tickOnly(Nanoseconds elapsed = kTick)
	{
		video += kTick;
		FakeClock::now += kTick;
		const AudioOutput output{video, kTick, &speakers};
		player.tick(elapsed, &output);
		const auto state = player.state();
		ticks.push_back({video, state.position - kClipStart, state.playing ? state.rate : 0});
	}
	// Each tick with all that there is to decode done before the next.
	void run(Nanoseconds time)
	{
		for (const Nanoseconds end = video + time; video < end;) {
			tickOnly();
			while (player.decodeNext()) {
			}
		}
	}

	// The samples that are not what the playhead was on when they played.
	int64_t misplaced(Nanoseconds from, Nanoseconds to = Nanoseconds::max()) const
	{
		int64_t count = 0;
		size_t tick = 0;
		for (const Speakers::Heard &sample : speakers.heard) {
			if (sample.time < from || sample.time >= to || sample.sound.gain < kLoud) {
				continue;
			}
			while (tick + 1 < ticks.size() && ticks[tick + 1].video <= sample.time) {
				++tick;
			}
			const Nanoseconds place =
				ticks[tick].place + (sample.time - ticks[tick].video) * ticks[tick].rate / 1000;
			count += std::chrono::abs(quadTime(sample.sound.frame) - place) > 100us ? 1 : 0;
		}
		return count;
	}

	Work work;
	FakeClipAudio audio{kClipStart};
	// What the clips loaded from now on say of theirs.
	bool mayHaveAudio = true;
	int audioDecoders = 0;
	std::function<std::unique_ptr<tapeloop::AudioDecoder>()> makeAudioDecoder;
	std::vector<FakeAudioDecoder::Fault> decoderFaults;
	Speakers speakers;
	Nanoseconds video = 500s;
	std::vector<Tick> ticks;
	ReplayPlayer player;
};

TEST_CASE("a replay player is silent until its audio starts", "[obs][player][audio]")
{
	Playback playback;
	ReplayPlayer &player = playback.player;
	playback.load();
	player.play();
	playback.run(1s);
	CHECK(playback.speakers.chunks == 0);
	CHECK(playback.work.audioReads() == 0);
	CHECK(playback.audioDecoders == 0);
	CHECK(player.audioBytes() == 0);
	const size_t pictures = player.cacheBytes();
	CHECK(pictures > 0);
	REQUIRE(player.audioEnd());
	CHECK(*player.audioEnd() <= playback.video);

	player.startAudio(1.0f);
	CHECK_FALSE(player.audioEnd());
	const Nanoseconds started = playback.video;
	playback.run(1s);
	CHECK(playback.speakers.loud(started) > 900ms);
	CHECK(playback.misplaced(started) == 0);
	CHECK(playback.audioDecoders == 1);
	CHECK(player.audioBytes() > 4 * sizeof(float) * kSecond);
	CHECK(player.cacheBytes() == pictures + player.audioBytes());
	const size_t bytes = player.audioBytes();

	// The next clip has the audio on too, and what it takes goes with one that has not.
	playback.load();
	REQUIRE(player.decodeNext());
	CHECK(player.audioBytes() == bytes);
	playback.run(100ms);
	CHECK(player.audioBytes() == bytes);
	player.stopAudio();
	playback.run(100ms);
	CHECK(player.audioBytes() == bytes);
	playback.load();
	playback.run(100ms);
	CHECK(player.audioBytes() == 0);
}

TEST_CASE("a replay player without an output for its audio reads none of it", "[obs][player][audio]")
{
	Playback playback;
	ReplayPlayer &player = playback.player;
	playback.load();
	player.startAudio(1.0f);
	player.play();
	const AudioOutput noSink{playback.video, kTick, nullptr};
	for (int tick = 0; tick < 10; ++tick) {
		player.tick(kTick, tick % 2 == 0 ? nullptr : &noSink);
		while (player.decodeNext()) {
		}
	}
	CHECK(playback.work.audioReads() == 0);
	playback.run(200ms);
	CHECK(playback.speakers.loud(0ns) > 100ms);
}

TEST_CASE("a replay player plays the audio of the frame it shows", "[obs][player][audio]")
{
	Playback playback;
	ReplayPlayer &player = playback.player;
	Speakers &speakers = playback.speakers;
	player.startAudio(1.0f);
	playback.load();

	// What was heard once the player had done what it was told last.
	const auto after = [&](Nanoseconds time) {
		const Nanoseconds from = playback.video + kSettled;
		playback.run(time);
		CHECK(playback.misplaced(from, playback.video) == 0);
		return speakers.loud(from, playback.video);
	};
	const Nanoseconds all = 500ms - kSettled - 10ms;

	// Paused it is ready, but nothing is heard.
	CHECK(after(500ms) == 0ns);
	CHECK(playback.work.audioReads() > 0);
	CHECK(speakers.chunks == 0);
	player.play();
	// It is heard from its first frame on, but for the fade.
	const Nanoseconds played = playback.video;
	playback.run(2s);
	CHECK(playback.misplaced(played) == 0);
	CHECK(speakers.loud(played, playback.video) > 1950ms);

	player.pause();
	CHECK(after(500ms) == 0ns);
	player.play();
	CHECK(after(500ms) >= all);
	player.seekFromStart(4s);
	CHECK(after(500ms) >= all);
	// As a loop does it at the end of a replay.
	player.seekFromStart(0ns);
	player.play();
	CHECK(after(500ms) >= all);

	player.holdScrub(ScrubHolder::Hotkeys, ScrubDirection::Forward);
	CHECK(after(500ms) == 0ns);
	player.releaseScrub(ScrubHolder::Hotkeys, ScrubDirection::Forward);
	player.play();
	CHECK(after(500ms) >= all);
	for (const int32_t rate : {2000, -1000, 500}) {
		CAPTURE(rate);
		player.setRate(rate);
		CHECK(after(500ms) == 0ns);
	}
	player.startAudio(1.0f, true);
	CHECK(after(500ms) >= all);
	player.normalSpeed();
	CHECK(after(500ms) >= all);

	// To the last frame, where the audio ends with it.
	player.seekFromStart(4s);
	playback.run(2s);
	CHECK(player.state().ended);
	CHECK(after(500ms) == 0ns);
	CHECK(speakers.clicks() == 0);
}

TEST_CASE("the audio of a replay starts at its level and moves to the next ones", "[obs][player][audio]")
{
	Playback playback;
	ReplayPlayer &player = playback.player;
	Speakers &speakers = playback.speakers;
	playback.load();
	player.startAudio(1.0f);
	player.play();
	playback.run(300ms);
	CHECK(speakers.loudest(0ns) == 1.0f);

	// While it plays it moves there without a step.
	player.setAudioGain(0.25f);
	playback.run(kSettled);
	Nanoseconds from = playback.video;
	playback.run(300ms);
	CHECK(speakers.loudest(from) == 0.25f);
	player.setAudioGain(1.0f);
	playback.run(300ms);
	CHECK(speakers.loudest(from) == 1.0f);
	CHECK(speakers.clicks() == 0);

	// Another airing has its own from the start, whatever the last one had.
	player.stopAudio();
	playback.run(200ms);
	player.startAudio(0.5f);
	from = playback.video;
	playback.run(300ms);
	CHECK(speakers.loudest(from) == 0.5f);

	// And so has another clip.
	player.stopAudio();
	playback.run(200ms);
	playback.load();
	player.startAudio(0.125f);
	player.play();
	from = playback.video;
	playback.run(300ms);
	CHECK(speakers.loudest(from) == 0.125f);

	// Even with no silence between the two. The second run of this one tells it apart.
	FakeClipAudio next(kClipStart);
	next.addRun(0, 960);
	next.addRun(960, kClipFrames);
	playback.load(next);
	player.startAudio(0.03125f);
	player.play();
	playback.run(300ms);
	float loudest = 0.0f;
	for (const Speakers::Heard &sample : speakers.heard) {
		loudest = sample.sound.run == 1 ? std::max(loudest, sample.sound.gain) : loudest;
	}
	CHECK(loudest == 0.03125f);
	CHECK(speakers.clicks() == 0);
}

TEST_CASE("the audio of a replay fades out and says when it has ended", "[obs][player][audio]")
{
	Playback playback;
	ReplayPlayer &player = playback.player;
	Speakers &speakers = playback.speakers;
	playback.load();
	player.startAudio(1.0f);
	player.play();
	playback.run(500ms);
	CHECK_FALSE(player.audioEnd());

	const bool another = GENERATE(false, true);
	CAPTURE(another);
	player.stopAudio();
	// Its end is not known before it was pushed.
	CHECK_FALSE(player.audioEnd());
	if (another) {
		playback.load();
	}
	playback.tickOnly();
	REQUIRE(player.audioEnd());
	const Nanoseconds end = *player.audioEnd();
	CHECK(std::chrono::abs(end - speakers.end) < 1us);
	CHECK(end > playback.video);
	CHECK(speakers.loud(playback.video - 20ms) > 20ms);
	CHECK(speakers.clicks() == 0);
	CHECK(speakers.heard.back().sound.gain == 0.0f);

	const int64_t chunks = speakers.chunks;
	playback.run(300ms);
	CHECK(speakers.chunks == chunks);
	CHECK(player.audioEnd() == end);
	CHECK(end < playback.video);
}

TEST_CASE("a tick without an output ends the wait for the fade of a replay", "[obs][player][audio]")
{
	Playback playback;
	ReplayPlayer &player = playback.player;
	Speakers &speakers = playback.speakers;
	playback.load();
	player.startAudio(1.0f);
	player.play();
	playback.run(500ms);
	player.stopAudio();
	REQUIRE_FALSE(player.audioEnd());

	const Nanoseconds pushed = speakers.end;
	player.tick(kTick);
	REQUIRE(player.audioEnd());
	CHECK(std::chrono::abs(*player.audioEnd() - pushed) < 1us);

	playback.tickOnly();
	CHECK(speakers.end > pushed);
	REQUIRE(player.audioEnd());
	CHECK(std::chrono::abs(*player.audioEnd() - speakers.end) < 1us);
	CHECK(speakers.heard.back().sound.gain == 0.0f);
}

TEST_CASE("the end of the audio of a replay is not known during the ticks that push it", "[obs][player][audio]")
{
	Playback playback;
	ReplayPlayer &player = playback.player;
	Speakers &speakers = playback.speakers;
	playback.load();
	player.startAudio(1.0f);
	player.play();
	playback.run(200ms);
	player.stopAudio();
	playback.run(200ms);
	REQUIRE(player.audioEnd());

	// What another thread could do meanwhile.
	int64_t ends = 0;
	speakers.inPush = [&] {
		player.stopAudio();
		ends += player.audioEnd() ? 1 : 0;
	};
	const int64_t before = speakers.chunks;
	player.startAudio(1.0f);
	playback.tickOnly();
	const int64_t first = speakers.chunks;
	REQUIRE(first > before);
	CHECK(ends == 0);
	CHECK_FALSE(player.audioEnd());

	// The fade.
	playback.tickOnly();
	CHECK(speakers.chunks > first);
	CHECK(ends == 0);
	REQUIRE(player.audioEnd());
	CHECK(std::chrono::abs(*player.audioEnd() - speakers.end) < 1us);
}

TEST_CASE("the pictures of a replay wait for one piece of audio at most", "[obs][player][audio]")
{
	Playback playback;
	ReplayPlayer &player = playback.player;
	std::string &order = playback.work.order;
	playback.load();
	player.startAudio(1.0f);
	playback.tickOnly();

	// Once all there is to do together, the picture goes first.
	REQUIRE(player.decodeNext());
	CHECK(order == "pa");
	order.clear();
	REQUIRE(player.decodeNext());
	CHECK(order == "a");

	// A frame that a tick asks for in the middle of a piece is next.
	order.clear();
	playback.work.inAudio = [&] {
		playback.work.inAudio = nullptr;
		player.step(1);
		playback.tickOnly();
	};
	REQUIRE(player.decodeNext());
	CHECK(order == "a");
	REQUIRE(player.decodeNext());
	CHECK(order == "apa");
	while (player.decodeNext()) {
		CHECK(order.size() <= 8);
	}
	// A second of audio, in pieces of 0.2 s.
	CHECK(playback.audio.reads.size() >= 5);
	CHECK(playback.audio.reads.size() <= 7);
}

TEST_CASE("a replay player looks at the audio only when there is some to get", "[obs][player][audio]")
{
	Playback playback;
	ReplayPlayer &player = playback.player;
	std::string &order = playback.work.order;
	playback.load();
	player.startAudio(1.0f);

	SECTION("a second of it is ready")
	{
		playback.run(100ms);
		order.clear();
		for (int tick = 0; tick < 30; ++tick) {
			playback.tickOnly();
			CHECK_FALSE(player.decodeNext());
		}
		// It goes on when the playhead has left room for a piece.
		player.play();
		int passes = 0;
		for (int tick = 0; tick < 60; ++tick) {
			playback.tickOnly();
			while (player.decodeNext()) {
				++passes;
			}
		}
		CHECK(playback.work.audioReads() >= 4);
		CHECK(playback.work.audioReads() <= 6);
		// One for each picture, and one after each piece to see whether there is more.
		CHECK(passes <= 60 + playback.work.audioReads());

		// Nor at the end, where there is no more of it.
		player.seekFromStart(4s);
		playback.run(2s);
		REQUIRE(player.state().ended);
		player.seekFromStart(4900ms);
		playback.run(100ms);
		for (int tick = 0; tick < 30; ++tick) {
			playback.tickOnly();
			CHECK_FALSE(player.decodeNext());
		}
	}

	SECTION("it cannot be read yet")
	{
		playback.audio.faults = {{0, kClipFrames, false, 2}};
		playback.tickOnly();
		REQUIRE(player.decodeNext());
		CHECK(order == "pa");
		CHECK_FALSE(player.decodeNext());
		// The ticks ask for it again, and do not hurry it.
		playback.run(kGopRetryInterval / 2);
		CHECK(order == "pa");
		playback.run(kGopRetryInterval);
		CHECK(order == "paa");
		playback.run(kGopRetryInterval);
		CHECK(playback.work.audioReads() >= 7);
		player.play();
		playback.run(200ms);
		CHECK(playback.speakers.loud(0ns) > 150ms);
	}

	SECTION("the clip has none")
	{
		FakeClipAudio none(kClipStart);
		playback.load(none);
		playback.run(100ms);
		order.clear();
		for (int tick = 0; tick < 30; ++tick) {
			playback.tickOnly();
			CHECK_FALSE(player.decodeNext());
		}
		CHECK(order.empty());
		CHECK(playback.speakers.chunks == 0);
		CHECK(player.audioBytes() == 0);
		// The next one may.
		playback.load();
		player.play();
		playback.run(200ms);
		CHECK(playback.speakers.loud(0ns) > 100ms);
	}

	SECTION("there is no clip any more")
	{
		playback.run(100ms);
		REQUIRE(player.load(nullptr));
		playback.run(100ms);
		order.clear();
		for (int tick = 0; tick < 30; ++tick) {
			playback.tickOnly();
			CHECK_FALSE(player.decodeNext());
		}
		CHECK(order.empty());
	}
}

TEST_CASE("a replay player keeps to the audio of its clip", "[obs][player][audio]")
{
	Playback playback;
	ReplayPlayer &player = playback.player;
	// Its second run tells it from the first clip.
	FakeClipAudio next(kClipStart);
	next.addRun(0, 960);
	next.addRun(960, kClipFrames);
	const UntilReady untilReady = GENERATE(UntilReady::DrawNothing, UntilReady::HoldPicture);
	const bool ticked = GENERATE(false, true);
	const int piece = GENERATE(1, 2, 5, 6);
	CAPTURE(untilReady == UntilReady::HoldPicture, ticked, piece);

	playback.load();
	player.startAudio(1.0f);
	player.play();
	int reads = 0;
	Nanoseconds loaded{0};
	playback.work.inAudio = [&] {
		if (++reads != piece) {
			return;
		}
		playback.load(next, untilReady);
		player.play();
		if (ticked) {
			playback.tickOnly();
		}
		loaded = playback.video;
	};
	playback.run(1s);
	REQUIRE(loaded > 0ns);
	const Nanoseconds from = loaded + kTick + kSettled;
	int64_t others = 0;
	for (const Speakers::Heard &sample : playback.speakers.heard) {
		others += sample.time >= from && sample.sound.gain > kLoud && sample.sound.run != 1 ? 1 : 0;
	}
	CHECK(others == 0);
	CHECK(playback.misplaced(from) == 0);
	CHECK(playback.speakers.loud(from) > 600ms);
	CHECK(playback.speakers.clicks() == 0);
}

TEST_CASE("a replay player says once why part of its audio does not play", "[obs][player][audio]")
{
	Playback playback;
	ReplayPlayer &player = playback.player;
	player.startAudio(1.0f);

	SECTION("it is damaged")
	{
		LogCounter counter("Part of the audio of a replay does not play");
		playback.audio.faults = {{kSecond, kSecond + 100, true}, {3 * kSecond, 3 * kSecond + 100, true}};
		const uint64_t clip = playback.load();
		CHECK(player.unplayableAudioClip() == 0);
		player.play();
		playback.run(4s);
		CHECK(counter.lines == 1);
		CHECK(player.unplayableAudioClip() == clip);
		CHECK(counter.level == LOG_WARNING);
		CHECK(counter.lastHolds("it is broken"));
		CHECK(playback.speakers.loud(0ns) > 3s);
		const uint64_t next = playback.load();
		CHECK(player.unplayableAudioClip() == clip);
		player.play();
		playback.run(2s);
		CHECK(counter.lines == 2);
		CHECK(player.unplayableAudioClip() == next);
	}

	SECTION("it cannot be decoded")
	{
		LogCounter counter("Part of the audio of a replay does not play");
		playback.decoderFaults.push_back({kSecond, AudioDecodeStatus::Unsupported});
		const uint64_t clip = playback.load();
		player.play();
		playback.run(2s);
		CHECK(counter.lines == 1);
		CHECK(counter.level == LOG_WARNING);
		CHECK(player.unplayableAudioClip() == clip);
	}

	SECTION("it cannot be read yet")
	{
		// The pictures' line has the same format.
		LogCounter counter("[tapeloop] %s: %s");
		playback.audio.faults = {{0, kClipFrames}};
		playback.load();
		playback.run(50s);
		CHECK(playback.work.audioReads() > 20);
		CHECK(counter.lines == 1);
		// It is no error: the files of a replay just marked are on their way.
		CHECK(counter.level == LOG_INFO);
		CHECK(counter.lastHolds("does not play until it can: it is away"));
		playback.run(20s);
		CHECK(counter.lines == 2);
		CHECK(counter.lastHolds("more times"));
		CHECK(player.unplayableAudioClip() == 0);
	}
}

TEST_CASE("a replay player tells audio that is missing for two seconds", "[obs][player][audio]")
{
	Playback playback;
	ReplayPlayer &player = playback.player;
	FakeClipAudio &audio = playback.audio;
	const std::vector<FakeClipAudio::Fault> all{{0, kClipFrames}};
	player.startAudio(1.0f);
	// Whether any tick of it told a clip.
	const auto told = [&](Nanoseconds time) {
		bool any = false;
		for (const Nanoseconds end = playback.video + time; playback.video < end;) {
			playback.run(kTick);
			any = any || player.unplayableAudioClip() != 0;
		}
		return any;
	};
	const auto withoutReading = [&](Nanoseconds time) {
		for (const Nanoseconds end = playback.video + time; playback.video < end;) {
			playback.tickOnly();
		}
	};

	SECTION("until some is read again")
	{
		audio.faults = all;
		const uint64_t clip = playback.load();
		player.play();
		CHECK_FALSE(told(kMissingAudioTime - 50ms));
		CHECK(told(100ms));
		CHECK(player.unplayableAudioClip() == clip);
		playback.run(500ms);
		CHECK(player.unplayableAudioClip() == clip);

		audio.faults.clear();
		const Nanoseconds back = playback.video;
		playback.run(kGopRetryInterval + 50ms);
		CHECK(player.unplayableAudioClip() == 0);
		CHECK_FALSE(told(1s));
		CHECK(playback.speakers.loud(back) > 900ms);
	}

	SECTION("on end")
	{
		// Two seconds and a half in all.
		audio.faults = {{0, 5 * kSecond / 4}, {9 * kSecond / 4, 7 * kSecond / 2}};
		playback.load();
		player.play();
		CHECK_FALSE(told(4500ms));
		CHECK(playback.speakers.loud(0ns) > 900ms);
		CHECK(playback.speakers.loud(0ns) < 2100ms);
	}

	SECTION("while it should be heard")
	{
		const auto silence = GENERATE(values<void (*)(ReplayPlayer &)>({
			[](ReplayPlayer &still) { still.pause(); },
			[](ReplayPlayer &fast) { fast.setRate(2000); },
			[](ReplayPlayer &slow) { slow.setRate(200); },
			[](ReplayPlayer &reversed) {
				reversed.seekFromStart(4900ms);
				reversed.setRate(-1000);
			},
			[](ReplayPlayer &scrubbed) {
				scrubbed.holdScrub(ScrubHolder::Hotkeys, ScrubDirection::Forward);
			},
			[](ReplayPlayer &off) { off.stopAudio(); },
		}));
		audio.faults = all;
		player.startAudio(1.0f, true);
		const uint64_t clip = playback.load();
		player.play();
		CHECK_FALSE(told(1500ms));
		player.seekFromStart(0ns);
		silence(player);
		CHECK_FALSE(told(2300ms));

		player.releaseScrub(ScrubHolder::Hotkeys, ScrubDirection::Forward);
		player.startAudio(1.0f, true);
		player.setRate(500);
		player.seekFromStart(0ns);
		player.play();
		CHECK_FALSE(told(kMissingAudioTime - 50ms));
		CHECK(told(100ms));
		CHECK(player.unplayableAudioClip() == clip);
	}

	SECTION("and not what the clip has none of")
	{
		FakeClipAudio other(kClipStart);
		if (GENERATE(false, true)) {
			other.addRun(4 * kSecond, kClipFrames);
		}
		playback.load(other);
		player.play();
		CHECK_FALSE(told(4500ms));
	}

	SECTION("until the clip turns out to have none")
	{
		FakeClipAudio none(kClipStart);
		const uint64_t clip = playback.load(none);
		player.play();
		withoutReading(kMissingAudioTime + 50ms);
		CHECK(player.unplayableAudioClip() == clip);
		playback.run(2 * kTick);
		CHECK(player.unplayableAudioClip() == 0);
		CHECK_FALSE(told(kMissingAudioTime + 100ms));
	}

	SECTION("and not of a clip that is known to have none")
	{
		audio.faults = all;
		const uint64_t gone = playback.load();
		player.play();
		playback.run(kMissingAudioTime + 50ms);
		CHECK(player.unplayableAudioClip() == gone);
		const auto reads = playback.work.audioReads();

		FakeClipAudio none(kClipStart);
		playback.mayHaveAudio = false;
		playback.load(none);
		player.play();
		playback.tickOnly();
		CHECK(player.unplayableAudioClip() == 0);
		withoutReading(kMissingAudioTime + 50ms);
		CHECK(player.unplayableAudioClip() == 0);
		CHECK_FALSE(told(1s));
		CHECK(playback.work.audioReads() == reads);

		playback.mayHaveAudio = true;
		const uint64_t next = playback.load();
		player.play();
		playback.run(kMissingAudioTime + 50ms);
		CHECK(player.unplayableAudioClip() == next);
	}

	SECTION("and for good when it turns out damaged")
	{
		audio.faults = {{0, kClipFrames, true}};
		const uint64_t clip = playback.load();
		player.play();
		withoutReading(kMissingAudioTime + 50ms);
		for (const Nanoseconds end = playback.video + 1s; playback.video < end;) {
			CHECK(player.unplayableAudioClip() == clip);
			playback.run(kTick);
		}
	}

	SECTION("of one clip")
	{
		audio.faults = all;
		playback.load();
		player.play();
		CHECK_FALSE(told(kMissingAudioTime - 100ms));
		const uint64_t next = playback.load();
		player.play();
		CHECK_FALSE(told(kMissingAudioTime - 50ms));
		CHECK(told(100ms));
		CHECK(player.unplayableAudioClip() == next);
	}

	SECTION("also after a clip that was damaged")
	{
		audio.faults = {{0, kClipFrames, true}};
		const uint64_t damaged = playback.load();
		player.play();
		playback.run(1s);
		CHECK(player.unplayableAudioClip() == damaged);

		audio.faults = all;
		const uint64_t gone = playback.load();
		player.play();
		playback.run(kMissingAudioTime - 50ms);
		CHECK(player.unplayableAudioClip() == damaged);
		playback.run(100ms);
		CHECK(player.unplayableAudioClip() == gone);
	}

	SECTION("also when a read does not return")
	{
		const uint64_t clip = playback.load();
		player.play();
		withoutReading(kMissingAudioTime - 50ms);
		CHECK(player.unplayableAudioClip() == 0);
		withoutReading(100ms);
		CHECK(player.unplayableAudioClip() == clip);
		playback.run(100ms);
		CHECK(player.unplayableAudioClip() == 0);
	}

	SECTION("and once it is off, for as long as the clip is there")
	{
		audio.faults = {{0, 5 * kSecond / 2}};
		const uint64_t clip = playback.load();
		player.play();
		playback.run(kMissingAudioTime + 100ms);
		CHECK(player.unplayableAudioClip() == clip);
		player.stopAudio();
		playback.run(1s);
		CHECK(player.unplayableAudioClip() == clip);
	}
}

TEST_CASE("a replay without a decoder for its audio plays silent", "[obs][player][audio]")
{
	Playback playback;
	ReplayPlayer &player = playback.player;
	LogCounter counter("because no decoder could be made for it");
	const bool throws = GENERATE(false, true);
	CAPTURE(throws);
	playback.makeAudioDecoder = [&]() -> std::unique_ptr<tapeloop::AudioDecoder> {
		// A slow one, during which the source goes on.
		playback.tickOnly();
		if (throws) {
			throw std::runtime_error("no");
		}
		return nullptr;
	};
	player.startAudio(1.0f);
	const uint64_t clip = playback.load();
	player.play();
	playback.run(1s);
	CHECK(playback.audioDecoders == 1);
	CHECK(counter.lines == 1);
	CHECK(player.unplayableAudioClip() == clip);
	CHECK(playback.speakers.chunks == 0);
	CHECK(std::ranges::count(playback.work.order, 'p') > 50);

	// The next clip asks for one again.
	playback.makeAudioDecoder = nullptr;
	playback.load();
	player.play();
	playback.run(1s);
	CHECK(playback.audioDecoders == 2);
	CHECK(counter.lines == 1);
	CHECK(player.unplayableAudioClip() == clip);
	CHECK(playback.speakers.loud(0ns) > 900ms);
	// And later ones keep it.
	playback.load();
	playback.run(100ms);
	CHECK(playback.audioDecoders == 2);
}

TEST_CASE("a replay plays its audio once there is memory for its decoder", "[obs][player][audio]")
{
	Playback playback;
	ReplayPlayer &player = playback.player;
	// The pictures' line has the same format.
	LogCounter counter("[tapeloop] %s: %s");
	LogCounter without("because no decoder could be made for it");
	bool fails = true;
	playback.makeAudioDecoder = [&]() -> std::unique_ptr<tapeloop::AudioDecoder> {
		if (fails) {
			throw std::bad_alloc();
		}
		return std::make_unique<FakeAudioDecoder>();
	};
	player.startAudio(1.0f);
	const uint64_t clip = playback.load();
	player.play();

	SECTION("which comes back")
	{
		playback.run(100ms);
		CHECK(playback.audioDecoders == 1);
		CHECK(counter.lines == 1);
		CHECK(counter.level == LOG_INFO);
		CHECK(counter.lastHolds("does not play until it can: out of memory"));
		CHECK(playback.speakers.loud(0ns) == 0ns);
		fails = false;
		const Nanoseconds from = playback.video + kGopRetryInterval;
		playback.run(2s);
		CHECK(playback.audioDecoders == 2);
		CHECK(counter.lines == 1);
		CHECK(playback.speakers.loud(from) > 1700ms);
		CHECK(playback.speakers.clicks() == 0);
		CHECK(player.unplayableAudioClip() == 0);
	}

	SECTION("which does not come back")
	{
		playback.run(kMissingAudioTime - 50ms);
		CHECK(player.unplayableAudioClip() == 0);
		playback.run(100ms);
		CHECK(player.unplayableAudioClip() == clip);
		playback.run(50s - kMissingAudioTime - 50ms);
		// Four times a second, each at the tick after its time.
		CHECK(playback.audioDecoders > 180);
		CHECK(playback.audioDecoders <= 201);
		CHECK(counter.lines == 1);
		playback.run(20s);
		CHECK(counter.lines == 2);
		CHECK(counter.lastHolds("more times"));
		CHECK(playback.speakers.chunks == 0);
	}

	SECTION("which takes long to say that it is out")
	{
		const auto [took, pause] = GENERATE(table<Nanoseconds, Nanoseconds>({{1s, 4s}, {10s, 30s}}));
		CAPTURE(took);
		playback.makeAudioDecoder = [&, slow = took]() -> std::unique_ptr<tapeloop::AudioDecoder> {
			FakeClock::now += slow;
			throw std::bad_alloc();
		};
		playback.run(pause - 100ms);
		CHECK(playback.audioDecoders == 1);
		playback.run(200ms);
		CHECK(playback.audioDecoders == 2);
	}

	SECTION("and another clip does not wait for the last one")
	{
		playback.tickOnly();
		while (player.decodeNext()) {
		}
		REQUIRE(playback.audioDecoders == 1);
		fails = false;
		playback.load();
		playback.tickOnly();
		while (player.decodeNext()) {
		}
		CHECK(playback.audioDecoders == 2);
		CHECK_FALSE(playback.audio.reads.empty());
	}

	CHECK(without.lines == 0);
}

TEST_CASE("a replay keeps the audio decoder it made when memory ran out after it", "[obs][player][audio]")
{
	if (!kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	Playback playback;
	ReplayPlayer &player = playback.player;
	LogCounter counter("[tapeloop] %s: %s");
	std::optional<AllocationFailure> failure;
	playback.makeAudioDecoder = [&]() -> std::unique_ptr<tapeloop::AudioDecoder> {
		auto decoder = std::make_unique<FakeAudioDecoder>();
		// The first allocation that the player does with it.
		failure.emplace();
		return decoder;
	};
	player.startAudio(1.0f);
	playback.load();
	player.play();
	playback.run(100ms);
	REQUIRE(failure);
	CHECK(failure->triggered());
	failure.reset();
	CHECK(counter.lines == 1);
	CHECK(counter.lastHolds("out of memory"));
	CHECK(playback.audio.reads.empty());
	CHECK(playback.speakers.loud(0ns) == 0ns);

	playback.run(1s);
	CHECK(playback.audioDecoders == 1);
	CHECK(counter.lines == 1);
	CHECK(playback.speakers.loud(0ns) > 700ms);
}

// Never has room for a picture.
class NoGpuPictures final : public tapeloop::obs::GpuPictures {
public:
	bool prepare(uint32_t, uint32_t) noexcept override
	{
		++prepares;
		return false;
	}
	DecodeFallback refusal() const noexcept override
	{
		return prepares > 0 ? DecodeFallback::TexturesFailed : DecodeFallback::None;
	}
	bool publish(const Picture &, Tag) noexcept override { return false; }
	std::optional<Tag> latch() noexcept override { return std::nullopt; }
	bool draw(tapeloop::obs::PictureRenderer &, uint32_t, uint32_t) noexcept override { return false; }
	uint64_t generation() const noexcept override { return 1; }

	int prepares = 0;
};

TEST_CASE_METHOD(ObsFixture, "the audio of a replay goes on when its pictures move to memory", "[obs][player][audio]")
{
	NoGpuPictures gpu;
	Playback playback(&gpu);
	ReplayPlayer &player = playback.player;
	LogCounter counter("cannot show pictures decoded on the GPU");
	player.startAudio(1.0f);
	// Ready before the tick that finds there is no room for the pictures.
	playback.load();
	const Nanoseconds from = playback.video;
	playback.tickOnly();
	while (player.decodeNext()) {
	}
	const size_t reads = playback.audio.reads.size();
	CHECK(reads >= 5);
	CHECK(gpu.prepares == 0);
	playback.run(100ms);
	CHECK(gpu.prepares > 0);
	CHECK(counter.lines == 1);
	CHECK(playback.audio.reads.size() == reads);
	player.play();
	playback.run(1s);
	CHECK(playback.audioDecoders == 1);
	CHECK(playback.misplaced(from) == 0);
	CHECK(playback.speakers.loud(from) > 950ms);
	CHECK(playback.speakers.clicks() == 0);
}

TEST_CASE("the audio of a replay allocates nothing in the tick", "[obs][player][audio]")
{
	if (!tapeloop::test::kAllocationHooks) {
		SKIP("allocations cannot be counted in this build");
	}
	Playback playback;
	ReplayPlayer &player = playback.player;
	playback.speakers.keep = false;
	size_t allocations = 0;
	Nanoseconds video = playback.video;
	const auto run = [&](int ticks) {
		for (int tick = 0; tick < ticks; ++tick) {
			video += kTick;
			FakeClock::now += kTick;
			const AudioOutput output{video, kTick, &playback.speakers};
			{
				const AllocationCounter counter;
				player.tick(kTick, &output);
				allocations += counter.count();
			}
			while (player.decodeNext()) {
			}
		}
	};
	// The first tick of a clip takes the memory for its frame times over.
	playback.load();
	run(1);
	player.startAudio(1.0f, true);
	player.play();
	run(60);
	player.setAudioGain(0.5f);
	player.seekFromStart(3s);
	run(60);
	player.setRate(500);
	run(60);
	player.pause();
	run(5);
	player.normalSpeed();
	player.play();
	run(60);
	player.stopAudio();
	run(5);
	CHECK(playback.speakers.chunks > 200);
	CHECK(allocations == 0);
}

TEST_CASE("a replay player starts anew when the audio of OBS does", "[obs][player][audio]")
{
	Playback playback;
	ReplayPlayer &player = playback.player;
	playback.load();
	player.startAudio(1.0f);
	player.play();
	playback.run(500ms);

	// How long what is pushed goes on past what is heard.
	const auto tail = [&] {
		const Nanoseconds before = playback.video;
		player.stopAudio();
		playback.run(100ms);
		return player.audioEnd().value_or(before) - before - playback.speakers.loud(before);
	};

	// What was pushed before is not part of the audio that starts again.
	REQUIRE(player.resetAudio(44'100));
	const Nanoseconds from = playback.video + kTick;
	playback.speakers.heard.clear();
	playback.run(500ms);
	CHECK(playback.speakers.loud(from) > 450ms);
	CHECK(playback.misplaced(from) == 0);
	CHECK(playback.speakers.heard.front().time < from + 2 * kTick);
	CHECK(playback.speakers.clicks() == 0);

	// OBS resamples to 44.1 kHz, which needs more after it to give out the last of it.
	const Nanoseconds resampled = tail();
	REQUIRE(player.resetAudio(48'000));
	playback.run(kTick);
	CHECK(player.audioEnd() == Nanoseconds::min());

	if (tapeloop::test::kAllocationHooks) {
		const tapeloop::test::AllocationFailure failure;
		CHECK_FALSE(player.resetAudio(48'000));
	}
	player.startAudio(1.0f);
	const Nanoseconds again = playback.video;
	playback.run(300ms);
	CHECK(playback.speakers.loud(again) > 200ms);
	CHECK(tail() < resampled);
}

// Tells which thread closed it.
class ClosedDecoder final : public tapeloop::AudioDecoder {
public:
	explicit ClosedDecoder(std::thread::id &closer) : closer_(closer) {}
	~ClosedDecoder() override { closer_ = std::this_thread::get_id(); }
	ClosedDecoder(const ClosedDecoder &) = delete;
	ClosedDecoder &operator=(const ClosedDecoder &) = delete;

	tapeloop::AudioDecodeStatus decode(const tapeloop::AudioSlice &slice,
					   tapeloop::DecodedAudioSink &sink) noexcept override
	{
		return decoder_.decode(slice, sink);
	}

private:
	std::thread::id &closer_;
	FakeAudioDecoder decoder_;
};

// Holds the decoding thread until it is let go.
class Gate {
public:
	void pass()
	{
		reached_ = true;
		open_.wait(false);
	}
	bool reached() const { return reached_; }
	void open()
	{
		open_ = true;
		open_.notify_all();
	}

private:
	std::atomic<bool> reached_{false};
	std::atomic<bool> open_{false};
};

TEST_CASE("stopping a replay player waits for no more than what it is doing", "[obs][player][audio]")
{
	const bool inAudio = GENERATE(false, true);
	CAPTURE(inAudio);
	// Which of the two threads goes first is not up to the test, so it can take more than one try.
	bool stopped = false;
	for (int attempt = 0; attempt < 10 && !stopped; ++attempt) {
		Playback playback;
		ReplayPlayer &player = playback.player;
		Gate gate;
		(inAudio ? playback.work.inAudio : playback.work.inPicture) = [&] {
			gate.pass();
		};
		player.startAudio(1.0f);
		playback.load();
		playback.tickOnly();
		REQUIRE(player.start());
		REQUIRE(waitFor([&] { return gate.reached(); }, 10s));
		auto stopping = std::async(std::launch::async, [&] { player.stop(); });
		std::this_thread::sleep_for(50ms);
		gate.open();
		REQUIRE(stopping.wait_for(10s) == std::future_status::ready);
		stopping.get();
		stopped = playback.work.order == (inAudio ? "pa" : "p");
		CHECK_FALSE(player.start());
	}
	CHECK(stopped);
}

TEST_CASE("a replay player reads its audio on its own thread", "[obs][player][audio]")
{
	Playback playback(nullptr, tapeloop::steadyTime);
	ReplayPlayer &player = playback.player;
	Speakers &speakers = playback.speakers;
	std::thread::id opener;
	std::thread::id closer;
	playback.makeAudioDecoder = [&] {
		opener = std::this_thread::get_id();
		return std::make_unique<ClosedDecoder>(closer);
	};
	REQUIRE(player.start());
	playback.load();

	// Paused, with its picture done, a tick is enough to get it ready.
	for (int tick = 0; tick < 10; ++tick) {
		playback.tickOnly();
		std::this_thread::sleep_for(10ms);
	}
	player.startAudio(1.0f);
	playback.tickOnly();
	REQUIRE(waitFor([&] { return player.audioBytes() > 0; }, 10s));
	player.play();
	// The ticks do not wait for the thread: a busy machine reaches the end of the clip first.
	const auto heard = [&] {
		if (player.state().ended) {
			player.seekFromStart(0ns);
			player.play();
		}
		playback.tickOnly();
		return speakers.loud(playback.video - 200ms, playback.video) > 190ms;
	};
	REQUIRE(waitFor(heard, 10s));

	// The controls come from another thread, while the ticks go on.
	std::atomic<bool> done{false};
	auto controls = std::async(std::launch::async, [&] {
		for (int i = 0; i < 60; ++i) {
			player.seekFromStart(i % 4 * 1s);
			player.setAudioGain(i % 2 == 0 ? 0.5f : 1.0f);
			if (i % 5 == 0) {
				player.stopAudio();
				static_cast<void>(player.audioEnd());
			}
			if (i % 7 == 0) {
				playback.load();
			}
			player.play();
			player.startAudio(1.0f, i % 3 == 0);
			std::this_thread::sleep_for(1ms);
		}
		done = true;
	});
	while (!done) {
		playback.tickOnly();
		std::this_thread::sleep_for(200us);
	}
	controls.get();
	CHECK(speakers.clicks() == 0);

	player.normalSpeed();
	player.seekFromStart(0ns);
	player.play();
	const Nanoseconds told = playback.video;
	REQUIRE(waitFor([&] { return heard() && playback.video > told + 500ms; }, 10s));
	CHECK(playback.misplaced(playback.video - 200ms, playback.video) == 0);
	player.stop();
	CHECK(playback.audioDecoders == 1);
	CHECK(closer == opener);
	CHECK(opener != std::this_thread::get_id());
}

} // namespace
