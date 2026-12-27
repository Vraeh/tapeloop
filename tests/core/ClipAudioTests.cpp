// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioRing.hpp"
#include "core/AudioSlice.hpp"
#include "core/Clip.hpp"
#include "core/GopReader.hpp"
#include "core/GopSource.hpp"
#include "core/MediaTime.hpp"
#include "core/MomentCutter.hpp"
#include "core/ReplayWriter.hpp"
#include "core/SourceBuffer.hpp"

#include "AllocationCounter.hpp"
#include "CopiedGops.hpp"
#include "FakeAudioEncoder.hpp"
#include "SyntheticEncoder.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <vector>

using tapeloop::AudioBlock;
using tapeloop::AudioEncodeStatus;
using tapeloop::AudioFormat;
using tapeloop::AudioRead;
using tapeloop::AudioRing;
using tapeloop::AudioSlice;
using tapeloop::Clip;
using tapeloop::ClipGops;
using tapeloop::cutMoment;
using tapeloop::EncodedAudioPacket;
using tapeloop::GopSource;
using tapeloop::MomentCut;
using tapeloop::MomentSource;
using tapeloop::Nanoseconds;
using tapeloop::ReplayFiles;
using tapeloop::sliceAudio;
using tapeloop::SourceBuffer;
using tapeloop::StoredGops;
using tapeloop::test::AllocationFailure;
using tapeloop::test::CopiedGops;
using tapeloop::test::encodeSilence;
using tapeloop::test::FakeAudioEncoder;
using tapeloop::test::HeldSamples;
using tapeloop::test::RingSink;
using tapeloop::test::SyntheticEncoder;

using namespace std::chrono_literals;

namespace {

using Blocks = std::vector<std::shared_ptr<const AudioBlock>>;

constexpr AudioFormat kStereo{48000, 2, 2};
constexpr AudioFormat kMono{48000, 1, 1};
constexpr Nanoseconds kStart{5'000'000'000};

constexpr tapeloop::Rational kPacketLength{FakeAudioEncoder::kPacketSamples, kStereo.sampleRate};

// The time of a packet of the audio, counted from the one at kStart.
Nanoseconds timeOf(int64_t packet)
{
	return kStart + Nanoseconds{tapeloop::rescale(packet, kPacketLength, tapeloop::kNanosecondTimebase)};
}

// A run of the fake encoder from the time of a packet on, whole. Its last block is the one
// being filled.
void record(AudioRing &ring, int64_t first, int64_t packets, const AudioFormat &format = kStereo)
{
	FakeAudioEncoder encoder;
	encoder.packetSize = sizeof(HeldSamples);
	REQUIRE(encoder.start(format, timeOf(first)) == AudioEncodeStatus::Ok);
	ring.startRun(encoder.run());
	RingSink sink(ring);
	const auto frames = static_cast<uint32_t>(packets * FakeAudioEncoder::kPacketSamples);
	REQUIRE(encodeSilence(encoder, frames, sink) == AudioEncodeStatus::Ok);
	REQUIRE(encoder.finish(sink) == AudioEncodeStatus::Ok);
	REQUIRE(sink.refused == 0);
}

// A buffer of frames as long as the packets of the audio, six to a GOP and so four GOPs to a
// block: with the right origin they start right where packets and blocks do.
struct Camera {
	explicit Camera(int64_t frames, Nanoseconds origin = kStart, Nanoseconds window = 1h)
		: encoder({.frameTimebase = kPacketLength,
			   .gopLength = 6,
			   .keyframeSize = 40,
			   .frameSize = 10,
			   .origin = origin}),
		  buffer({.window = window,
			  .maxBytes = std::numeric_limits<size_t>::max(),
			  .frameDuration = encoder.frameDuration()})
	{
		while (encoder.nextFrame() < frames) {
			buffer.push(encoder.next());
		}
	}

	SyntheticEncoder encoder;
	SourceBuffer buffer;
};

Blocks allOf(const AudioRing &ring)
{
	return ring.clip(Nanoseconds::min(), Nanoseconds::max());
}

StoredGops storedWith(const Blocks &blocks)
{
	return StoredGops(std::filesystem::path(), {}, {}, 0, {blocks.begin(), blocks.end()});
}

bool same(const AudioSlice &a, const AudioSlice &b)
{
	return a.endTime == b.endTime && a.byteSize == b.byteSize &&
	       std::equal(a.packets.begin(), a.packets.end(), b.packets.begin(), b.packets.end(),
			  [](const EncodedAudioPacket &x, const EncodedAudioPacket &y) {
				  return x.time == y.time && x.samples == y.samples && x.preroll == y.preroll &&
					 std::equal(x.data.begin(), x.data.end(), y.data.begin(), y.data.end());
			  });
}

// The packets of a slice that are heard. Each needs the one before it to be decoded.
std::vector<HeldSamples> heardIn(const AudioSlice &slice)
{
	std::vector<HeldSamples> heard;
	std::optional<HeldSamples> previous;
	for (const EncodedAudioPacket &packet : slice.packets) {
		const std::optional<HeldSamples> held = FakeAudioEncoder::heldSamples(packet.data);
		REQUIRE(held);
		if (!packet.preroll) {
			REQUIRE(previous);
			REQUIRE(previous->runStart == held->runStart);
			REQUIRE(previous->first + previous->count == held->first);
			heard.push_back(*held);
		}
		previous = held;
	}
	return heard;
}

} // namespace

TEST_CASE("the GOPs of a clip have the audio the ring held when it was cut", "[audio]")
{
	// A run on its own, another in another format, and one right after it in the same.
	AudioRing ring;
	record(ring, 0, 60);
	record(ring, 63, 30, kMono);
	record(ring, 93, 40, kMono);
	const Blocks held = allOf(ring);
	REQUIRE(held.size() == 7);

	constexpr int64_t kFrames = 135;
	const Nanoseconds shift = GENERATE(-1ns, 0ns, 1ns, 10'666'666ns);
	const Camera camera(kFrames, kStart + shift);
	const std::vector<MomentSource> sources = {{"a", camera.buffer}};
	CAPTURE(shift);

	for (int64_t anchor = 0; anchor < kFrames; ++anchor) {
		for (const Nanoseconds preRoll : {0ns, Nanoseconds{100ms}, Nanoseconds{1h}}) {
			CAPTURE(anchor, preRoll);
			const MomentCut cut = cutMoment(sources, camera.encoder.timeOf(anchor), preRoll, &ring);
			REQUIRE(cut.moment.clips.size() == 1);
			const Clip &clip = cut.moment.clips.front().clip;
			ClipGops gops(clip);
			StoredGops stored = storedWith({clip.audio().begin(), clip.audio().end()});
			for (const auto &gop : clip.gops()) {
				const Nanoseconds from = gop->startTime();
				const Nanoseconds to = std::min(gop->endTime(), clip.endTime());
				const AudioSlice expected = sliceAudio(held, from, to);
				REQUIRE(same(sliceAudio(clip.audio(), from, to), expected));
				for (GopSource *source :
				     {static_cast<GopSource *>(&gops), static_cast<GopSource *>(&stored)}) {
					const AudioRead read = source->readAudio(from, to);
					REQUIRE_FALSE(read.unavailable);
					REQUIRE(same(read.slice, expected));
				}
			}
		}
	}
}

TEST_CASE("a read of any part of a clip gives the audio of that part", "[audio]")
{
	AudioRing ring;
	record(ring, 0, 60);
	record(ring, 63, 30, kMono);
	record(ring, 93, 40, kMono);
	const Camera camera(135);
	const MomentCut cut =
		cutMoment(std::vector<MomentSource>{{"a", camera.buffer}}, camera.encoder.timeOf(134), 1h, &ring);
	REQUIRE(cut.moment.clips.size() == 1);
	const Blocks held = allOf(ring);
	ClipGops gops(cut.moment.clips.front().clip);

	size_t heard = 0;
	for (int64_t packet = -2; packet < 135; ++packet) {
		for (const Nanoseconds shift : {-1ns, 0ns, 1ns}) {
			const Nanoseconds from = timeOf(packet) + shift;
			for (const Nanoseconds length : {-1ns, 0ns, 1ns, Nanoseconds{21ms}, Nanoseconds{700ms}}) {
				CAPTURE(packet, shift, length);
				const AudioRead read = gops.readAudio(from, from + length);
				REQUIRE_FALSE(read.unavailable);
				REQUIRE(same(read.slice, sliceAudio(held, from, from + length)));
				heard += heardIn(read.slice).size();
			}
		}
	}
	CHECK(heard > 0);
	CHECK(gops.readAudio(Nanoseconds::min(), Nanoseconds::max()).slice.blocks.size() == 4);
	CHECK(gops.readAudio(Nanoseconds::max(), Nanoseconds::min()).slice.empty());
}

TEST_CASE("each clip of a moment has the audio of its own span and no more than a block besides", "[audio]")
{
	constexpr int64_t kFrames = 600;
	AudioRing ring;
	record(ring, 0, kFrames);
	const Camera whole(kFrames);
	const Camera brief(kFrames, kStart + 5ms, 2s);
	const Camera stopped(300, kStart + 7ms);
	const Camera idle(0);
	const std::vector<MomentSource> sources = {{"whole", whole.buffer},
						   {"brief", brief.buffer},
						   {"stopped", stopped.buffer},
						   {"idle", idle.buffer}};
	const Nanoseconds anchor = whole.encoder.timeOf(kFrames - 1);
	const MomentCut cut = cutMoment(sources, anchor, 10s, &ring);
	CHECK(cut.skipped == std::vector<std::string>{"idle"});
	REQUIRE(cut.moment.clips.size() == 3);

	std::vector<size_t> blocks;
	for (const auto &[key, clip] : cut.moment.clips) {
		CAPTURE(key);
		const auto audio = clip.audio();
		REQUIRE_FALSE(audio.empty());
		blocks.push_back(audio.size());
		CHECK(audio.front()->startTime() <= clip.startTime());
		CHECK(audio.back()->endTime() >= std::min(clip.endTime(), timeOf(kFrames) - 1ns));
		REQUIRE(audio.size() > 1);
		CHECK(audio[1]->endTime() >= clip.startTime());
		CHECK(audio.back()->startTime() < clip.endTime());
	}
	// Of ten seconds, of two, and of what comes before the source stopped.
	CHECK(allOf(ring).size() == 26);
	CHECK(blocks == std::vector<size_t>{21, 5, 8});

	// The audio changes nothing else of a cut, and there is none if no ring is given.
	const MomentCut silent = cutMoment(sources, anchor, 10s);
	CHECK(silent.skipped == cut.skipped);
	REQUIRE(silent.moment.clips.size() == 3);
	for (size_t i = 0; i < silent.moment.clips.size(); ++i) {
		const Clip &clip = silent.moment.clips[i].clip;
		const Clip &other = cut.moment.clips[i].clip;
		CHECK(clip.audio().empty());
		CHECK(clip.byteSize() == other.byteSize());
		CHECK(clip.frameTimes() == other.frameTimes());
		CHECK(clip.gops().size() == other.gops().size());
		CHECK(clip.gops().front() == other.gops().front());
	}
}

TEST_CASE("the copies of a clip share its audio, and an empty one takes none", "[audio]")
{
	AudioRing ring;
	record(ring, 0, 60);
	const Camera camera(60);
	Clip clip = camera.buffer.clip(kStart, camera.encoder.timeOf(59));
	clip.setAudio(allOf(ring));
	REQUIRE(clip.audio().size() == 3);
	// The last one is that of the clip alone.
	CHECK(clip.audio().back().use_count() == 1);
	{
		const Clip copy = clip;
		CHECK(copy.audio().back() == clip.audio().back());
		CHECK(clip.audio().back().use_count() == 2);
	}
	CHECK(clip.audio().back().use_count() == 1);
	clip.setAudio({});
	CHECK(clip.audio().empty());

	Clip empty;
	empty.setAudio(allOf(ring));
	CHECK(empty.audio().empty());
	CHECK(empty.empty());
}

TEST_CASE("a source without audio says there is none", "[audio]")
{
	const Camera camera(60);
	Clip clip = camera.buffer.clip(kStart, camera.encoder.timeOf(59));
	ClipGops silent(clip);
	StoredGops stored = storedWith({});
	AudioRing ring;
	record(ring, 0, 60);
	clip.setAudio(allOf(ring));
	// It knows nothing of audio.
	CopiedGops copied(clip);
	for (GopSource *source : {static_cast<GopSource *>(&silent), static_cast<GopSource *>(&stored),
				  static_cast<GopSource *>(&copied)}) {
		const AudioRead read = source->readAudio(kStart, kStart + 1s);
		CHECK(read.slice.empty());
		CHECK_FALSE(read.unavailable);
	}
}

TEST_CASE("a replay has the audio still in memory as its blocks go one by one", "[audio]")
{
	AudioRing ring;
	record(ring, 0, 100);
	record(ring, 100, 30);
	record(ring, 135, 90);
	Blocks blocks = allOf(ring);
	ring.clear();
	REQUIRE(blocks.size() == 11);
	// As one captured just now plays, before its files are set.
	StoredGops stored(std::make_shared<const ReplayFiles>(), {}, {}, 0, {blocks.begin(), blocks.end()});

	// From the oldest on, as the ring lets go of them, from the newest, and leaving holes.
	const size_t step = GENERATE(size_t{1}, size_t{10}, size_t{4});
	size_t next = step == 10 ? 10 : 0;
	CAPTURE(step);

	for (size_t gone = 0; gone <= blocks.size(); ++gone) {
		CAPTURE(gone);
		std::vector<HeldSamples> expected;
		for (size_t b = 0; b < blocks.size(); ++b) {
			for (size_t i = 0; blocks[b] && i < blocks[b]->packets().size(); ++i) {
				const bool decodable = i > 0 || blocks[b]->firstIndex() == 0 || blocks[b - 1];
				if (decodable && !blocks[b]->packets()[i].preroll) {
					expected.push_back(*FakeAudioEncoder::heldSamples(blocks[b]->packetData(i)));
				}
			}
		}
		{
			const AudioRead all = stored.readAudio(kStart, timeOf(225));
			CHECK_FALSE(all.unavailable);
			CHECK(heardIn(all.slice) == expected);
		}
		// Every packet is heard in one of the spans that start with it.
		std::vector<HeldSamples> parts;
		for (int64_t packet = 0; packet < 225; ++packet) {
			const AudioRead part = stored.readAudio(timeOf(packet) + 1us, timeOf(packet) + 2us);
			CHECK_FALSE(part.unavailable);
			const std::vector<HeldSamples> heard = heardIn(part.slice);
			parts.insert(parts.end(), heard.begin(), heard.end());
		}
		CHECK(parts == expected);

		for (const auto &block : blocks) {
			CHECK(block.use_count() == (block ? 1 : 0));
		}
		if (gone < blocks.size()) {
			REQUIRE(blocks[next]);
			blocks[next].reset();
			next = (next + step) % blocks.size();
		} else {
			CHECK(expected.empty());
		}
	}
}

TEST_CASE("audio that could not be read for lack of memory is read later", "[audio]")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	AudioRing ring;
	record(ring, 0, 100);
	const Camera camera(100);
	Clip clip = camera.buffer.clip(kStart, camera.encoder.timeOf(99));
	clip.setAudio(allOf(ring));
	const AudioSlice expected = sliceAudio(clip.audio(), kStart + 1s, kStart + 2s);
	REQUIRE(expected.blocks.size() == 3);
	ClipGops gops(clip);
	StoredGops stored = storedWith({clip.audio().begin(), clip.audio().end()});

	for (GopSource *source : {static_cast<GopSource *>(&gops), static_cast<GopSource *>(&stored)}) {
		size_t failures = 0;
		for (bool failed = true; failed; failures += failed) {
			CAPTURE(failures);
			AudioRead read;
			{
				const AllocationFailure failure(failures);
				read = source->readAudio(kStart + 1s, kStart + 2s);
				failed = failure.triggered();
			}
			CHECK(read.unavailable == failed);
			CHECK(same(read.slice, failed ? AudioSlice() : expected));
			const AudioRead again = source->readAudio(kStart + 1s, kStart + 2s);
			CHECK_FALSE(again.unavailable);
			CHECK(same(again.slice, expected));
		}
		CHECK(failures > 1);
	}
}

TEST_CASE("cutMoment fails rather than lose the audio when memory runs out", "[audio]")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	AudioRing ring;
	record(ring, 0, 100);
	const Camera camera(100);
	const std::vector<MomentSource> sources = {{"a", camera.buffer}, {"b", camera.buffer}};

	size_t failures = 0;
	for (bool failed = true; failed; failures += failed) {
		CAPTURE(failures);
		MomentCut cut;
		bool triggered = false;
		{
			const AllocationFailure failure(failures);
			try {
				cut = cutMoment(sources, camera.encoder.timeOf(99), 10s, &ring);
				failed = false;
			} catch (const std::bad_alloc &) {
			}
			triggered = failure.triggered();
		}
		CHECK(triggered == failed);
		if (!failed) {
			REQUIRE(cut.moment.clips.size() == 2);
			CHECK(cut.moment.clips[0].clip.audio().size() == 5);
			CHECK(cut.moment.clips[1].clip.audio().size() == 5);
		}
	}
	CHECK(failures > 0);
}
