// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/DecodePlanner.hpp"

#include "AllocationCounter.hpp"
#include "CopiedGops.hpp"
#include "FakeDecoder.hpp"
#include "StoredReplays.hpp"
#include "SyntheticEncoder.hpp"
#include "TempDirectory.hpp"

#include "core/GopReader.hpp"
#include "core/ReplayWriter.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <utility>
#include <vector>

using tapeloop::Clip;
using tapeloop::CodecConfig;
using tapeloop::DecodePlanner;
using tapeloop::DecodePlannerConfig;
using tapeloop::DecodeResult;
using tapeloop::DecodeStatus;
using tapeloop::DecodedFrame;
using tapeloop::GopBuilder;
using tapeloop::Nanoseconds;
using tapeloop::PlayDirection;
using tapeloop::VideoCodec;
using tapeloop::test::AllocationCounter;
using tapeloop::test::CopiedGops;
using tapeloop::test::FakeDecoder;
using tapeloop::test::SyntheticEncoder;

namespace {

constexpr int64_t kGopLength = 30;

struct Run {
	VideoCodec codec = VideoCodec::H264;
	CodecConfig config;
	int gops = 1;
};

SyntheticEncoder::Config encoderConfig()
{
	SyntheticEncoder::Config config;
	config.gopLength = kGopLength;
	return config;
}

Nanoseconds timeOf(int64_t frame)
{
	return SyntheticEncoder(encoderConfig()).timeOf(frame);
}

// Whole GOPs of kGopLength frames, run after run, frame numbers counting from zero.
Clip makeClip(const std::vector<Run> &runs)
{
	SyntheticEncoder encoder(encoderConfig());
	GopBuilder builder(encoder.frameDuration());
	std::vector<std::shared_ptr<const tapeloop::Gop>> gops;
	for (const Run &run : runs) {
		builder.setCodecConfig(run.codec,
				       run.config.empty() ? nullptr : std::make_shared<const CodecConfig>(run.config));
		for (int gop = 0; gop < run.gops; ++gop) {
			for (int64_t i = 0; i < kGopLength; ++i) {
				builder.append(encoder.next());
			}
			gops.push_back(builder.seal());
		}
	}
	return Clip(gops, gops.front()->startTime(), gops.back()->lastTime());
}

// GOPs of `length` frames of a byte each, in one run.
Clip makeLongClip(int64_t length, int count)
{
	SyntheticEncoder::Config config = encoderConfig();
	config.gopLength = length;
	config.keyframeSize = 1;
	config.frameSize = 1;
	SyntheticEncoder encoder(config);
	GopBuilder builder(encoder.frameDuration());
	builder.setCodecConfig(VideoCodec::H264, nullptr);
	std::vector<std::shared_ptr<const tapeloop::Gop>> gops;
	for (int gop = 0; gop < count; ++gop) {
		for (int64_t i = 0; i < length; ++i) {
			builder.append(encoder.next());
		}
		gops.push_back(builder.seal());
	}
	return Clip(gops, gops.front()->startTime(), gops.back()->lastTime());
}

FakeDecoder makeDecoder(size_t delay = 0)
{
	return FakeDecoder([](int64_t pts) { return pts % kGopLength == 0; }, delay);
}

// The frame shown at frame number `frame` is that frame, decoded once, and the decoder
// was used as it should be.
bool shows(DecodePlanner &planner, const FakeDecoder &decoder, int64_t frame)
{
	const DecodeResult result = planner.frameAt(timeOf(frame));
	return result.status == DecodeStatus::Ok && result.frame.pts == frame &&
	       decoder.made.at(result.frame.id).pts == frame && decoder.violations == 0;
}

// The planner's clock, moved by hand.
Nanoseconds testTime{0};

DecodePlannerConfig pacedConfig()
{
	testTime = Nanoseconds{0};
	DecodePlannerConfig config;
	config.clock = []() noexcept {
		return testTime;
	};
	return config;
}

// Hands every frame back at once and allocates nothing, so that only the planner's own
// allocations are counted.
class PassThroughDecoder : public tapeloop::FrameDecoder {
public:
	DecodeStatus open(VideoCodec, std::span<const uint8_t>) noexcept override { return restart(); }
	DecodeStatus send(std::span<const uint8_t>, int64_t pts, int64_t) noexcept override
	{
		if (pending_) {
			return DecodeStatus::InvalidData;
		}
		pending_ = pts;
		return DecodeStatus::Ok;
	}
	DecodeStatus receive(DecodedFrame &frame) noexcept override
	{
		if (!pending_) {
			return flushed_ ? DecodeStatus::Drained : DecodeStatus::NeedMore;
		}
		frame = {nextId_++, *pending_, Nanoseconds{0}, frameBytes};
		pending_.reset();
		return DecodeStatus::Ok;
	}
	DecodeStatus flush() noexcept override
	{
		flushed_ = true;
		return DecodeStatus::Ok;
	}
	void reset() noexcept override { restart(); }
	void release(const DecodedFrame &) noexcept override {}
	void close() noexcept override { restart(); }

	size_t frameBytes = 0;

private:
	DecodeStatus restart() noexcept
	{
		pending_.reset();
		flushed_ = false;
		return DecodeStatus::Ok;
	}

	std::optional<int64_t> pending_;
	bool flushed_ = false;
	uint64_t nextId_ = 1;
};

} // namespace

TEST_CASE("DecodePlanner plays forward sending every packet once")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1, 2, 3}, 3}}));

	for (int64_t frame = 0; frame < 3 * kGopLength; ++frame) {
		REQUIRE(shows(planner, decoder, frame));
	}
	CHECK(planner.work().packetsSent == 3 * kGopLength);
	CHECK(planner.work().opens == 1);
	CHECK(planner.work().resets == 2);
	CHECK(planner.work().flushes == 0);
	CHECK(planner.keptGopCount() == 2);
	CHECK(planner.heldFrames() == 2 * kGopLength);
	CHECK(decoder.outstanding.size() == planner.heldFrames());
}

TEST_CASE("DecodePlanner flushes a decoder that holds frames back at the end of a GOP")
{
	FakeDecoder decoder = makeDecoder(3);
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {}, 2}}));

	for (int64_t frame = 0; frame < 2 * kGopLength; ++frame) {
		REQUIRE(shows(planner, decoder, frame));
	}
	CHECK(planner.work().packetsSent == 2 * kGopLength);
	CHECK(planner.work().flushes == 2);
}

TEST_CASE("DecodePlanner steps back within a GOP without decoding")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {}, 2}}));

	REQUIRE(shows(planner, decoder, 40));
	const uint64_t sent = planner.work().packetsSent;
	CHECK(sent == 11);
	for (int64_t frame = 39; frame >= 30; --frame) {
		REQUIRE(shows(planner, decoder, frame));
	}
	CHECK(planner.work().packetsSent == sent);
	// Stepping forward again carries on where the decoder stopped.
	REQUIRE(shows(planner, decoder, 41));
	CHECK(planner.work().packetsSent == sent + 1);
	CHECK(planner.work().resets == 0);
}

TEST_CASE("DecodePlanner decodes the previous GOP ahead when playing in reverse")
{
	FakeDecoder decoder = makeDecoder(2);
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {9}, 4}}));

	REQUIRE(shows(planner, decoder, 4 * kGopLength - 1));
	REQUIRE(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
	for (int64_t frame = 4 * kGopLength - 2; frame >= 0; --frame) {
		const uint64_t before = planner.work().packetsSent;
		REQUIRE(shows(planner, decoder, frame));
		CHECK(planner.work().packetsSent == before);
		REQUIRE(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
		CHECK(planner.keptGopCount() <= 2);
	}
	CHECK(planner.work().packetsSent == 4 * kGopLength);
	CHECK(planner.heldFrames() <= 2 * kGopLength);
}

TEST_CASE("DecodePlanner opens the decoder again for each run")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1}, 2}, {VideoCodec::Hevc, {2}, 2}}));

	REQUIRE(shows(planner, decoder, 100));
	DecodeResult result = planner.frameAt(timeOf(100));
	CHECK(decoder.sessionOf(result.frame.id).codec == VideoCodec::Hevc);
	CHECK(decoder.sessionOf(result.frame.id).config == CodecConfig{2});

	REQUIRE(shows(planner, decoder, 10));
	result = planner.frameAt(timeOf(10));
	CHECK(decoder.sessionOf(result.frame.id).codec == VideoCodec::H264);
	CHECK(decoder.sessionOf(result.frame.id).config == CodecConfig{1});
	CHECK(planner.work().opens == 2);

	// Back to the HEVC run: the frames kept from it are still valid.
	result = planner.frameAt(timeOf(100));
	CHECK(result.status == DecodeStatus::Ok);
	CHECK(decoder.outstanding.contains(result.frame.id));
	CHECK(planner.work().opens == 2);
}

TEST_CASE("DecodePlanner returns each frame asked for at any rate")
{
	FakeDecoder decoder = makeDecoder(1);
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {}, 3}}));

	for (int64_t frame = 0; frame < 3 * kGopLength; frame += 7) {
		REQUIRE(shows(planner, decoder, frame));
	}
	for (int64_t frame = 3 * kGopLength - 1; frame >= 0; frame -= 11) {
		REQUIRE(shows(planner, decoder, frame));
	}
	// Times between frames show the frame before; times outside the clip its ends.
	CHECK(planner.frameAt(timeOf(5) + Nanoseconds{1}).frame.pts == 5);
	CHECK(planner.frameAt(Nanoseconds{-1'000'000'000}).frame.pts == 0);
	CHECK(planner.frameAt(timeOf(10'000)).frame.pts == 3 * kGopLength - 1);
}

TEST_CASE("DecodePlanner keeps no more GOPs than configured")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlannerConfig config;
	config.keptGops = 1;
	DecodePlanner planner(decoder, config);
	planner.load(makeClip({{VideoCodec::H264, {}, 3}}));

	for (int64_t frame = 0; frame < 3 * kGopLength; ++frame) {
		REQUIRE(shows(planner, decoder, frame));
		CHECK(planner.keptGopCount() == 1);
		CHECK(planner.heldFrames() <= static_cast<size_t>(kGopLength));
	}
	const uint64_t sent = planner.work().packetsSent;
	CHECK(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
	CHECK(planner.work().packetsSent == sent);
}

TEST_CASE("DecodePlanner reports a decoder that cannot open")
{
	FakeDecoder decoder = makeDecoder();
	decoder.openStatus = DecodeStatus::Unsupported;
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::Hevc, {}, 1}}));
	CHECK(planner.frameAt(timeOf(3)).status == DecodeStatus::Unsupported);
	CHECK(planner.heldFrames() == 0);

	decoder.openStatus = DecodeStatus::Ok;
	CHECK(shows(planner, decoder, 3));
}

TEST_CASE("DecodePlanner has nothing to show in an empty clip")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder);
	CHECK(planner.frameAt(Nanoseconds{0}).status == DecodeStatus::NoFrame);
	CHECK(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
	CHECK(planner.work().opens == 0);
}

TEST_CASE("DecodePlanner gives every frame back")
{
	FakeDecoder decoder = makeDecoder(2);
	{
		DecodePlanner planner(decoder);
		planner.load(makeClip({{VideoCodec::H264, {}, 2}}));
		REQUIRE(shows(planner, decoder, 50));
		REQUIRE(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
		CHECK_FALSE(decoder.outstanding.empty());

		planner.load(makeClip({{VideoCodec::H264, {}, 1}}));
		CHECK(decoder.outstanding.empty());
		REQUIRE(shows(planner, decoder, 5));
	}
	CHECK(decoder.outstanding.empty());
	CHECK(decoder.violations == 0);
}

TEST_CASE("DecodePlanner reports a packet the decoder refuses and starts over after it")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {}, 2}}));
	REQUIRE(shows(planner, decoder, 3));

	decoder.failOnce = 5;
	CHECK(planner.frameAt(timeOf(8)).status == DecodeStatus::InvalidData);
	// The next request starts again at the keyframe, with a reset.
	const uint64_t resets = planner.work().resets;
	CHECK(shows(planner, decoder, 8));
	CHECK(planner.work().resets == resets + 1);
	CHECK(shows(planner, decoder, 2));
}

TEST_CASE("DecodePlanner plays in reverse over a GOP the decoder refuses without decoding it for every frame")
{
	FakeDecoder decoder = makeDecoder();
	decoder.refused = {kGopLength + 20};
	decoder.refusal = GENERATE(DecodeStatus::Unsupported, DecodeStatus::InvalidData);
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1}, 3}}));

	const auto play = [&](int64_t frame) {
		CAPTURE(frame);
		if (frame >= kGopLength + 20 && frame < 2 * kGopLength) {
			CHECK(planner.frameAt(timeOf(frame)).status != DecodeStatus::Ok);
		} else {
			CHECK(shows(planner, decoder, frame));
		}
		planner.prefetch(PlayDirection::Backward);
	};
	for (int64_t frame = 3 * kGopLength - 1; frame >= 2 * kGopLength; --frame) {
		play(frame);
	}
	CHECK(planner.work().packetsSent == kGopLength + 21);
	for (int64_t frame = 2 * kGopLength - 1; frame >= 0; --frame) {
		play(frame);
	}
	// The refused GOP was decoded ahead once and tried again when play came to it.
	CHECK(planner.work().packetsSent == 2 * kGopLength + 2 * 21);
}

TEST_CASE("DecodePlanner tries refused GOPs of two runs a few times, not at every frame")
{
	FakeDecoder decoder = makeDecoder();
	decoder.refused = {20, kGopLength + 20};
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1}, 1}, {VideoCodec::H264, {2}, 1}}));

	for (int64_t frame = 2 * kGopLength - 1; frame >= kGopLength + 20; --frame) {
		CAPTURE(frame);
		CHECK(planner.frameAt(timeOf(frame)).status != DecodeStatus::Ok);
		planner.prefetch(PlayDirection::Backward);
	}
	CHECK(planner.work().packetsSent == 3 * 21);
}

TEST_CASE("DecodePlanner plays on past a GOP the decoder refuses")
{
	FakeDecoder decoder = makeDecoder();
	decoder.refused = {20};
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1}, 3}}));

	for (int64_t frame = 0; frame < 3 * kGopLength; ++frame) {
		CAPTURE(frame);
		if (frame >= 20 && frame < kGopLength) {
			CHECK(planner.frameAt(timeOf(frame)).status != DecodeStatus::Ok);
		} else {
			CHECK(shows(planner, decoder, frame));
		}
	}
	// The pass that met the refusal and one more.
	CHECK(planner.work().packetsSent == 2 * 21 + 2 * kGopLength);
}

TEST_CASE("DecodePlanner tries a refused GOP again when the playhead comes back to it")
{
	FakeDecoder decoder = makeDecoder();
	decoder.refused = {20};
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1}, 2}}));

	for (int64_t frame = 20; frame < kGopLength; ++frame) {
		CAPTURE(frame);
		CHECK(planner.frameAt(timeOf(frame)).status != DecodeStatus::Ok);
	}
	CHECK(planner.work().packetsSent == 2 * 21);
	REQUIRE(shows(planner, decoder, 19));

	// Both GOPs stay kept, yet each return is one more try.
	REQUIRE(shows(planner, decoder, kGopLength));
	const uint64_t sent = planner.work().packetsSent;
	CHECK(planner.frameAt(timeOf(25)).status != DecodeStatus::Ok);
	CHECK(planner.frameAt(timeOf(25)).status != DecodeStatus::Ok);
	CHECK(planner.work().packetsSent == sent + 21);

	REQUIRE(shows(planner, decoder, 2 * kGopLength - 1));
	decoder.refused.clear();
	CHECK(shows(planner, decoder, 25));
	CHECK(shows(planner, decoder, kGopLength - 1));
}

TEST_CASE("DecodePlanner plays on after each passing failure in a GOP")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1}, 1}}));

	for (int64_t frame = 0; frame < kGopLength; ++frame) {
		CAPTURE(frame);
		if (frame == 5 || frame == 12) {
			decoder.failOnce = frame;
			CHECK(planner.frameAt(timeOf(frame)).status == DecodeStatus::InvalidData);
		} else {
			CHECK(shows(planner, decoder, frame));
		}
	}
}

TEST_CASE("DecodePlanner stops trying a GOP from where its latest passes failed")
{
	FakeDecoder decoder = makeDecoder();
	decoder.frameBytes = 10;
	DecodePlannerConfig config;
	config.maxBytes = 20;
	DecodePlanner planner(decoder, config);
	planner.load(makeClip({{VideoCodec::H264, {1}, 1}}));
	decoder.failOnce = 4;
	REQUIRE(planner.frameAt(timeOf(4)).status == DecodeStatus::InvalidData);
	// Room for frame 0 takes frame 3 back.
	REQUIRE(shows(planner, decoder, 0));

	decoder.refused = {2};
	const uint64_t sent = planner.work().packetsSent;
	for (int i = 0; i < 5; ++i) {
		CHECK(planner.frameAt(timeOf(3)).status != DecodeStatus::Ok);
	}
	// The rest of the pass under way, and one from the keyframe.
	CHECK(planner.work().packetsSent == sent + 2 + 3);
}

TEST_CASE("DecodePlanner tries a refused GOP again when it is played from the start")
{
	FakeDecoder decoder = makeDecoder();
	decoder.refused = {20};
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1}, 1}}));
	for (int i = 0; i < 5; ++i) {
		CHECK(planner.frameAt(timeOf(20)).status != DecodeStatus::Ok);
	}
	CHECK(planner.work().packetsSent == 2 * 21);

	// Played again from the start, the GOP costs one more pass.
	for (int64_t frame = 0; frame < kGopLength; ++frame) {
		CAPTURE(frame);
		CHECK((planner.frameAt(timeOf(frame)).status == DecodeStatus::Ok) == (frame < 20));
	}
	CHECK(planner.work().packetsSent == 3 * 21);

	decoder.refused.clear();
	for (int64_t frame = 0; frame < kGopLength; ++frame) {
		CAPTURE(frame);
		CHECK(shows(planner, decoder, frame));
	}
}

TEST_CASE("DecodePlanner shows all of a loop once the decoder takes its packets again")
{
	// Frames from `in` to the end of the GOPs, `step` apart, and those of them that are
	// asked for while the decoder refuses everything.
	struct Loop {
		int gops;
		int64_t in;
		int64_t step;
		int64_t firstRefused;
		int64_t lastRefused;
	};
	const Loop loop = GENERATE(Loop{1, 0, 1, 12, 14}, Loop{1, 0, 1, 0, 1}, Loop{1, 3, 4, 3, 7},
				   Loop{2, 0, 1, 12, 14}, Loop{2, 0, 1, 42, 44}, Loop{2, kGopLength, 1, 42, 44});
	CAPTURE(loop.gops, loop.in, loop.step, loop.firstRefused);
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1}, loop.gops}}));

	int64_t last = 0;
	int refusedAsks = 0;
	int lost = 0;
	for (int64_t frame = loop.in; frame < loop.gops * kGopLength; frame += loop.step) {
		decoder.refused.clear();
		if (frame >= loop.firstRefused && frame <= loop.lastRefused) {
			for (int64_t packet = 0; packet < loop.gops * kGopLength; ++packet) {
				decoder.refused.insert(packet);
			}
			++refusedAsks;
		}
		lost += planner.frameAt(timeOf(frame)).status != DecodeStatus::Ok;
		last = frame;
	}
	// The planner gave up on the GOP, so the frames after those are missing too.
	REQUIRE(lost > refusedAsks);

	SECTION("played again")
	{
		for (int64_t frame = loop.in; frame <= last; frame += loop.step) {
			CAPTURE(frame);
			CHECK(shows(planner, decoder, frame));
		}
	}
	SECTION("from a jump back into it")
	{
		CHECK(shows(planner, decoder, loop.lastRefused));
	}
	SECTION("played back from its end")
	{
		for (int64_t frame = last - loop.step; frame >= loop.in; frame -= loop.step) {
			CAPTURE(frame);
			CHECK(shows(planner, decoder, frame));
		}
	}
}

TEST_CASE("DecodePlanner tries a refused GOP again at a jump forward in reverse play")
{
	FakeDecoder decoder = makeDecoder();
	decoder.refused = {0};
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1}, 1}}));
	for (int64_t frame = kGopLength - 1; frame >= 10; --frame) {
		CAPTURE(frame);
		CHECK(planner.frameAt(timeOf(frame)).status != DecodeStatus::Ok);
	}
	CHECK(planner.work().packetsSent == 2);

	decoder.refused.clear();
	CHECK(shows(planner, decoder, 20));
}

TEST_CASE("DecodePlanner loses one frame to each passing failure, however many loops have one")
{
	FakeDecoder decoder = makeDecoder();
	decoder.frameBytes = 10;
	DecodePlannerConfig config;
	config.maxBytes = 100;
	DecodePlanner planner(decoder, config);
	planner.load(makeClip({{VideoCodec::H264, {1}, 1}}));
	for (int64_t loop = 0; loop < 8; ++loop) {
		CAPTURE(loop);
		decoder.failOnce = 10 + loop;
		int lost = 0;
		for (int64_t frame = 0; frame < kGopLength; ++frame) {
			lost += planner.frameAt(timeOf(frame)).status != DecodeStatus::Ok;
		}
		CHECK(lost == 1);
	}
}

TEST_CASE("DecodePlanner tries a GOP that fails somewhere else each time a few times")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlannerConfig config;
	config.keptGops = 1;
	DecodePlanner planner(decoder, config);
	planner.load(makeClip({{VideoCodec::H264, {1}, 2}}));

	const auto fail = [&] {
		for (int64_t frame = 20; frame < kGopLength; ++frame) {
			CAPTURE(frame);
			decoder.refused = {frame % 2 == 0 ? 20 : 5};
			CHECK(planner.frameAt(timeOf(frame)).status != DecodeStatus::Ok);
		}
		decoder.refused.clear();
	};
	fail();
	CHECK(planner.work().packetsSent == 2 * 21 + 2 * 6);

	SECTION("and as many times again once the playhead turns round")
	{
		REQUIRE(shows(planner, decoder, 4));
		fail();
		CHECK(planner.work().packetsSent == 2 * (2 * 21 + 2 * 6));
		REQUIRE(shows(planner, decoder, 4));
		CHECK(shows(planner, decoder, 25));
	}
	SECTION("without counting them against the GOP kept in its place")
	{
		decoder.failOnce = kGopLength + 5;
		CHECK(planner.frameAt(timeOf(kGopLength + 5)).status == DecodeStatus::InvalidData);
		CHECK(shows(planner, decoder, kGopLength + 5));
	}
}

TEST_CASE("DecodePlanner tries a GOP whose keyframe the decoder refuses twice")
{
	FakeDecoder decoder = makeDecoder();
	decoder.refused = {0};
	DecodePlanner planner(decoder);
	const Clip clip = makeClip({{VideoCodec::H264, {1}, 1}});
	for (int load = 0; load < 2; ++load) {
		CAPTURE(load);
		planner.load(clip);
		const uint64_t sent = planner.work().packetsSent;
		for (int64_t ask = 0; ask < 2 * kGopLength; ++ask) {
			CAPTURE(ask);
			CHECK(planner.frameAt(timeOf(ask / 2)).status != DecodeStatus::Ok);
		}
		CHECK(planner.work().packetsSent == sent + 2);
		// Which way the playhead was going in one clip says nothing about the next.
		planner.frameAt(timeOf(kGopLength / 2));
	}
}

TEST_CASE("DecodePlanner gives up on a GOP for what the decoder refuses, not for memory or a lost device")
{
	FakeDecoder decoder = makeDecoder();
	decoder.refused = {20};
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1}, 1}}));

	const DecodeStatus passing = GENERATE(DecodeStatus::OutOfMemory, DecodeStatus::DeviceLost);
	decoder.refusal = passing;
	for (int i = 0; i < 3; ++i) {
		CHECK(planner.frameAt(timeOf(25)).status == passing);
	}
	CHECK(planner.work().packetsSent == 3 * 21);

	decoder.refusal = DecodeStatus::InvalidData;
	for (int i = 0; i < 3; ++i) {
		CHECK(planner.frameAt(timeOf(25)).status == DecodeStatus::InvalidData);
	}
	CHECK(planner.work().packetsSent == 5 * 21);
}

TEST_CASE("DecodePlanner decodes again what it gave back of a refused GOP, up to the refusal")
{
	FakeDecoder decoder = makeDecoder();
	decoder.frameBytes = 10;
	DecodePlannerConfig config;
	config.maxBytes = 100;
	DecodePlanner planner(decoder, config);
	planner.load(makeClip({{VideoCodec::H264, {1}, 1}}));
	// A whole pass gives the first twenty frames back.
	for (int64_t frame = 0; frame < kGopLength; ++frame) {
		REQUIRE(shows(planner, decoder, frame));
	}

	decoder.failOnce = 5;
	decoder.refused = {12};
	const uint64_t sent = planner.work().packetsSent;
	for (int i = 0; i < 5; ++i) {
		CHECK(planner.frameAt(timeOf(15)).status != DecodeStatus::Ok);
	}
	CHECK(planner.work().packetsSent == sent + 6 + 2 * 13);
	CHECK(shows(planner, decoder, 0));
	for (int64_t frame = 11; frame >= 0; --frame) {
		CAPTURE(frame);
		CHECK(shows(planner, decoder, frame));
	}
}

TEST_CASE("DecodePlanner opens the decoder again after its device is lost")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1}, 2}}));
	REQUIRE(shows(planner, decoder, 5));
	REQUIRE(decoder.closes == 0);

	decoder.receiveFailure = DecodeStatus::DeviceLost;
	CHECK(planner.frameAt(timeOf(6)).status == DecodeStatus::DeviceLost);
	CHECK(planner.heldFrames() == 0);
	CHECK(planner.keptGopCount() == 0);
	CHECK(decoder.outstanding.empty());
	CHECK(decoder.closes == 1);

	// The frames kept before were on the lost device, so they are decoded again too.
	const uint64_t opens = planner.work().opens;
	const uint64_t sent = planner.work().packetsSent;
	CHECK(shows(planner, decoder, 5));
	CHECK(planner.work().opens == opens + 1);
	CHECK(planner.work().packetsSent == sent + 6);
}

TEST_CASE("DecodePlanner reports a frame the decoder never gives without decoding again")
{
	FakeDecoder decoder = makeDecoder();
	decoder.dropped = {kGopLength + 10, 10};
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1}, 3}}));

	CHECK(planner.frameAt(timeOf(kGopLength + 10)).status == DecodeStatus::InvalidData);
	const uint64_t sent = planner.work().packetsSent;
	CHECK(planner.frameAt(timeOf(kGopLength + 10)).status == DecodeStatus::InvalidData);
	CHECK(shows(planner, decoder, kGopLength + 11));
	CHECK(planner.work().packetsSent == sent);

	// Ahead of reverse play, the GOP with the missing frame is decoded once however
	// often it is asked for.
	REQUIRE(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
	const tapeloop::DecodeWork once = planner.work();
	REQUIRE(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
	CHECK(planner.work().packetsSent == once.packetsSent);
	CHECK(planner.work().resets == once.resets);
	CHECK(planner.work().flushes == once.flushes);
	CHECK(planner.frameAt(timeOf(10)).status == DecodeStatus::InvalidData);
	CHECK(planner.work().packetsSent == once.packetsSent);
}

TEST_CASE("DecodePlanner gives back a frame no packet of the GOP has")
{
	FakeDecoder decoder = makeDecoder();
	decoder.strayAfter = 2;
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1}, 1}}));
	CHECK(shows(planner, decoder, 5));
	CHECK(decoder.outstanding.size() == planner.heldFrames());
	CHECK(planner.heldFrames() == 6);
}

TEST_CASE("DecodePlanner never lets go of the GOP on screen to decode ahead")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1}, 6}}));
	REQUIRE(shows(planner, decoder, 4 * kGopLength + 5));
	REQUIRE(shows(planner, decoder, 2 * kGopLength + 5));
	REQUIRE(shows(planner, decoder, 4 * kGopLength + 5));

	// GOPs 2 and 4 are equally far from GOP 3; GOP 4 is on screen.
	REQUIRE(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
	const uint64_t sent = planner.work().packetsSent;
	CHECK(shows(planner, decoder, 4 * kGopLength + 4));
	CHECK(shows(planner, decoder, 3 * kGopLength + 20));
	CHECK(planner.work().packetsSent == sent);
}

TEST_CASE("DecodePlanner lets the farthest GOP go first")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1}, 5}}));
	REQUIRE(shows(planner, decoder, 3 * kGopLength + 1));
	REQUIRE(shows(planner, decoder, 1));
	// GOP 0 came last but is farther from GOP 4 than GOP 3 is.
	REQUIRE(shows(planner, decoder, 4 * kGopLength + 1));
	const uint64_t sent = planner.work().packetsSent;
	CHECK(shows(planner, decoder, 3 * kGopLength + 1));
	CHECK(planner.work().packetsSent == sent);
}

TEST_CASE("DecodePlanner keeps what it holds when a run cannot be opened")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder, DecodePlannerConfig{1});
	planner.load(makeClip({{VideoCodec::H264, {1}, 1}, {VideoCodec::H264, {2}, 1}}));
	REQUIRE(shows(planner, decoder, 10));
	const size_t held = planner.heldFrames();

	decoder.openStatus = DecodeStatus::Unsupported;
	CHECK(planner.frameAt(timeOf(kGopLength + 3)).status == DecodeStatus::Unsupported);
	CHECK(planner.heldFrames() == held);
	decoder.openStatus = DecodeStatus::Ok;
	const uint64_t sent = planner.work().packetsSent;
	CHECK(shows(planner, decoder, 9));
	CHECK(planner.work().packetsSent == sent);
}

TEST_CASE("DecodePlanner keeps at least one GOP")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder, DecodePlannerConfig{0});
	planner.load(makeClip({{VideoCodec::H264, {1}, 3}}));
	REQUIRE(shows(planner, decoder, 1));
	REQUIRE(shows(planner, decoder, 2 * kGopLength + 1));
	CHECK(planner.keptGopCount() == 1);
	CHECK(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
	CHECK(planner.keptGopCount() == 1);
}

TEST_CASE("DecodePlanner allocates nothing per frame or GOP once warm")
{
	PassThroughDecoder decoder;
	DecodePlanner planner(decoder);
	constexpr int64_t kGops = 8;
	planner.load(makeClip({{VideoCodec::H264, {1}, kGops}}));
	for (int64_t frame = 0; frame < 2 * kGopLength; ++frame) {
		REQUIRE(planner.frameAt(timeOf(frame)).status == DecodeStatus::Ok);
	}

	// Assertions allocate, so the answers are counted and checked afterwards.
	int wrong = 0;
	size_t allocations = 0;
	{
		AllocationCounter counter;
		for (int64_t frame = 2 * kGopLength; frame < kGops * kGopLength; ++frame) {
			const DecodeResult result = planner.frameAt(timeOf(frame));
			wrong += result.status != DecodeStatus::Ok || result.frame.pts != frame;
		}
		for (int64_t frame = kGops * kGopLength - 1; frame >= 0; --frame) {
			const DecodeResult result = planner.frameAt(timeOf(frame));
			wrong += result.status != DecodeStatus::Ok || result.frame.pts != frame;
			wrong += planner.prefetch(PlayDirection::Backward) != DecodeStatus::Ok;
		}
		allocations = counter.count();
	}
	CHECK(wrong == 0);
	if (tapeloop::test::kExactAllocationCounts) {
		CHECK(allocations == 0);
	}
}

TEST_CASE("DecodePlanner gives each frame the time of its packet")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1}, 2}}));
	for (const int64_t frame : {int64_t{0}, int64_t{17}, kGopLength + 3}) {
		const DecodeResult result = planner.frameAt(timeOf(frame));
		REQUIRE(result.status == DecodeStatus::Ok);
		CHECK(result.frame.time == timeOf(frame));
	}
}

TEST_CASE("DecodePlanner decodes the whole previous GOP once ahead of reverse play")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1}, 3}}));
	REQUIRE(shows(planner, decoder, 2 * kGopLength + 5));
	REQUIRE(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
	const tapeloop::DecodeWork ahead = planner.work();
	REQUIRE(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
	CHECK(planner.work().packetsSent == ahead.packetsSent);
	CHECK(planner.work().resets == ahead.resets);

	for (int64_t frame = 2 * kGopLength - 1; frame >= kGopLength; --frame) {
		REQUIRE(shows(planner, decoder, frame));
	}
	CHECK(planner.work().packetsSent == ahead.packetsSent);
}

TEST_CASE("DecodePlanner reports a frame it could not receive and starts over after it")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1}, 1}}));
	decoder.receiveFailure = DecodeStatus::InvalidData;
	CHECK(planner.frameAt(timeOf(3)).status == DecodeStatus::InvalidData);
	CHECK(shows(planner, decoder, 3));
	CHECK(shows(planner, decoder, 4));
}

TEST_CASE("DecodePlanner closes the decoder when it loads another clip")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder);
	const Clip clip = makeClip({{VideoCodec::H264, {1}, 1}});
	planner.load(clip);
	REQUIRE(shows(planner, decoder, 5));
	planner.load(clip);
	CHECK(decoder.closes == 1);
	const uint64_t opens = planner.work().opens;
	CHECK(shows(planner, decoder, 5));
	CHECK(planner.work().opens == opens + 1);
}

TEST_CASE("DecodePlanner recovers from running out of memory for a longer GOP")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocation failures cannot be injected in this configuration");
	}

	// GOPs of 10, 50 and 10 frames: the second needs more room than either kept slot.
	SyntheticEncoder::Config config;
	config.gopLength = 10;
	SyntheticEncoder encoder(config);
	GopBuilder builder(encoder.frameDuration());
	std::vector<std::shared_ptr<const tapeloop::Gop>> gops;
	for (const int length : {10, 50, 10}) {
		for (int i = 0; i < length; ++i) {
			builder.append(encoder.next());
		}
		gops.push_back(builder.seal());
	}
	const Clip clip(gops, gops.front()->startTime(), gops.back()->lastTime());
	const auto timeAt = [&encoder](int64_t frame) {
		return encoder.timeOf(frame);
	};
	FakeDecoder decoder([](int64_t pts) { return pts == 0 || pts == 10 || pts == 60; }, 0);
	DecodePlanner planner(decoder);
	planner.load(clip);
	REQUIRE(planner.frameAt(timeAt(5)).status == DecodeStatus::Ok);
	REQUIRE(planner.frameAt(timeAt(65)).status == DecodeStatus::Ok);

	bool threw = false;
	{
		tapeloop::test::AllocationFailure failure;
		try {
			planner.frameAt(timeAt(40));
		} catch (const std::bad_alloc &) {
			threw = true;
		}
	}
	REQUIRE(threw);

	// Nothing may take the slot that ran out of room for a GOP it never held.
	REQUIRE(planner.frameAt(timeAt(65)).status == DecodeStatus::Ok);
	REQUIRE(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
	for (int64_t frame = 59; frame >= 10; --frame) {
		const DecodeResult result = planner.frameAt(timeAt(frame));
		REQUIRE(result.status == DecodeStatus::Ok);
		CHECK(result.frame.pts == frame);
	}
	CHECK(decoder.violations == 0);
}

TEST_CASE("DecodePlanner keeps its frames within the byte cap and decodes again what it gave back")
{
	FakeDecoder decoder = makeDecoder(2);
	decoder.frameBytes = 100;
	DecodePlannerConfig config;
	config.maxBytes = 350;
	DecodePlanner planner(decoder, config);
	planner.load(makeClip({{VideoCodec::H264, {}, 2}}));

	for (int64_t frame = 0; frame < 2 * kGopLength; ++frame) {
		REQUIRE(shows(planner, decoder, frame));
		CHECK(planner.heldBytes() <= 300);
		CHECK(planner.heldBytes() == planner.heldFrames() * 100);
		CHECK(decoder.outstanding.size() == planner.heldFrames());
	}
	// Each packet went once, forward.
	CHECK(planner.work().packetsSent == 2 * kGopLength);

	// Three frames are kept: the last ones show without decoding, an earlier one decodes
	// its GOP again from the keyframe.
	const uint64_t sent = planner.work().packetsSent;
	REQUIRE(shows(planner, decoder, 2 * kGopLength - 2));
	CHECK(planner.work().packetsSent == sent);
	REQUIRE(shows(planner, decoder, kGopLength + 5));
	CHECK(planner.work().packetsSent > sent);
	CHECK(planner.heldBytes() <= 300);
	for (int64_t frame = kGopLength + 4; frame >= 0; --frame) {
		REQUIRE(shows(planner, decoder, frame));
		CHECK(planner.heldBytes() <= 300);
	}
}

TEST_CASE("DecodePlanner keeps the next clip's frames within the byte cap set before it")
{
	FakeDecoder decoder = makeDecoder();
	decoder.frameBytes = 100;
	DecodePlannerConfig config;
	config.maxBytes = 1000;
	DecodePlanner planner(decoder, config);
	for (const size_t frames : {size_t{10}, size_t{3}, size_t{20}}) {
		CAPTURE(frames);
		planner.setMaxBytes(frames * 100);
		CHECK(planner.maxBytes() == frames * 100);
		planner.load(makeClip({{VideoCodec::H264, {}, 1}}));
		size_t most = 0;
		for (int64_t frame = 0; frame < kGopLength; ++frame) {
			REQUIRE(shows(planner, decoder, frame));
			most = std::max(most, planner.heldFrames());
		}
		CHECK(most == frames);
	}
}

TEST_CASE("DecodePlanner takes another byte cap in the middle of a clip")
{
	FakeDecoder decoder = makeDecoder();
	decoder.frameBytes = 100;
	DecodePlannerConfig config;
	config.maxBytes = 1000;
	DecodePlanner planner(decoder, config);
	planner.load(makeClip({{VideoCodec::H264, {}, 3}}));
	REQUIRE(shows(planner, decoder, kGopLength + 9));
	CHECK(planner.heldFrames() == 10);

	// A smaller one gives nothing back by itself, and is kept to from the next frame on.
	planner.setMaxBytes(300);
	CHECK(planner.heldFrames() == 10);
	REQUIRE(shows(planner, decoder, kGopLength + 10));
	CHECK(planner.heldBytes() <= 300);

	// Every frame still comes out, both ways, while the cap goes up and down.
	for (const bool backward : {false, true}) {
		for (int64_t step = 0; step < 3 * kGopLength; ++step) {
			const int64_t frame = backward ? 3 * kGopLength - 1 - step : step;
			CAPTURE(backward, frame);
			REQUIRE(shows(planner, decoder, frame));
			if (step % 7 == 0) {
				planner.setMaxBytes(static_cast<size_t>(1 + step * 13 % 40) * 100);
			}
			const uint64_t before = planner.work().framesReceived;
			REQUIRE(planner.prefetch(backward ? PlayDirection::Backward : PlayDirection::Forward) ==
				DecodeStatus::Ok);
			if (planner.work().framesReceived != before) {
				CHECK(planner.heldBytes() <= planner.maxBytes());
			}
			REQUIRE(shows(planner, decoder, frame));
		}
	}
}

TEST_CASE("DecodePlanner shows a frame larger than the byte cap and keeps only it")
{
	FakeDecoder decoder = makeDecoder();
	decoder.frameBytes = 100;
	DecodePlannerConfig config;
	config.maxBytes = 50;
	DecodePlanner planner(decoder, config);
	planner.load(makeClip({{VideoCodec::H264, {}, 2}}));

	REQUIRE(shows(planner, decoder, 10));
	CHECK(planner.heldFrames() == 1);
	REQUIRE(shows(planner, decoder, 9));
	CHECK(planner.heldFrames() == 1);
	REQUIRE(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
	REQUIRE(shows(planner, decoder, kGopLength + 3));
	REQUIRE(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
	CHECK(planner.heldFrames() == 1);
	REQUIRE(shows(planner, decoder, kGopLength - 1));
	CHECK(decoder.outstanding.size() == 1);
}

TEST_CASE("DecodePlanner decodes ahead within the byte cap without letting go of the GOP on screen")
{
	FakeDecoder decoder = makeDecoder(1);
	decoder.frameBytes = 10;
	DecodePlannerConfig config;
	config.maxBytes = 10 * (kGopLength + 5);
	DecodePlanner planner(decoder, config);
	planner.load(makeClip({{VideoCodec::H264, {}, 3}}));

	REQUIRE(shows(planner, decoder, 3 * kGopLength - 1));
	for (int64_t frame = 3 * kGopLength - 2; frame >= 2 * kGopLength; --frame) {
		REQUIRE(shows(planner, decoder, frame));
	}
	// The GOP on screen stays whole; of the one before, its last frames fit.
	REQUIRE(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
	CHECK(planner.heldBytes() <= config.maxBytes);
	CHECK(planner.heldFrames() == kGopLength + 5);
	const uint64_t sent = planner.work().packetsSent;
	REQUIRE(shows(planner, decoder, 2 * kGopLength + 7));
	for (int64_t frame = 2 * kGopLength - 1; frame >= 2 * kGopLength - 5; --frame) {
		REQUIRE(shows(planner, decoder, frame));
	}
	CHECK(planner.work().packetsSent == sent);
	// Further back than what fit, the GOP is decoded again.
	REQUIRE(shows(planner, decoder, kGopLength + 2));
	CHECK(planner.work().packetsSent > sent);
	CHECK(planner.heldBytes() <= config.maxBytes);
}

TEST_CASE("The decoded-frame cache is 512 MiB unless set within its bounds")
{
	using tapeloop::decodedCacheBounds;
	using tapeloop::decodedCacheBytes;
	using tapeloop::FrameMemory;
	using tapeloop::MemorySizes;
	constexpr uint64_t kMiB = uint64_t{1} << 20;
	CHECK(DecodePlannerConfig{}.maxBytes == 512 * kMiB);
	CHECK(tapeloop::kDefaultDecodedCacheBytes == 512 * kMiB);

	// A discrete adapter: 128 MiB to a quarter of its own memory, at most 4 GiB.
	const MemorySizes discrete{8192 * kMiB, 32768 * kMiB};
	CHECK(decodedCacheBounds(FrameMemory::Video, discrete).leastMiB == 128);
	CHECK(decodedCacheBounds(FrameMemory::Video, discrete).mostMiB == 2048);
	CHECK(decodedCacheBytes(512, FrameMemory::Video, discrete) == 512 * kMiB);
	CHECK(decodedCacheBytes(64, FrameMemory::Video, discrete) == 128 * kMiB);
	CHECK(decodedCacheBytes(4096, FrameMemory::Video, discrete) == 2048 * kMiB);
	CHECK(decodedCacheBounds(FrameMemory::Video, {65536 * kMiB, 0}).mostMiB == 4096);

	// Frames on the CPU path live in system memory, whatever the adapter has.
	CHECK(decodedCacheBounds(FrameMemory::System, discrete).mostMiB == 4096);
	CHECK(decodedCacheBounds(FrameMemory::System, {0, 8192 * kMiB}).mostMiB == 2048);

	// An integrated adapter has little memory of its own, which does not pull the default
	// down: its frames live in system memory.
	const MemorySizes integrated{128 * kMiB, 16384 * kMiB};
	CHECK(decodedCacheBytes(512, FrameMemory::System, integrated) == 512 * kMiB);
	CHECK(decodedCacheBytes(512, FrameMemory::Video, integrated) == 128 * kMiB);

	// Whole MiB, and never below the least, however little memory is known.
	CHECK(decodedCacheBounds(FrameMemory::Video, {6143 * kMiB, 0}).mostMiB == 1535);
	CHECK(decodedCacheBounds(FrameMemory::Video, {6143 * kMiB + 3, 0}).mostMiB == 1535);
	CHECK(decodedCacheBounds(FrameMemory::Video, {256 * kMiB, 0}).mostMiB == 128);
	CHECK(decodedCacheBytes(512, FrameMemory::System, {}) == 128 * kMiB);
	CHECK(decodedCacheBytes(-1, FrameMemory::System, integrated) == 128 * kMiB);
	CHECK(decodedCacheBytes(std::numeric_limits<int64_t>::max(), FrameMemory::System, integrated) == 4096 * kMiB);
}

TEST_CASE("DecodePlanner carries a pass on past frames it gave back instead of starting over")
{
	FakeDecoder decoder = makeDecoder();
	decoder.frameBytes = 100;
	DecodePlannerConfig config;
	config.maxBytes = 1000;
	DecodePlanner planner(decoder, config);
	planner.load(makeClip({{VideoCodec::H264, {}, 1}}));

	for (int64_t frame = 0; frame < kGopLength; ++frame) {
		REQUIRE(shows(planner, decoder, frame));
	}
	REQUIRE(shows(planner, decoder, 10));
	const uint64_t sent = planner.work().packetsSent;
	const uint64_t resets = planner.work().resets;
	for (int64_t frame = 11; frame < kGopLength; ++frame) {
		REQUIRE(shows(planner, decoder, frame));
	}
	CHECK(planner.work().packetsSent == sent + 19);
	CHECK(planner.work().resets == resets);
}

TEST_CASE("DecodePlanner plays a GOP larger than the cap in reverse with a pass per cap's worth")
{
	FakeDecoder decoder = makeDecoder();
	decoder.frameBytes = 100;
	DecodePlannerConfig config;
	config.maxBytes = 500;
	DecodePlanner planner(decoder, config);
	planner.load(makeClip({{VideoCodec::H264, {}, 1}}));

	for (int64_t frame = kGopLength - 1; frame >= 0; --frame) {
		REQUIRE(shows(planner, decoder, frame));
	}
	// Each pass from the keyframe leaves the five frames before the one asked for:
	// 30, then 25, 20, 15, 10 and 5 packets.
	CHECK(planner.work().packetsSent == 105);
	CHECK(planner.work().resets == 5);
}

TEST_CASE("DecodePlanner does not decode ahead what the cap would only give back")
{
	FakeDecoder decoder = makeDecoder();
	decoder.frameBytes = 100;
	DecodePlannerConfig config;
	config.maxBytes = 2000;
	DecodePlanner planner(decoder, config);
	planner.load(makeClip({{VideoCodec::H264, {}, 3}}));

	for (int64_t frame = 3 * kGopLength - 1; frame >= 0; --frame) {
		REQUIRE(shows(planner, decoder, frame));
		REQUIRE(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
		CHECK(planner.heldBytes() <= config.maxBytes);
	}
	// Without decoding ahead the same walk sends 3 * (30 + 10) packets.
	CHECK(planner.work().packetsSent <= 3 * (kGopLength + 10) + kGopLength);
}

TEST_CASE("DecodePlanner lets go of another GOP a frame at a time, from its far end")
{
	FakeDecoder decoder = makeDecoder();
	decoder.frameBytes = 100;
	DecodePlannerConfig config;
	config.maxBytes = 4000;
	DecodePlanner planner(decoder, config);
	planner.load(makeClip({{VideoCodec::H264, {}, 2}}));

	for (int64_t frame = 0; frame <= kGopLength + 10; ++frame) {
		REQUIRE(shows(planner, decoder, frame));
	}
	const uint64_t sent = planner.work().packetsSent;
	for (int64_t frame = kGopLength - 1; frame >= kGopLength - 29; --frame) {
		REQUIRE(shows(planner, decoder, frame));
	}
	CHECK(planner.work().packetsSent == sent);
}

TEST_CASE("DecodePlanner counts a frame the decoder gives twice once")
{
	FakeDecoder decoder = makeDecoder();
	decoder.twice = 3;
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {}, 1}}));
	for (int64_t frame = 0; frame < kGopLength; ++frame) {
		REQUIRE(shows(planner, decoder, frame));
	}
	REQUIRE(shows(planner, decoder, 3));
	CHECK(decoder.outstanding.size() == planner.heldFrames());
}

TEST_CASE("DecodePlanner plays forward under the cap with a decoder that holds frames back")
{
	FakeDecoder decoder = makeDecoder(3);
	decoder.frameBytes = 100;
	DecodePlannerConfig config;
	config.maxBytes = 1000;
	DecodePlanner planner(decoder, config);
	planner.load(makeClip({{VideoCodec::H264, {}, 3}}));
	for (int64_t frame = 0; frame < 3 * kGopLength; ++frame) {
		REQUIRE(shows(planner, decoder, frame));
	}
	CHECK(planner.work().packetsSent == 3 * kGopLength);
	CHECK(planner.work().resets == 2);
}

TEST_CASE("DecodePlanner stops asking for a frame given back that the decoder no longer gives")
{
	FakeDecoder decoder = makeDecoder();
	decoder.frameBytes = 100;
	DecodePlannerConfig config;
	config.maxBytes = 1000;
	DecodePlanner planner(decoder, config);
	planner.load(makeClip({{VideoCodec::H264, {}, 1}}));
	for (int64_t frame = 0; frame < kGopLength; ++frame) {
		REQUIRE(shows(planner, decoder, frame));
	}
	// Frame 5 was given back for room, and the decoder stops giving it.
	decoder.dropped = {5};
	CHECK(planner.frameAt(timeOf(5)).status == DecodeStatus::InvalidData);
	const uint64_t sent = planner.work().packetsSent;
	CHECK(planner.frameAt(timeOf(5)).status == DecodeStatus::InvalidData);
	CHECK(planner.frameAt(timeOf(5)).status == DecodeStatus::InvalidData);
	CHECK(planner.work().packetsSent == sent);
}

TEST_CASE("DecodePlanner lets go of a later GOP from its end")
{
	FakeDecoder decoder = makeDecoder();
	decoder.frameBytes = 100;
	DecodePlannerConfig config;
	config.maxBytes = 4000;
	DecodePlanner planner(decoder, config);
	planner.load(makeClip({{VideoCodec::H264, {}, 2}}));
	for (int64_t frame = kGopLength; frame < 2 * kGopLength; ++frame) {
		REQUIRE(shows(planner, decoder, frame));
	}
	REQUIRE(shows(planner, decoder, kGopLength - 1));
	// The start of the later GOP, nearest the earlier one, is still held.
	const uint64_t sent = planner.work().packetsSent;
	for (int64_t frame = kGopLength; frame < kGopLength + 10; ++frame) {
		REQUIRE(shows(planner, decoder, frame));
	}
	CHECK(planner.work().packetsSent == sent);
}

TEST_CASE("DecodePlanner finds the packet of each frame without reading through its GOP")
{
	// Reading the GOP from its start to find the packet of each frame, one pass over a GOP of
	// two million packets would take about two million million steps, far past the time a
	// test is given.
	constexpr int64_t kLength = int64_t{1} << 21;
	PassThroughDecoder decoder;
	DecodePlanner planner(decoder);
	planner.load(makeLongClip(kLength, 1));
	const DecodeResult result = planner.frameAt(timeOf(kLength - 1));
	REQUIRE(result.status == DecodeStatus::Ok);
	CHECK(result.frame.pts == kLength - 1);
	CHECK(planner.heldFrames() == static_cast<size_t>(kLength));
}

TEST_CASE("DecodePlanner makes room without walking again over the frames it gave back")
{
	// Room for one frame, so that each frame that comes out gives back the one before it:
	// halfway into the first of two long GOPs, then to the end of the second and a few steps
	// back in it, a pass from its keyframe each. Walking from an end of a GOP over the
	// frames given back, every frame would cost about as many steps as the GOP has packets.
	constexpr int64_t kLength = int64_t{1} << 18;
	constexpr int64_t kStepsBack = 8;
	PassThroughDecoder decoder;
	decoder.frameBytes = 1;
	DecodePlannerConfig config;
	config.maxBytes = 1;
	DecodePlanner planner(decoder, config);
	planner.load(makeLongClip(kLength, 2));
	std::vector<int64_t> frames = {kLength / 2};
	for (int64_t frame = 2 * kLength - 1; frame >= 2 * kLength - 1 - kStepsBack; --frame) {
		frames.push_back(frame);
	}
	for (const int64_t frame : frames) {
		const DecodeResult result = planner.frameAt(timeOf(frame));
		REQUIRE(result.status == DecodeStatus::Ok);
		REQUIRE(result.frame.pts == frame);
	}
	CHECK(planner.heldFrames() == 1);
}

TEST_CASE("DecodePlanner lets go of a long GOP's index with the clip and with a lost device")
{
	// The index grows to the longest GOP a pass went over, so kept on, one long GOP would
	// hold its memory for as long as the player.
	constexpr int64_t kLength = 4096;
	FakeDecoder decoder([](int64_t pts) { return pts % kLength == 0; }, 0);
	DecodePlanner planner(decoder);
	const Clip clip = makeLongClip(kLength, 1);
	planner.load(clip);
	REQUIRE(planner.frameAt(timeOf(kLength - 1)).status == DecodeStatus::Ok);
	CHECK(planner.indexBytes() >= static_cast<size_t>(kLength));
	planner.load(nullptr);
	CHECK(planner.indexBytes() == 0);

	planner.load(clip);
	REQUIRE(planner.frameAt(timeOf(kLength / 2)).status == DecodeStatus::Ok);
	REQUIRE(planner.indexBytes() >= static_cast<size_t>(kLength));
	decoder.receiveFailure = DecodeStatus::DeviceLost;
	REQUIRE(planner.frameAt(timeOf(kLength - 1)).status == DecodeStatus::DeviceLost);
	CHECK(planner.indexBytes() == 0);
	CHECK(decoder.violations == 0);
}

TEST_CASE("DecodePlanner reports a frame the decoder never gives once, under the cap too")
{
	FakeDecoder decoder = makeDecoder();
	decoder.frameBytes = 100;
	decoder.dropped = {5};
	DecodePlannerConfig config;
	config.maxBytes = 300;
	DecodePlanner planner(decoder, config);
	planner.load(makeClip({{VideoCodec::H264, {}, 1}}));

	REQUIRE(shows(planner, decoder, kGopLength - 1));
	CHECK(planner.frameAt(timeOf(5)).status == DecodeStatus::InvalidData);
	const uint64_t sent = planner.work().packetsSent;
	CHECK(planner.frameAt(timeOf(5)).status == DecodeStatus::InvalidData);
	CHECK(planner.work().packetsSent == sent);
}

TEST_CASE("DecodePlanner reports a frame the pass went past without decoding further")
{
	FakeDecoder decoder = makeDecoder();
	decoder.dropped = {5};
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {}, 1}}));

	REQUIRE(shows(planner, decoder, 10));
	const uint64_t sent = planner.work().packetsSent;
	CHECK(planner.frameAt(timeOf(5)).status == DecodeStatus::InvalidData);
	CHECK(planner.work().packetsSent == sent);
	CHECK(planner.work().flushes == 0);
	// The pass goes on from where it was.
	REQUIRE(shows(planner, decoder, 11));
	CHECK(planner.work().packetsSent == sent + 1);
}

TEST_CASE("DecodePlanner stops at the next frame given when one ahead is skipped")
{
	FakeDecoder decoder = makeDecoder();
	decoder.dropped = {5};
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {}, 1}}));

	REQUIRE(shows(planner, decoder, 4));
	CHECK(planner.frameAt(timeOf(5)).status == DecodeStatus::InvalidData);
	const uint64_t sent = planner.work().packetsSent;
	CHECK(sent == 7);
	CHECK(planner.work().flushes == 0);
	// The frame that showed the skip is already out.
	REQUIRE(shows(planner, decoder, 6));
	CHECK(planner.work().packetsSent == sent);
}

TEST_CASE("DecodePlanner remembers a skipped frame after the pass leaves its GOP")
{
	FakeDecoder decoder = makeDecoder();
	decoder.dropped = {10};
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {}, 2}}));

	REQUIRE(shows(planner, decoder, 9));
	CHECK(planner.frameAt(timeOf(10)).status == DecodeStatus::InvalidData);
	REQUIRE(shows(planner, decoder, 11));
	REQUIRE(shows(planner, decoder, kGopLength + 3));
	const uint64_t sent = planner.work().packetsSent;
	CHECK(planner.frameAt(timeOf(10)).status == DecodeStatus::InvalidData);
	CHECK(planner.work().packetsSent == sent);
	// Frames it holds still show without decoding.
	REQUIRE(shows(planner, decoder, 11));
	CHECK(planner.work().packetsSent == sent);
}

TEST_CASE("DecodePlanner opens the decoder again only for another codec or configuration")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder);
	// Each run has a configuration object of its own, the first two with the same bytes.
	planner.load(makeClip({{VideoCodec::H264, {1}, 1},
			       {VideoCodec::H264, {1}, 1},
			       {VideoCodec::Hevc, {1}, 1},
			       {VideoCodec::Hevc, {2}, 1}}));
	for (int64_t frame = 0; frame < 4 * kGopLength; ++frame) {
		CAPTURE(frame);
		REQUIRE(shows(planner, decoder, frame));
	}
	CHECK(planner.work().opens == 3);
	CHECK(planner.work().resets == 1);
}

TEST_CASE("DecodePlanner reads a GOP when a pass over it starts, and holds it until another starts")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder);
	auto owned = std::make_unique<CopiedGops>(makeClip({{VideoCodec::H264, {1, 2, 3}, 3}}));
	CopiedGops &gops = *owned;
	planner.load(std::move(owned));
	for (int64_t frame = 0; frame < 3 * kGopLength; ++frame) {
		CAPTURE(frame);
		REQUIRE(shows(planner, decoder, frame));
	}
	CHECK(gops.reads == std::map<size_t, int>{{0, 1}, {1, 1}, {2, 1}});
	// Frames kept need no read; a GOP decoded again is read again.
	REQUIRE(shows(planner, decoder, 2 * kGopLength + 1));
	REQUIRE(shows(planner, decoder, 5));
	CHECK(gops.reads[0] == 2);
	// Every GOP read is a copy with a configuration object of its own, as one read from
	// disk is, yet one run opens the decoder once.
	CHECK(planner.work().opens == 1);
}

TEST_CASE("DecodePlanner has no frames to show of a GOP that cannot be read, nor reads it again while kept")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder);
	auto owned = std::make_unique<CopiedGops>(makeClip({{VideoCodec::H264, {1}, 5}}));
	CopiedGops &gops = *owned;
	gops.unreadable = {1};
	planner.load(std::move(owned));

	REQUIRE(shows(planner, decoder, 3));
	CHECK(planner.frameAt(timeOf(kGopLength + 2)).status == DecodeStatus::InvalidData);
	const DecodeResult later = planner.frameAt(timeOf(kGopLength + 5));
	CHECK(later.status == DecodeStatus::InvalidData);
	CHECK_FALSE(later.retryAt);
	CHECK(gops.reads[1] == 1);
	// The GOPs around it still play.
	CHECK(shows(planner, decoder, 2 * kGopLength + 4));
	CHECK(shows(planner, decoder, 6));
	CHECK(planner.frameAt(timeOf(kGopLength + 2)).status == DecodeStatus::InvalidData);
	CHECK(gops.reads[1] == 1);
	// Once no longer kept, it is tried again.
	REQUIRE(shows(planner, decoder, 3 * kGopLength));
	REQUIRE(shows(planner, decoder, 4 * kGopLength));
	REQUIRE(shows(planner, decoder, 2 * kGopLength));
	CHECK(planner.keptGopCount() == 2);
	CHECK(planner.prefetch(PlayDirection::Backward) == DecodeStatus::InvalidData);
	CHECK(gops.reads[1] == 2);
	CHECK(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
	CHECK(gops.reads[1] == 2);
	CHECK(shows(planner, decoder, 2 * kGopLength + 1));
}

TEST_CASE("DecodePlanner reads a GOP that was unavailable again after a while")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder, pacedConfig());
	auto owned = std::make_unique<CopiedGops>(makeClip({{VideoCodec::H264, {1}, 4}}));
	CopiedGops &gops = *owned;
	planner.load(std::move(owned));

	REQUIRE(shows(planner, decoder, 2 * kGopLength));
	REQUIRE(shows(planner, decoder, 3));
	const uint64_t sent = planner.work().packetsSent;
	gops.unavailable = {1};
	DecodeResult result = planner.frameAt(timeOf(kGopLength + 2));
	CHECK(result.status == DecodeStatus::InvalidData);
	CHECK(result.retryAt == tapeloop::kGopRetryInterval);
	// Not before then, whichever of its frames is asked for.
	testTime = tapeloop::kGopRetryInterval - Nanoseconds{1};
	result = planner.frameAt(timeOf(kGopLength + 3));
	CHECK(result.status == DecodeStatus::InvalidData);
	CHECK(result.retryAt == tapeloop::kGopRetryInterval);
	CHECK(gops.reads[1] == 1);

	// It took no slot, and the pass under way goes on where it was.
	CHECK(planner.keptGopCount() == 2);
	CHECK(shows(planner, decoder, 2 * kGopLength));
	CHECK(shows(planner, decoder, 3));
	CHECK(planner.work().packetsSent == sent);
	CHECK(shows(planner, decoder, 4));
	CHECK(planner.work().packetsSent == sent + 1);

	// Still gone the second time, and back for the third.
	testTime = tapeloop::kGopRetryInterval;
	result = planner.frameAt(timeOf(kGopLength + 3));
	CHECK(result.status == DecodeStatus::InvalidData);
	CHECK(result.retryAt == 2 * tapeloop::kGopRetryInterval);
	CHECK(gops.reads[1] == 2);
	gops.unavailable.clear();
	testTime = 2 * tapeloop::kGopRetryInterval;
	CHECK(shows(planner, decoder, kGopLength + 3));
	CHECK(shows(planner, decoder, kGopLength + 4));
	CHECK(gops.reads[1] == 3);
}

TEST_CASE("DecodePlanner plays the GOPs around one that is unavailable")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder, pacedConfig());
	auto owned = std::make_unique<CopiedGops>(makeClip({{VideoCodec::H264, {1}, 5}}));
	CopiedGops &gops = *owned;
	gops.unavailable = {1, 3};
	planner.load(std::move(owned));

	CHECK(planner.frameAt(timeOf(kGopLength)).retryAt == tapeloop::kGopRetryInterval);
	CHECK(shows(planner, decoder, 2 * kGopLength));
	CHECK(planner.prefetch(PlayDirection::Backward) == DecodeStatus::InvalidData);
	CHECK(gops.reads[1] == 1);
	// A second one that fails holds back the others too, for twice as long.
	CHECK(planner.frameAt(timeOf(3 * kGopLength)).retryAt == 2 * tapeloop::kGopRetryInterval);
	CHECK(planner.frameAt(timeOf(4 * kGopLength)).retryAt == 2 * tapeloop::kGopRetryInterval);
	CHECK(gops.reads[4] == 0);
	CHECK(shows(planner, decoder, 2 * kGopLength + 1));
	testTime = 2 * tapeloop::kGopRetryInterval;
	CHECK(shows(planner, decoder, 4 * kGopLength));

	// Another clip starts without waiting for what the one before could not read.
	CHECK(planner.frameAt(timeOf(kGopLength)).retryAt);
	planner.load(makeClip({{VideoCodec::H264, {1}, 2}}));
	CHECK(shows(planner, decoder, kGopLength));
}

TEST_CASE("DecodePlanner shows a paused frame however often its GOP was unavailable")
{
	// Asked for by the playhead alone, or decoded ahead of it first.
	for (const bool ahead : {false, true}) {
		CAPTURE(ahead);
		FakeDecoder decoder = makeDecoder();
		DecodePlanner planner(decoder, pacedConfig());
		auto owned = std::make_unique<CopiedGops>(makeClip({{VideoCodec::H264, {1}, 3}}));
		CopiedGops &gops = *owned;
		planner.load(std::move(owned));
		REQUIRE(shows(planner, decoder, 2 * kGopLength));
		gops.unavailable = {1};
		for (int i = 0; ahead && i < 5; ++i) {
			CHECK(planner.prefetch(PlayDirection::Backward) == DecodeStatus::InvalidData);
			testTime += tapeloop::kGopRetryInterval;
		}
		for (int i = 0; i < 5; ++i) {
			CHECK(planner.frameAt(timeOf(2 * kGopLength - 1)).retryAt);
			testTime += tapeloop::kGopRetryInterval;
		}
		CHECK(gops.reads[1] == (ahead ? 10 : 5));
		gops.unavailable.clear();
		CHECK(shows(planner, decoder, 2 * kGopLength - 1));
	}
}

TEST_CASE("DecodePlanner does not take an unavailable GOP for a pass that failed")
{
	for (const bool passFirst : {true, false}) {
		CAPTURE(passFirst);
		FakeDecoder decoder = makeDecoder();
		DecodePlanner planner(decoder, pacedConfig());
		auto owned = std::make_unique<CopiedGops>(makeClip({{VideoCodec::H264, {1}, 2}}));
		CopiedGops &gops = *owned;
		planner.load(std::move(owned));
		REQUIRE(shows(planner, decoder, 0));
		const Nanoseconds wanted = timeOf(kGopLength + 4);

		const auto failPass = [&] {
			decoder.failOnce = kGopLength + 2;
			const DecodeResult result = planner.frameAt(wanted);
			CHECK(result.status == DecodeStatus::InvalidData);
			CHECK_FALSE(result.retryAt);
		};
		if (passFirst) {
			failPass();
		}
		gops.unavailable = {1};
		for (int i = 0; i < 3; ++i) {
			CHECK(planner.frameAt(wanted).retryAt);
			testTime += tapeloop::kGopRetryInterval;
		}
		gops.unavailable.clear();
		if (!passFirst) {
			failPass();
		}
		CHECK(shows(planner, decoder, kGopLength + 4));
	}
}

TEST_CASE("DecodePlanner carries a pass on around an unavailable GOP while the decoder holds a frame back")
{
	FakeDecoder decoder = makeDecoder(1);
	DecodePlanner planner(decoder, pacedConfig());
	auto owned = std::make_unique<CopiedGops>(makeClip({{VideoCodec::H264, {1}, 3}}));
	CopiedGops &gops = *owned;
	gops.unavailable = {0, 2};
	planner.load(std::move(owned));

	// Frame 5 of the middle GOP is still inside the decoder while the GOP before cannot be
	// read ahead, more often than a GOP the decoder refuses is tried.
	REQUIRE(shows(planner, decoder, kGopLength + 4));
	REQUIRE(planner.work().packetsSent == 6);
	for (int i = 0; i < 5; ++i) {
		CHECK(planner.prefetch(PlayDirection::Backward) == DecodeStatus::InvalidData);
		testTime += tapeloop::kGopRetryInterval;
	}
	CHECK(gops.reads[0] == 5);
	CHECK(shows(planner, decoder, kGopLength + 5));
	CHECK(planner.work().packetsSent == 7);

	// Frame 6 is inside while the GOP after cannot be read.
	for (int i = 0; i < 5; ++i) {
		CHECK(planner.frameAt(timeOf(2 * kGopLength)).retryAt);
		testTime += tapeloop::kGopRetryInterval;
	}
	CHECK(gops.reads[2] == 5);
	CHECK(shows(planner, decoder, kGopLength + 6));
	CHECK(planner.work().packetsSent == 8);
	CHECK(planner.work().resets == 0);

	// Frame 7 is inside when the GOP after starts at last, and is not taken for one of its own.
	gops.unavailable.clear();
	const uint64_t received = planner.work().framesReceived;
	CHECK(shows(planner, decoder, 2 * kGopLength));
	CHECK(planner.work().framesReceived == received + 1);
	CHECK(planner.work().packetsSent == 8 + 2);
	CHECK(planner.work().resets == 1);
	CHECK(shows(planner, decoder, 2 * kGopLength + 1));
	CHECK(shows(planner, decoder, kGopLength - 1));
	CHECK(shows(planner, decoder, kGopLength + 7));
}

TEST_CASE("DecodePlanner gives up on a refused GOP though a read fails between its passes")
{
	FakeDecoder decoder = makeDecoder();
	decoder.refused = {kGopLength + 2};
	DecodePlanner planner(decoder, pacedConfig());
	auto owned = std::make_unique<CopiedGops>(makeClip({{VideoCodec::H264, {1}, 2}}));
	CopiedGops &gops = *owned;
	planner.load(std::move(owned));

	const Nanoseconds wanted = timeOf(kGopLength + 4);
	CHECK_FALSE(planner.frameAt(wanted).retryAt);
	gops.unavailable = {1};
	CHECK(planner.frameAt(wanted).retryAt);
	gops.unavailable.clear();
	testTime += tapeloop::kGopRetryInterval;
	CHECK_FALSE(planner.frameAt(wanted).retryAt);
	const uint64_t sent = planner.work().packetsSent;
	CHECK(sent == 2 * 3);
	CHECK(planner.frameAt(wanted).status == DecodeStatus::InvalidData);
	CHECK(planner.work().packetsSent == sent);
}

TEST_CASE("DecodePlanner tries a refused GOP again after a turn at an unavailable one")
{
	FakeDecoder decoder = makeDecoder();
	decoder.refused = {20};
	DecodePlanner planner(decoder, pacedConfig());
	auto owned = std::make_unique<CopiedGops>(makeClip({{VideoCodec::H264, {1}, 2}}));
	owned->unavailable = {1};
	planner.load(std::move(owned));

	for (int i = 0; i < 3; ++i) {
		CHECK(planner.frameAt(timeOf(25)).status != DecodeStatus::Ok);
	}
	REQUIRE(planner.work().packetsSent == 2 * 21);
	decoder.refused.clear();
	CHECK(planner.frameAt(timeOf(kGopLength)).retryAt);
	CHECK(shows(planner, decoder, 25));
}

TEST_CASE("DecodePlanner does not ask again for a damaged GOP after an unavailable one")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder, pacedConfig());
	auto owned = std::make_unique<CopiedGops>(makeClip({{VideoCodec::H264, {1}, 2}}));
	owned->unreadable = {0};
	owned->unavailable = {1};
	planner.load(std::move(owned));

	CHECK_FALSE(planner.frameAt(timeOf(0)).retryAt);
	CHECK(planner.frameAt(timeOf(kGopLength)).retryAt);
	const DecodeResult damaged = planner.frameAt(timeOf(0));
	CHECK(damaged.status == DecodeStatus::InvalidData);
	CHECK_FALSE(damaged.retryAt);
}

TEST_CASE("DecodePlanner stops asking for a replay that is never saved")
{
	const tapeloop::test::TempDirectory dir;
	const tapeloop::ReplayCapture capture =
		tapeloop::test::captureOf(dir.path(), {tapeloop::test::sourceOf("a", tapeloop::test::makeGops(1))});
	const Nanoseconds first = capture.start;
	FakeDecoder decoder([](int64_t pts) { return pts % tapeloop::test::kGopLength == 0; }, 0);
	// Files that come late, and files that never do.
	for (const bool late : {true, false}) {
		CAPTURE(late);
		DecodePlanner planner(decoder, pacedConfig());
		const auto files = std::make_shared<tapeloop::ReplayFiles>();
		planner.load(std::make_unique<tapeloop::StoredGops>(files, tapeloop::indexOf(capture).sources.front(),
								    std::vector<std::weak_ptr<const tapeloop::Gop>>{}));
		CHECK(planner.frameAt(first).retryAt);
		if (late) {
			const tapeloop::WrittenReplay written = tapeloop::ReplayWriter().write(capture);
			files->set(written.manifest, std::make_shared<const tapeloop::ReplayIndex>(written.index));
			testTime += std::chrono::seconds{1};
			CHECK(planner.frameAt(first).status == DecodeStatus::Ok);
			continue;
		}
		while (planner.frameAt(first).retryAt) {
			testTime += tapeloop::kGopRetryInterval;
			REQUIRE(testTime < std::chrono::seconds{10});
		}
		CHECK(testTime > std::chrono::seconds{2});
	}
}

TEST_CASE("DecodePlanner leaves GOPs alone for longer when their reads take long to fail")
{
	using namespace std::chrono_literals;
	struct Case {
		Nanoseconds takes;
		Nanoseconds held;
	};
	for (const Case &slow : {Case{10ms, 250ms}, Case{5s, 20s}, Case{1min, 30s}}) {
		CAPTURE(slow.takes.count());
		FakeDecoder decoder = makeDecoder();
		DecodePlanner planner(decoder, pacedConfig());
		auto owned = std::make_unique<CopiedGops>(makeClip({{VideoCodec::H264, {1}, 4}}));
		CopiedGops &gops = *owned;
		gops.unavailable = {1, 3};
		Nanoseconds takes = slow.takes;
		gops.whenUnavailable = [&takes] {
			testTime += takes;
		};
		planner.load(std::move(owned));

		// Counted from the end of the read.
		CHECK(planner.frameAt(timeOf(kGopLength)).retryAt == slow.takes + slow.held);
		testTime = slow.takes + slow.held - 1ns;
		CHECK(planner.frameAt(timeOf(kGopLength + 1)).retryAt == slow.takes + slow.held);
		CHECK(gops.reads[1] == 1);

		// Another that fails at once waits less, and does not bring the slow one back
		// sooner.
		testTime = slow.takes;
		takes = 0ns;
		const Nanoseconds shared = 2 * tapeloop::kGopRetryInterval;
		CHECK(planner.frameAt(timeOf(3 * kGopLength)).retryAt == slow.takes + shared);
		const Nanoseconds both = std::max<Nanoseconds>(slow.held, shared);
		testTime = slow.takes + both - 1ns;
		CHECK(planner.frameAt(timeOf(kGopLength)).retryAt == slow.takes + both);
		CHECK(gops.reads[1] == 1);
		testTime += 1ns;
		gops.unavailable.clear();
		CHECK(shows(planner, decoder, kGopLength));

		// Nor does what one clip could not read hold back the next.
		gops.unavailable = {0, 2};
		takes = slow.takes;
		CHECK(planner.frameAt(timeOf(0)).retryAt);
		CHECK(planner.frameAt(timeOf(2 * kGopLength)).retryAt);
		auto next = std::make_unique<CopiedGops>(makeClip({{VideoCodec::H264, {1}, 2}}));
		next->unavailable = {1};
		planner.load(std::move(next));
		CHECK(shows(planner, decoder, 0));
		CHECK(planner.frameAt(timeOf(kGopLength)).retryAt == testTime + tapeloop::kGopRetryInterval);
	}
}

TEST_CASE("DecodePlanner soon reads a GOP that has not failed after two that failed slowly")
{
	using namespace std::chrono_literals;
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder, pacedConfig());
	auto owned = std::make_unique<CopiedGops>(makeClip({{VideoCodec::H264, {1}, 7}}));
	CopiedGops &gops = *owned;
	gops.unavailable = {1, 2};
	gops.whenUnavailable = [] {
		testTime += 5s;
	};
	planner.load(std::move(owned));

	CHECK(planner.frameAt(timeOf(kGopLength)).retryAt == 25s);
	CHECK(planner.frameAt(timeOf(2 * kGopLength)).retryAt == 30s);
	// A third waits as long as the last read took to fail, and not four times that.
	CHECK(planner.frameAt(timeOf(4 * kGopLength)).retryAt == 15s);
	testTime = 15s - 1ns;
	CHECK(planner.frameAt(timeOf(4 * kGopLength)).retryAt == 15s);
	CHECK(gops.reads[4] == 0);
	testTime = 15s;
	CHECK(shows(planner, decoder, 4 * kGopLength));
	CHECK(shows(planner, decoder, 5 * kGopLength));

	// Those that failed wait their own time, each from its own read.
	testTime = 25s - 1ns;
	CHECK(planner.frameAt(timeOf(kGopLength)).retryAt == 25s);
	CHECK(planner.frameAt(timeOf(2 * kGopLength)).retryAt == 30s);
	CHECK(gops.unavailableReads == 2);
	gops.unavailable.clear();
	testTime = 25s;
	CHECK(shows(planner, decoder, kGopLength));
	CHECK(planner.frameAt(timeOf(2 * kGopLength)).retryAt == 30s);
	testTime = 30s;
	CHECK(shows(planner, decoder, 2 * kGopLength));
}

TEST_CASE("DecodePlanner holds a GOP that has not failed back for half a minute at most")
{
	using namespace std::chrono_literals;
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder, pacedConfig());
	auto owned = std::make_unique<CopiedGops>(makeClip({{VideoCodec::H264, {1}, 4}}));
	owned->unavailable = {0, 1};
	owned->whenUnavailable = [] {
		testTime += 1min;
	};
	planner.load(std::move(owned));

	CHECK(planner.frameAt(timeOf(0)).retryAt == 90s);
	// The first still waits when this read begins, and no longer when it ends.
	CHECK(planner.frameAt(timeOf(kGopLength)).retryAt == 150s);
	CHECK(planner.frameAt(timeOf(3 * kGopLength)).retryAt == 150s);
	testTime = 150s;
	CHECK(shows(planner, decoder, 3 * kGopLength));
}

TEST_CASE("DecodePlanner forgets the GOP free soonest when a fourth fails")
{
	using namespace std::chrono_literals;
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder, pacedConfig());
	auto owned = std::make_unique<CopiedGops>(makeClip({{VideoCodec::H264, {1}, 4}}));
	CopiedGops &gops = *owned;
	gops.unavailable = {0, 1, 2, 3};
	Nanoseconds takes{0};
	gops.whenUnavailable = [&takes] {
		testTime += takes;
	};
	planner.load(std::move(owned));
	const auto retryAfter = [&](int64_t gop, Nanoseconds readTakes) {
		takes = readTakes;
		return planner.frameAt(timeOf(gop * kGopLength)).retryAt;
	};

	CHECK(retryAfter(0, 7s) == 35s);
	CHECK(retryAfter(1, 3s) == 22s);
	testTime = 13s;
	CHECK(retryAfter(2, 2s) == 23s);
	testTime = 17s;
	CHECK(retryAfter(3, 1s) == 22s);
	REQUIRE(gops.unavailableReads == 4);
	// The second waits only for the pause all share now, the first and the third their own.
	CHECK(planner.frameAt(timeOf(kGopLength)).retryAt == 19s);
	testTime = 19s;
	CHECK(planner.frameAt(timeOf(0)).retryAt == 35s);
	CHECK(planner.frameAt(timeOf(2 * kGopLength)).retryAt == 23s);
	CHECK(planner.frameAt(timeOf(3 * kGopLength)).retryAt == 22s);
	CHECK(gops.unavailableReads == 4);
	gops.unavailable.clear();
	CHECK(shows(planner, decoder, kGopLength));
}

TEST_CASE("DecodePlanner decodes a frame again after its decoder ran out of memory")
{
	for (const bool opening : {true, false}) {
		CAPTURE(opening);
		FakeDecoder decoder = makeDecoder();
		DecodePlanner planner(decoder, pacedConfig());
		planner.load(makeClip({{VideoCodec::H264, {1}, 1}, {VideoCodec::Hevc, {2}, 1}}));
		REQUIRE(shows(planner, decoder, 2));
		(opening ? decoder.openStatus : decoder.receiveFailure) = DecodeStatus::OutOfMemory;
		const DecodeResult result = planner.frameAt(timeOf(kGopLength + 3));
		CHECK(result.status == DecodeStatus::OutOfMemory);
		CHECK_FALSE(result.retryAt);
		decoder.openStatus = DecodeStatus::Ok;
		CHECK(shows(planner, decoder, kGopLength + 3));
		CHECK(shows(planner, decoder, kGopLength + 1));
		CHECK(shows(planner, decoder, 2));
	}
}

TEST_CASE("DecodePlanner shows GOPs in memory while it leaves the files alone")
{
	const tapeloop::test::TempDirectory dir;
	const tapeloop::test::Gops written = tapeloop::test::makeGops(5);
	const tapeloop::ReplayCapture capture =
		tapeloop::test::captureOf(dir.path(), {tapeloop::test::sourceOf("a", written)});
	const tapeloop::WrittenReplay replay = tapeloop::ReplayWriter().write(capture);
	const tapeloop::StoredSource &source = replay.index.sources.front();
	const std::filesystem::path segment =
		tapeloop::segmentPath(replay.manifest, source, source.gops.front().segment);
	const std::filesystem::path away = dir.path() / "away";
	// The buffer still holds the last GOP.
	const std::vector<std::weak_ptr<const tapeloop::Gop>> live{{}, {}, {}, {}, written[4]};

	// Files known from the start, and files that come once it plays, as in the plugin.
	for (const bool late : {false, true}) {
		CAPTURE(late);
		FakeDecoder decoder([](int64_t pts) { return pts % tapeloop::test::kGopLength == 0; }, 0);
		DecodePlannerConfig config = pacedConfig();
		config.keptGops = 1;
		DecodePlanner planner(decoder, config);
		const auto show = [&](size_t gop) {
			return planner.frameAt(written[gop]->packets()[0].time);
		};
		const auto files = std::make_shared<tapeloop::ReplayFiles>();
		planner.load(late ? std::make_unique<tapeloop::StoredGops>(
					    files, tapeloop::indexOf(capture).sources.front(), live)
				  : std::make_unique<tapeloop::StoredGops>(replay.manifest, source, live));
		files->set(replay.manifest, std::make_shared<const tapeloop::ReplayIndex>(replay.index));
		// The first is read before the file goes.
		REQUIRE(show(0).status == DecodeStatus::Ok);
		std::filesystem::rename(segment, away);
		CHECK(show(1).retryAt);
		CHECK(show(2).retryAt);
		CHECK(show(4).status == DecodeStatus::Ok);
		CHECK(show(0).status == DecodeStatus::Ok);
		CHECK(show(1).retryAt);
		// Nor do they end the wait of a GOP that needs its file, though it is back.
		std::filesystem::rename(away, segment);
		CHECK(show(3).retryAt);
		CHECK(decoder.violations == 0);
	}
}

TEST_CASE("DecodePlanner decodes a GOP it kept in part ahead once it is no longer unavailable")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder, pacedConfig());
	auto owned = std::make_unique<CopiedGops>(makeClip({{VideoCodec::H264, {1}, 3}}));
	CopiedGops &gops = *owned;
	planner.load(std::move(owned));

	REQUIRE(shows(planner, decoder, kGopLength + 3));
	REQUIRE(shows(planner, decoder, 2 * kGopLength));
	gops.unavailable = {1};
	CHECK(planner.prefetch(PlayDirection::Backward) == DecodeStatus::InvalidData);
	gops.unavailable.clear();
	testTime += tapeloop::kGopRetryInterval;
	CHECK(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
	const uint64_t sent = planner.work().packetsSent;
	CHECK(shows(planner, decoder, 2 * kGopLength - 1));
	CHECK(planner.work().packetsSent == sent);
}

TEST_CASE("DecodePlanner still decodes a good GOP ahead after the playhead turned round")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1}, 3}}));

	// Back and forth inside the middle GOP, which is kept in part.
	REQUIRE(shows(planner, decoder, kGopLength + 3));
	REQUIRE(shows(planner, decoder, kGopLength + 2));
	REQUIRE(shows(planner, decoder, 2 * kGopLength));
	CHECK(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
	const uint64_t sent = planner.work().packetsSent;
	CHECK(shows(planner, decoder, 2 * kGopLength - 1));
	CHECK(planner.work().packetsSent == sent);
}

TEST_CASE("DecodePlanner tries GOPs that stay unavailable a few times a second at most")
{
	// Back and forth over every GOP, or back over one.
	for (const bool everywhere : {true, false}) {
		CAPTURE(everywhere);
		FakeDecoder decoder = makeDecoder();
		DecodePlanner planner(decoder, pacedConfig());
		auto owned = std::make_unique<CopiedGops>(makeClip({{VideoCodec::H264, {1}, 5}}));
		CopiedGops &gops = *owned;
		gops.unavailable = {0, 1, 2, 3, 4};
		planner.load(std::move(owned));

		// Ten seconds of a 60 Hz canvas.
		for (int64_t tick = 0; tick < 600; ++tick) {
			const int64_t frame = everywhere ? tick * 37 % (5 * kGopLength)
							 : 3 * kGopLength - 1 - tick % kGopLength;
			CHECK(planner.frameAt(timeOf(frame)).retryAt);
			CHECK(planner.prefetch(PlayDirection::Backward) ==
			      (frame < kGopLength ? DecodeStatus::Ok : DecodeStatus::InvalidData));
			testTime += Nanoseconds{16'666'667};
		}
		CHECK(gops.unavailableReads <= testTime / tapeloop::kGopRetryInterval + 2);
		CHECK(gops.unavailableReads >= testTime / tapeloop::kGopRetryInterval / 2);
		CHECK(planner.keptGopCount() == 0);
		CHECK(decoder.sessions.empty());
	}
}

TEST_CASE("DecodePlanner plays a stored replay on once its segment is back")
{
	const tapeloop::test::TempDirectory dir;
	const tapeloop::test::Gops written = tapeloop::test::makeGops(3);
	const tapeloop::WrittenReplay replay = tapeloop::ReplayWriter().write(
		tapeloop::test::captureOf(dir.path(), {tapeloop::test::sourceOf("a", written)}));
	const tapeloop::StoredSource &source = replay.index.sources.front();
	const std::filesystem::path segment =
		tapeloop::segmentPath(replay.manifest, source, source.gops.front().segment);
	const std::filesystem::path away = dir.path() / "away";

	FakeDecoder decoder([](int64_t pts) { return pts % tapeloop::test::kGopLength == 0; }, 0);
	DecodePlanner planner(decoder, pacedConfig());
	planner.load(std::make_unique<tapeloop::StoredGops>(replay.manifest, source,
							    std::vector<std::weak_ptr<const tapeloop::Gop>>{}));
	REQUIRE(planner.frameAt(written[0]->packets()[4].time).status == DecodeStatus::Ok);
	std::filesystem::rename(segment, away);
	CHECK(planner.frameAt(written[1]->packets()[0].time).status == DecodeStatus::InvalidData);
	std::filesystem::rename(away, segment);
	testTime += tapeloop::kGopRetryInterval;
	const DecodeResult result = planner.frameAt(written[1]->packets()[1].time);
	REQUIRE(result.status == DecodeStatus::Ok);
	CHECK(result.frame.time == written[1]->packets()[1].time);
	CHECK(decoder.violations == 0);
}

namespace {

// Reads a stored replay, one allocation failing in the read asked to fail.
class StarvedGops final : public tapeloop::GopSource {
public:
	explicit StarvedGops(std::unique_ptr<tapeloop::StoredGops> gops) : gops_(std::move(gops)) {}

	size_t gopCount() const noexcept override { return gops_->gopCount(); }
	size_t packetCount(size_t gop) const noexcept override { return gops_->packetCount(gop); }
	tapeloop::FrameLocation locate(Nanoseconds t) const noexcept override { return gops_->locate(t); }
	std::vector<Nanoseconds> frameTimes() const override { return gops_->frameTimes(); }
	tapeloop::GopRead read(size_t gop) noexcept override
	{
		if (!failAt) {
			return gops_->read(gop);
		}
		const tapeloop::test::AllocationFailure failure(*failAt);
		failAt.reset();
		const tapeloop::GopRead read = gops_->read(gop);
		triggered = failure.triggered();
		return read;
	}

	std::optional<size_t> failAt;
	bool triggered = false;

private:
	std::unique_ptr<tapeloop::StoredGops> gops_;
};

} // namespace

TEST_CASE("DecodePlanner plays a stored replay on once there is memory to read it")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocation failures cannot be injected in this configuration");
	}
	const tapeloop::test::TempDirectory dir;
	const tapeloop::test::Gops written = tapeloop::test::makeGops(2);
	const tapeloop::WrittenReplay replay = tapeloop::ReplayWriter().write(
		tapeloop::test::captureOf(dir.path(), {tapeloop::test::sourceOf("a", written)}));
	const auto timeAt = [&](size_t gop, size_t packet) {
		return written[gop]->packets()[packet].time;
	};

	int failed = 0;
	bool triggered = true;
	for (size_t skip = 0; triggered; ++skip) {
		CAPTURE(skip);
		FakeDecoder decoder([](int64_t pts) { return pts % tapeloop::test::kGopLength == 0; }, 0);
		DecodePlanner planner(decoder, pacedConfig());
		auto owned = std::make_unique<StarvedGops>(
			std::make_unique<tapeloop::StoredGops>(replay.manifest, replay.index.sources.front(),
							       std::vector<std::weak_ptr<const tapeloop::Gop>>{}));
		StarvedGops &gops = *owned;
		planner.load(std::move(owned));
		REQUIRE(planner.frameAt(timeAt(0, 4)).status == DecodeStatus::Ok);
		gops.failAt = skip;
		failed += planner.frameAt(timeAt(1, 0)).status == DecodeStatus::Ok ? 0 : 1;
		triggered = gops.triggered;
		testTime += tapeloop::kGopRetryInterval;
		CHECK(planner.frameAt(timeAt(1, 1)).status == DecodeStatus::Ok);
		CHECK(planner.frameAt(timeAt(1, 0)).status == DecodeStatus::Ok);
	}
	CHECK(failed > 0);
}

TEST_CASE("DecodePlanner starts a pass over again when a GOP that cannot be read takes its slot")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder, DecodePlannerConfig{1});
	auto owned = std::make_unique<CopiedGops>(makeClip({{VideoCodec::H264, {1}, 2}}));
	owned->unreadable = {1};
	planner.load(std::move(owned));

	REQUIRE(shows(planner, decoder, 3));
	CHECK(planner.frameAt(timeOf(kGopLength + 2)).status == DecodeStatus::InvalidData);
	CHECK(decoder.outstanding.empty());
	// The pass over GOP 0 had gone past frame 2, whose slot is gone.
	CHECK(shows(planner, decoder, 2));
	CHECK(planner.work().resets == 1);
}

namespace {

// Answers with whatever place it is told to, as a source built from a damaged file might.
class MisplacingGops final : public tapeloop::GopSource {
public:
	size_t gopCount() const noexcept override { return 1; }
	size_t packetCount(size_t) const noexcept override { return 2; }
	tapeloop::FrameLocation locate(Nanoseconds) const noexcept override { return at; }
	std::vector<Nanoseconds> frameTimes() const override { return {}; }
	tapeloop::GopRead read(size_t) noexcept override
	{
		++reads;
		return {};
	}

	tapeloop::FrameLocation at;
	int reads = 0;
};

} // namespace

TEST_CASE("DecodePlanner refuses a frame its source places outside its GOPs")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder);
	auto owned = std::make_unique<MisplacingGops>();
	MisplacingGops &gops = *owned;
	planner.load(std::move(owned));

	gops.at = {1, 0};
	CHECK(planner.frameAt(timeOf(0)).status == DecodeStatus::InvalidData);
	gops.at = {0, 2};
	CHECK(planner.frameAt(timeOf(0)).status == DecodeStatus::InvalidData);
	CHECK(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
	CHECK(gops.reads == 0);
	CHECK(planner.keptGopCount() == 0);
}

TEST_CASE("DecodePlanner has nothing to show without GOPs")
{
	FakeDecoder decoder = makeDecoder();
	DecodePlanner planner(decoder);
	planner.load(makeClip({{VideoCodec::H264, {1}, 1}}));
	REQUIRE(shows(planner, decoder, 1));
	planner.load(nullptr);
	CHECK(planner.frameAt(timeOf(0)).status == DecodeStatus::NoFrame);
	CHECK(planner.prefetch(PlayDirection::Backward) == DecodeStatus::Ok);
	CHECK(decoder.outstanding.empty());
}
