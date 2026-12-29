// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioBlock.hpp"
#include "core/AudioFiller.hpp"
#include "core/AudioRing.hpp"
#include "core/AudioSlice.hpp"
#include "core/AudioTimeline.hpp"
#include "core/AudioWindow.hpp"
#include "core/BufferSettings.hpp"
#include "core/Clip.hpp"
#include "core/FileIo.hpp"
#include "core/GopReader.hpp"
#include "core/GopSource.hpp"
#include "core/ReplayFormat.hpp"
#include "core/ReplayWriter.hpp"

#include "AllocationCounter.hpp"
#include "AudioRecording.hpp"
#include "FakeClipAudio.hpp"
#include "StoredReplays.hpp"
#include "SyntheticEncoder.hpp"
#include "TempDirectory.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

using tapeloop::AudioBlock;
using tapeloop::AudioBlockBuilder;
using tapeloop::AudioCodec;
using tapeloop::AudioEncodeStatus;
using tapeloop::AudioFill;
using tapeloop::AudioFiller;
using tapeloop::AudioFormat;
using tapeloop::AudioRead;
using tapeloop::AudioRing;
using tapeloop::AudioRun;
using tapeloop::AudioSlice;
using tapeloop::AudioTick;
using tapeloop::AudioWindow;
using tapeloop::Clip;
using tapeloop::ClipGops;
using tapeloop::EncodedAudioPacket;
using tapeloop::File;
using tapeloop::GopFailure;
using tapeloop::joinSlices;
using tapeloop::liveAudioOf;
using tapeloop::Nanoseconds;
using tapeloop::ReplayFiles;
using tapeloop::ReplayIndex;
using tapeloop::ReplayWriter;
using tapeloop::sliceAudio;
using tapeloop::StoredGop;
using tapeloop::StoredGops;
using tapeloop::StoredSource;
using tapeloop::WrittenReplay;
using tapeloop::test::AllocationFailure;
using tapeloop::test::captureOf;
using tapeloop::test::encodeSilence;
using tapeloop::test::FakeAudioDecoder;
using tapeloop::test::FakeAudioEncoder;
using tapeloop::test::FakeClipAudio;
using tapeloop::test::FakeClock;
using tapeloop::test::Gops;
using tapeloop::test::kStereo;
using tapeloop::test::LiveBytes;
using tapeloop::test::makeGops;
using tapeloop::test::RingSink;
using tapeloop::test::sameAudio;
using tapeloop::test::slice;
using tapeloop::test::SyntheticEncoder;
using tapeloop::test::TempDirectory;

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

using Blocks = std::vector<std::shared_ptr<const AudioBlock>>;

constexpr AudioFormat kMono{48000, 1, 1};
// Where the video of these tests starts. Its GOPs last 83 ms, about four packets of audio.
constexpr int64_t kFirstFrame = 600;
constexpr Nanoseconds kVideoStart = 10s;
constexpr Nanoseconds kAlways = Nanoseconds::max();

// A run of the fake encoder that starts this long after the video, whole.
void record(AudioRing &ring, Nanoseconds after, Nanoseconds length, const AudioFormat &format = kStereo)
{
	FakeAudioEncoder encoder;
	encoder.packetSize = 40;
	REQUIRE(encoder.start(format, kVideoStart + after) == AudioEncodeStatus::Ok);
	ring.startRun(encoder.run());
	RingSink sink(ring);
	const auto frames = static_cast<uint32_t>(length.count() * 48 / 1'000'000);
	REQUIRE(encodeSilence(encoder, frames, sink) == AudioEncodeStatus::Ok);
	REQUIRE(encoder.finish(sink) == AudioEncodeStatus::Ok);
	REQUIRE(sink.refused == 0);
}

struct PacketAt {
	Nanoseconds after{0};
	uint32_t samples = 0;
	bool preroll = false;
	uint8_t data = 0;
};

// A run that starts this long after the video, with packets no encoder would give out.
void record(AudioRing &ring, Nanoseconds after, const std::vector<PacketAt> &packets)
{
	ring.startRun(std::make_shared<const AudioRun>(
		AudioRun{AudioCodec::AacLc, kStereo, FakeAudioEncoder::configFor(kStereo), kVideoStart + after}));
	for (const PacketAt &packet : packets) {
		const std::vector<uint8_t> data(8, packet.data);
		REQUIRE(ring.push({data, kVideoStart + packet.after, packet.samples, packet.preroll}));
	}
}

Gops makeShortGops(size_t count)
{
	SyntheticEncoder encoder({.gopLength = 1, .keyframeSize = 300, .firstFrame = kFirstFrame});
	tapeloop::GopBuilder builder(encoder.frameDuration());
	builder.setCodecConfig(tapeloop::VideoCodec::H264, tapeloop::test::h264Config());
	Gops gops;
	for (size_t i = 0; i < count; ++i) {
		builder.append(encoder.next());
		gops.push_back(builder.seal());
	}
	return gops;
}

// The frames of the GOPs in this range with the audio the ring has for them.
Clip clipOf(const Gops &gops, const AudioRing &ring, Nanoseconds from = Nanoseconds::min(), Nanoseconds to = kAlways)
{
	Clip clip(gops, from, to);
	clip.setAudio(ring.clip(clip.startTime(), clip.endTime()));
	return clip;
}

Clip clipOf(const Gops &gops, size_t from, size_t to, const AudioRing &ring)
{
	return clipOf(slice(gops, from, to), ring);
}

// A replay as it was cut and where its files are, with blocks of its own, which the replay
// has for as long as this does.
struct Captured {
	Clip clip;
	StoredSource source;
	std::shared_ptr<ReplayFiles> files = std::make_shared<ReplayFiles>();
	Blocks held;
	std::vector<tapeloop::LiveAudioBlock> live;

	StoredGops play(size_t cacheBytes = tapeloop::kDefaultGopCacheBytes) const
	{
		return StoredGops(files, source, {}, cacheBytes, live);
	}
	void holdAll()
	{
		held.clear();
		for (const auto &block : clip.audio()) {
			held.push_back(AudioBlockBuilder::trim(*block, block->packets().size()));
		}
		live = liveAudioOf(held);
	}
};

Captured capture(const Clip &clip)
{
	Captured captured;
	captured.clip = clip;
	captured.source = tapeloop::indexOf(captureOf({}, {{"a", "Camera a", clip}})).sources.front();
	captured.holdAll();
	return captured;
}

// Writes the clip as the next capture of the writer, and sets its files.
Captured store(ReplayWriter &writer, const fs::path &folder, const Clip &clip)
{
	Captured captured = capture(clip);
	const WrittenReplay written = writer.write(captureOf(folder, {{"a", "Camera a", clip}}));
	captured.files->set(written.manifest, std::make_shared<const ReplayIndex>(written.index));
	return captured;
}

const StoredSource &storedSource(const Captured &captured)
{
	return captured.files->get()->index->sources.front();
}

fs::path segmentOf(const Captured &captured, size_t gop = 0)
{
	const StoredSource &source = storedSource(captured);
	return tapeloop::segmentPath(captured.files->get()->manifest, source, source.gops.at(gop).segment);
}

// The moments of the clip at which what is heard changes, and those right beside them.
std::vector<Nanoseconds> momentsOf(const Clip &clip)
{
	std::vector<Nanoseconds> moments;
	const auto add = [&](Nanoseconds moment) {
		for (const Nanoseconds time : {moment - 1ns, moment, moment + 1ns}) {
			if (time >= clip.startTime() && time <= clip.endTime()) {
				moments.push_back(time);
			}
		}
	};
	add(clip.endTime());
	for (const auto &gop : clip.gops()) {
		add(gop->startTime());
	}
	for (const auto &block : clip.audio()) {
		for (const tapeloop::AudioPacketRecord &packet : block->packets()) {
			add(packet.time);
			add(endTimeOf(packet, block->run().format));
		}
	}
	std::sort(moments.begin(), moments.end());
	moments.erase(std::unique(moments.begin(), moments.end()), moments.end());
	return moments;
}

// What is read of every span of the replay between two of its moments, or of one in `every`,
// is what its clip gives from memory.
void checkSpans(StoredGops &stored, const Clip &clip, size_t every = 1)
{
	ClipGops inMemory(clip);
	const std::vector<Nanoseconds> moments = momentsOf(clip);
	REQUIRE(moments.size() > 10);
	size_t heard = 0;
	for (size_t from = 0; from < moments.size(); ++from) {
		for (size_t to = from + 1 + from % every; to < moments.size(); to += every) {
			const AudioRead expected = inMemory.readAudio(moments[from], moments[to]);
			const AudioRead read = stored.readAudio(moments[from], moments[to]);
			if (read.unavailable || read.damaged || !sameAudio(read.slice, expected.slice)) {
				CAPTURE(moments[from] - kVideoStart, moments[to] - kVideoStart, read.reason,
					read.slice.packets.size(), expected.slice.packets.size());
				FAIL("the audio of a span is not that of the clip");
			}
			heard += expected.slice.packets.size();
		}
	}
	CHECK(heard > 0);
}

// The same with every mix of blocks in memory and gone, or many of them.
void checkMixes(Captured &captured)
{
	const size_t blocks = captured.clip.audio().size();
	REQUIRE(blocks > 1);
	const size_t mixes = size_t{1} << std::min<size_t>(blocks, 5);
	for (size_t mix = 0; mix < mixes; ++mix) {
		CAPTURE(mix, blocks);
		captured.holdAll();
		for (size_t block = 0; block < blocks; ++block) {
			if ((mix >> (block % 5) & 1) == 0) {
				captured.held[block].reset();
			}
		}
		StoredGops stored = captured.play();
		// Read from disk, whole, and a sample of each other mix.
		checkSpans(stored, captured.clip, mix == 0 ? 1 : 23);
		CHECK((stored.stats().audioRead == 0) == (mix + 1 == mixes));
		CHECK(stored.stats().audioRead <= captured.clip.gops().size());
	}
}

std::vector<Nanoseconds> heardTimes(const AudioSlice &slice)
{
	std::vector<Nanoseconds> times;
	for (const EncodedAudioPacket &packet : slice.packets) {
		if (!packet.preroll) {
			times.push_back(packet.time);
		}
	}
	return times;
}

} // namespace

TEST_CASE("a replay has the audio of its clip whatever the buffer still holds of it", "[audio]")
{
	TempDirectory dir;
	ReplayWriter writer;
	AudioRing ring;

	SECTION("one run all along")
	{
		record(ring, -300ms, 2s);
		Captured captured = store(writer, dir.path(), clipOf(makeGops(9, kFirstFrame), ring));
		checkMixes(captured);
	}
	SECTION("runs that start and end in it, with gaps and without")
	{
		record(ring, -100ms, 240ms);
		record(ring, 170ms, 90ms);
		// Right after the one before, whose sound its priming overlaps.
		record(ring, 260ms, 200ms);
		// Shorter than a packet, and one that starts where a GOP does.
		record(ring, 500ms, 9ms);
		record(ring, 583'333'333ns, 300ms);
		Captured captured = store(writer, dir.path(), clipOf(makeGops(12, kFirstFrame), ring));
		REQUIRE(captured.clip.audio().size() == 5);
		checkMixes(captured);
	}
	SECTION("gaps in the video, with sound and without")
	{
		record(ring, 30ms, 700ms);
		record(ring, 1500ms, 500ms);
		Gops gops = makeGops(3, kFirstFrame);
		for (const int64_t frame : {35, 80, 100}) {
			const Gops after = makeGops(2, kFirstFrame + frame);
			gops.insert(gops.end(), after.begin(), after.end());
		}
		Captured captured = store(writer, dir.path(), clipOf(gops, ring));
		checkMixes(captured);
	}
	SECTION("a clip that starts and ends inside a GOP")
	{
		record(ring, -300ms, 2s);
		const Gops gops = makeGops(9, kFirstFrame);
		Captured captured = store(writer, dir.path(),
					  clipOf(gops, ring, gops[1]->packets()[3].time, gops[7]->packets()[1].time));
		REQUIRE(captured.clip.gops().size() == 7);
		checkMixes(captured);
	}
	SECTION("a GOP stored with the audio of a clip that went on after this one")
	{
		record(ring, -300ms, 2s);
		const Gops gops = makeGops(9, kFirstFrame);
		const Captured first = store(writer, dir.path(), clipOf(gops, 0, 9, ring));
		Captured captured =
			store(writer, dir.path(), clipOf(gops, ring, gops[2]->startTime(), gops[7]->packets()[1].time));
		REQUIRE(storedSource(captured).gops.back().offset == storedSource(first).gops[7].offset);
		CHECK(tapeloop::test::segmentsOf(dir.path()).size() == 1);
		checkMixes(captured);
	}
	SECTION("a GOP stored twice, the first time without the end of its audio")
	{
		const Gops gops = makeGops(8, kFirstFrame);
		record(ring, -300ms, 300ms + 5 * 83ms - 30ms);
		const Captured first = store(writer, dir.path(), clipOf(gops, 0, 5, ring));
		ring.clear();
		record(ring, -300ms, 2s);
		Captured captured = store(writer, dir.path(), clipOf(gops, 0, 8, ring));
		REQUIRE(storedSource(captured).gops[4].offset != storedSource(first).gops[4].offset);
		checkMixes(captured);
	}
	SECTION("GOPs shorter than a packet")
	{
		record(ring, -300ms, 500ms);
		record(ring, 230ms, 300ms);
		Captured captured = store(writer, dir.path(), clipOf(makeShortGops(24), ring));
		checkMixes(captured);
	}
}

TEST_CASE("a replay found on disk has the audio of its clip and none outside it", "[audio]")
{
	TempDirectory dir;
	ReplayWriter writer;
	AudioRing ring;
	record(ring, -300ms, 3s);
	const Gops gops = makeGops(12, kFirstFrame);
	const Captured captured =
		store(writer, dir.path(), clipOf(gops, ring, kVideoStart, gops[10]->packets()[2].time));
	StoredGops stored(captured.files->get()->manifest, storedSource(captured), {});
	checkSpans(stored, captured.clip);

	const Nanoseconds start = captured.clip.startTime();
	const Nanoseconds end = captured.clip.endTime();
	REQUIRE(end == gops[10]->packets()[3].time);
	const AudioSlice all = sliceAudio(captured.clip.audio(), start, end);
	CHECK(sameAudio(stored.readAudio(Nanoseconds::min(), kAlways).slice, all));
	Captured live = capture(captured.clip);
	StoredGops held = live.play();
	CHECK(sameAudio(held.readAudio(Nanoseconds::min(), kAlways).slice, all));
	for (StoredGops *source : {&stored, &held}) {
		CHECK(source->readAudio(start - 1s, start).slice.empty());
		CHECK(source->readAudio(end, end + 1s).slice.empty());
		CHECK(source->readAudio(end, start).slice.empty());
	}
}

TEST_CASE("a replay whose sound changes format has that of the last one heard in a span", "[audio]")
{
	TempDirectory dir;
	ReplayWriter writer;
	AudioRing ring;
	const Gops gops = makeGops(8, kFirstFrame);
	record(ring, -300ms, 640ms);
	const Nanoseconds change = kVideoStart + 350ms;
	record(ring, 350ms, 1s, kMono);
	const Captured captured = store(writer, dir.path(), clipOf(gops, ring));
	StoredGops stored(captured.files->get()->manifest, storedSource(captured), {});
	// The one in which it changes is stored with the sound after that alone.
	REQUIRE(gops[4]->startTime() < change);
	REQUIRE(change < gops[5]->startTime());
	ClipGops inMemory(captured.clip);
	for (const Nanoseconds from : momentsOf(captured.clip)) {
		for (const Nanoseconds to : {gops[1]->startTime(), gops[4]->startTime(), change + 1ns,
					     gops[5]->startTime(), kVideoStart + 600ms}) {
			CAPTURE(from - kVideoStart, to - kVideoStart);
			REQUIRE(sameAudio(stored.readAudio(from, to).slice, inMemory.readAudio(from, to).slice));
		}
	}
	const AudioSlice before = stored.readAudio(kVideoStart, change).slice;
	REQUIRE(before.run());
	CHECK(before.run()->format == kStereo);
	CHECK(before.endTime >= gops[4]->startTime());
}

TEST_CASE("the audio recorded last wins where two captures do not agree", "[audio]")
{
	TempDirectory dir;
	ReplayWriter writer;
	AudioRing ring;
	const Gops gops = makeGops(6, kFirstFrame);
	record(ring, 0ms, 260ms);
	// Up to the last packet heard in the third GOP, which goes on after it.
	const AudioSlice was = sliceAudio(ring.clip(Nanoseconds::min(), kAlways), *gops[2]);
	const Nanoseconds last = was.packets.back().time;
	REQUIRE(was.endTime > gops[3]->startTime());
	store(writer, dir.path(), clipOf(gops, 0, 3, ring));
	// This run takes the place of that packet, and what it has for the GOP ends before.
	record(ring, last - 5ms - kVideoStart, 500ms);
	const Captured captured = store(writer, dir.path(), clipOf(gops, 0, 6, ring));
	StoredGops stored(captured.files->get()->manifest, storedSource(captured), {});
	const AudioSlice after = sliceAudio(captured.clip.audio(), gops[3]->startTime(), captured.clip.endTime());

	const AudioSlice all = stored.readAudio(kVideoStart, captured.clip.endTime()).slice;
	REQUIRE(all.packets.size() > after.packets.size());
	const std::vector<Nanoseconds> times = heardTimes(all);
	CHECK(std::adjacent_find(times.begin(), times.end(), std::greater_equal<>()) == times.end());
	const std::vector<Nanoseconds> latest = heardTimes(after);
	CHECK(std::equal(latest.rbegin(), latest.rend(), times.rbegin()));
	CHECK(std::find(times.begin(), times.end(), last) == times.end());
	CHECK(all.endTime == after.endTime);
}

TEST_CASE("the slices of the parts of a span join into its own", "[audio]")
{
	AudioRing ring;
	record(ring, 0ms, 100ms);
	record(ring, 100ms, 70ms);
	// Its priming goes on for longer than what is heard, and the first packet than the last.
	record(ring, 180ms, {{172ms, 4800, true}, {180ms, 480}, {185ms, 120}});
	record(ring, 190ms, 10ms);
	record(ring, 215ms, 90ms, GENERATE(kStereo, kMono));
	const Blocks blocks = ring.clip(Nanoseconds::min(), kAlways);
	std::vector<Nanoseconds> moments;
	for (const auto &block : blocks) {
		for (const tapeloop::AudioPacketRecord &packet : block->packets()) {
			for (const Nanoseconds time : {packet.time, endTimeOf(packet, block->run().format)}) {
				moments.insert(moments.end(), {time - 1ns, time, time + 1ns});
			}
		}
	}
	std::sort(moments.begin(), moments.end());
	moments.erase(std::unique(moments.begin(), moments.end()), moments.end());

	for (size_t from = 0; from < moments.size(); ++from) {
		for (size_t to = from + 1; to < moments.size(); ++to) {
			const AudioSlice whole = sliceAudio(blocks, moments[from], moments[to]);
			// Cut once anywhere, and at every moment there is.
			const size_t middle = from + (to - from) / 2;
			const std::array<AudioSlice, 2> halves = {sliceAudio(blocks, moments[from], moments[middle]),
								  sliceAudio(blocks, moments[middle], moments[to])};
			std::vector<AudioSlice> crumbs;
			for (size_t at = from; at < to; ++at) {
				crumbs.push_back(sliceAudio(blocks, moments[at], moments[at + 1]));
			}
			for (const AudioSlice &joined : {joinSlices(halves), joinSlices(crumbs)}) {
				if (!sameAudio(joined, whole) || joined.blocks != whole.blocks) {
					CAPTURE(moments[from] - kVideoStart, moments[to] - kVideoStart);
					FAIL("the parts do not join into the whole");
				}
			}
		}
	}
	CHECK(joinSlices({}).empty());
	CHECK(joinSlices(std::vector<AudioSlice>(3)).empty());
}

TEST_CASE("a part that does not agree with the one before takes the place of what it differs in", "[audio]")
{
	const auto partOf = [](const std::vector<PacketAt> &packets) {
		AudioRing ring;
		record(ring, packets.front().after, packets);
		// As in a slice that starts inside a run, the first packet only primes the decoder.
		AudioSlice part = sliceAudio(ring.clip(Nanoseconds::min(), kAlways), Nanoseconds::min(), kAlways);
		part.packets.front().preroll = true;
		return part;
	};
	const auto same = [](const EncodedAudioPacket &packet, const PacketAt &expected) {
		return packet.time == kVideoStart + expected.after && packet.samples == expected.samples &&
		       packet.preroll == expected.preroll && packet.data[0] == expected.data;
	};
	const AudioSlice before = partOf({{0ms, 480, false, 1}, {10ms, 480, false, 2}, {20ms, 480, false, 3}});

	// The same packet before, and then another at the time of one there is.
	std::vector<AudioSlice> parts{before,
				      partOf({{0ms, 480, false, 1}, {10ms, 480, false, 7}, {20ms, 480, false, 8}})};
	const AudioSlice other = joinSlices(parts);
	const std::vector<PacketAt> replaced{{0ms, 480, true, 1}, {10ms, 480, false, 7}, {20ms, 480, false, 8}};
	CHECK(std::equal(other.packets.begin(), other.packets.end(), replaced.begin(), replaced.end(), same));
	CHECK(other.byteSize == 3 * 8);

	// A packet of another length is another one too.
	parts[1] = partOf({{10ms, 960, false, 2}, {30ms, 480, false, 4}});
	const AudioSlice longer = joinSlices(parts);
	const std::vector<PacketAt> kept{{0ms, 480, true, 1},
					 {10ms, 480, false, 2},
					 {20ms, 480, false, 3},
					 {10ms, 960, true, 2},
					 {30ms, 480, false, 4}};
	CHECK(std::equal(longer.packets.begin(), longer.packets.end(), kept.begin(), kept.end(), same));
	CHECK(longer.endTime == kVideoStart + 40ms);
	CHECK(longer.blocks.size() == 2);

	// Priming goes with the packets it was for.
	parts[1] = partOf({{0ms, 480, false, 7}, {10ms, 480, false, 8}});
	const AudioSlice all = joinSlices(parts);
	const std::vector<PacketAt> latest{{0ms, 480, true, 7}, {10ms, 480, false, 8}};
	CHECK(std::equal(all.packets.begin(), all.packets.end(), latest.begin(), latest.end(), same));
	CHECK(all.blocks.size() == 1);
}

TEST_CASE("a packet that is heard in one of two parts is heard", "[audio]")
{
	// The parts the writer stores agree on it, but not those of a file made some other way.
	AudioRing ring;
	record(ring, 0ms, {{0ms, 480, false, 1}, {10ms, 480, false, 2}});
	const AudioSlice heard = sliceAudio(ring.clip(Nanoseconds::min(), kAlways), Nanoseconds::min(), kAlways);
	AudioSlice priming = heard;
	priming.packets.front().preroll = true;
	for (const std::array<AudioSlice, 2> &parts : {std::array{heard, priming}, std::array{priming, heard}}) {
		CHECK(sameAudio(joinSlices(parts), heard));
	}
	CHECK(sameAudio(joinSlices(std::array{priming, priming}), priming));
}

TEST_CASE("a live block is needed by the spans whose slices need it", "[audio]")
{
	AudioRing ring;
	record(ring, 0ms, 1200ms);
	record(ring, 1200ms, 5ms);
	record(ring, 1300ms, 600ms);
	// Nothing but priming, which ends long before its run starts.
	record(ring, 2200ms, {{2000ms, 480, true}, {2010ms, 480, true}});
	const Blocks blocks = ring.clip(Nanoseconds::min(), kAlways);
	const std::vector<tapeloop::LiveAudioBlock> live = liveAudioOf(blocks);
	REQUIRE(blocks.size() == 7);
	REQUIRE(live.size() == blocks.size());

	std::vector<Nanoseconds> moments;
	for (size_t b = 0; b < blocks.size(); ++b) {
		CHECK(live[b].block.lock() == blocks[b]);
		const auto packets = blocks[b]->packets();
		for (const Nanoseconds time :
		     {packets.front().time, packets.back().time, blocks[b]->run().start, blocks[b]->endTime(),
		      endTimeOf(packets.front(), blocks[b]->run().format)}) {
			moments.insert(moments.end(), {time - 1ns, time, time + 1ns});
		}
	}
	for (size_t b = 0; b < blocks.size(); ++b) {
		const bool goesOn = b + 1 < blocks.size() && &blocks[b + 1]->run() == &blocks[b]->run();
		const tapeloop::AudioPacketRecord *next = goesOn ? &blocks[b + 1]->packets().front() : nullptr;
		for (const Nanoseconds from : moments) {
			for (const Nanoseconds to : moments) {
				if (live[b].neededBy(from, to) !=
				    sliceNeeds(blocks[b]->packets(), blocks[b]->run(), next, from, to)) {
					CAPTURE(b, from - kVideoStart, to - kVideoStart);
					FAIL("a block is needed by other spans");
				}
			}
		}
	}
}

TEST_CASE("audio that is damaged is silent until the next GOP, and the rest plays", "[audio]")
{
	TempDirectory dir;
	ReplayWriter writer;
	AudioRing ring;
	record(ring, -300ms, 2s);
	const Gops gops = makeGops(8, kFirstFrame);
	const Captured captured = store(writer, dir.path(), clipOf(gops, ring));
	const StoredGop &third = storedSource(captured).gops[2];
	File(segmentOf(captured), File::Mode::ReadWrite)
		.writeAt(tapeloop::audioOffsetOf(third) + third.audioSize - 1, std::vector<uint8_t>{0x5A});
	StoredGops stored(captured.files->get()->manifest, storedSource(captured), {});
	ClipGops inMemory(captured.clip);
	const Nanoseconds from = gops[2]->startTime();
	const Nanoseconds to = gops[3]->startTime();

	const AudioRead all = stored.readAudio(kVideoStart, captured.clip.endTime());
	CHECK_FALSE(all.unavailable);
	CHECK(all.damaged);
	CHECK(std::string(all.reason) == "the audio in a-000001.tpls is damaged");
	std::vector<Nanoseconds> expected;
	for (const EncodedAudioPacket &packet :
	     inMemory.readAudio(kVideoStart, captured.clip.endTime()).slice.packets) {
		const Nanoseconds end = endTimeOf({.time = packet.time, .samples = packet.samples}, kStereo);
		if (!packet.preroll && (packet.time < from || end > to)) {
			expected.push_back(packet.time);
		}
	}
	CHECK(heardTimes(all.slice) == expected);
	// The first one after it needs the one before it.
	const auto after = std::find_if(all.slice.packets.begin(), all.slice.packets.end(),
					[&](const EncodedAudioPacket &packet) { return packet.time > from; });
	REQUIRE(after != all.slice.packets.end());
	CHECK(after->preroll);

	const AudioRead silent = stored.readAudio(from, to);
	CHECK(silent.damaged);
	CHECK(silent.slice.empty());
	const AudioRead before = stored.readAudio(kVideoStart, from);
	CHECK_FALSE(before.damaged);
	CHECK(sameAudio(before.slice, inMemory.readAudio(kVideoStart, from).slice));
	// It is no matter while the buffer has it.
	StoredGops held = captured.play();
	CHECK_FALSE(held.readAudio(kVideoStart, to).damaged);
}

TEST_CASE("a read of audio takes only so much memory, and what is after it plays", "[audio]")
{
	TempDirectory dir;
	ReplayWriter writer;
	const Gops gops = makeGops(10, kFirstFrame);
	// All but the first and the last GOP have 500 runs of a packet, each of which takes 32 KB
	// once it is read and 16 bytes in its file.
	Captured captured;
	{
		AudioRing ring;
		for (size_t gop = 0; gop < gops.size(); ++gop) {
			const int runs = gop == 0 || gop == 9 ? 1 : 500;
			for (int run = 0; run < runs; ++run) {
				const Nanoseconds start = gops[gop]->startTime() + run * 1us;
				ring.startRun(std::make_shared<const AudioRun>(AudioRun{
					AudioCodec::AacLc, kStereo, std::vector<uint8_t>(32'000, 0x11), start}));
				REQUIRE(ring.push({std::vector<uint8_t>{0x5A}, start, 1}));
			}
		}
		captured = store(writer, dir.path(), clipOf(gops, ring));
		captured.clip = {};
		captured.held.clear();
	}
	CHECK(fs::file_size(segmentOf(captured)) < 1'000'000);

	const LiveBytes bytes;
	StoredGops stored(captured.files->get()->manifest, storedSource(captured), {});
	const AudioRead all = stored.readAudio(kVideoStart, kAlways);
	CHECK_FALSE(all.unavailable);
	CHECK(all.damaged);
	CHECK(std::string(all.reason) == "its files hold more audio than a replay can have");
	// Four such GOPs fit, and none is looked at after the one that does not.
	CHECK(all.slice.packets.size() == 1 + 4 * 500);
	CHECK(stored.stats().audioRead == 1 + 5);
	if (tapeloop::test::kAllocationHooks) {
		CHECK(bytes.bytes() <= static_cast<int64_t>(tapeloop::kMaxAudioReadBytes +
							    tapeloop::kDefaultAudioCacheBytes + 1'000'000));
	}

	// A GOP counts whole, since all of it is read, though only its end is asked for.
	const AudioRead part = stored.readAudio(gops[1]->startTime() + 480us, gops[6]->startTime());
	CHECK(part.damaged);
	// A packet lasts 20.8 us, so the 20 before that time are still heard at it.
	CHECK(part.slice.packets.size() == 20 + 20 + 3 * 500);

	const Nanoseconds last = gops[9]->startTime();
	const AudioRead one = stored.readAudio(gops[8]->startTime(), last);
	CHECK_FALSE(one.damaged);
	CHECK(one.slice.packets.size() == 500);
	const AudioRead after = stored.readAudio(last, kAlways);
	CHECK_FALSE(after.damaged);
	CHECK(heardTimes(after.slice) == std::vector<Nanoseconds>{last});
	CHECK(heardTimes(stored.readAudio(kVideoStart, gops[1]->startTime()).slice) ==
	      std::vector<Nanoseconds>{kVideoStart});
}

TEST_CASE("a read of audio counts its packets, which can take far more than their data", "[audio]")
{
	// Each GOP but the last has four seconds of packets of a sample and a byte. They are 3.3 MB
	// in its file and the lists of them more than half of what a read may take.
	Gops gops = makeGops(1, kFirstFrame);
	gops.push_back(makeGops(1, kFirstFrame + 240).front());
	gops.push_back(makeGops(1, kFirstFrame + 480).front());
	AudioRing ring;
	const auto run = std::make_shared<const AudioRun>(
		AudioRun{AudioCodec::AacLc, kStereo, std::vector<uint8_t>{0x11, 0x90}, kVideoStart});
	ring.startRun(run);
	for (int64_t packet = 0; run->timeOf(packet) < gops[2]->startTime(); ++packet) {
		REQUIRE(ring.push({std::vector<uint8_t>{0x5A}, run->timeOf(packet), 1}));
	}
	TempDirectory dir;
	ReplayWriter writer;
	const Captured captured = store(writer, dir.path(), clipOf(gops, ring));
	CHECK(storedSource(captured).gops[0].audioSize < 3'300'000);
	StoredGops stored(captured.files->get()->manifest, storedSource(captured), {});
	const AudioRead all = stored.readAudio(kVideoStart, kAlways);
	CHECK(all.damaged);
	CHECK(all.slice.packets.size() == 4 * 48'000);
	CHECK_FALSE(stored.readAudio(kVideoStart, gops[1]->startTime()).damaged);
	CHECK_FALSE(stored.readAudio(gops[1]->startTime(), kAlways).damaged);
}

TEST_CASE("the audio of the longest buffer is read whole at once", "[audio]")
{
	// In 7.1 at 512 kb/s, which is the most that is recorded, and all of it with the GOP before
	// a gap in the video.
	constexpr AudioFormat kSurround{48000, 8, 8};
	Gops gops = makeGops(1, kFirstFrame);
	gops.push_back(makeGops(1, kFirstFrame + 60 * (tapeloop::kMaxBufferLength / 1s) - 5).front());
	AudioRing ring;
	const auto run = std::make_shared<const AudioRun>(
		AudioRun{AudioCodec::AacLc, kSurround, std::vector<uint8_t>(16, 0x11), kVideoStart});
	ring.startRun(run);
	const std::vector<uint8_t> data(512'000 / 8 * 1024 / 48'000, 0x5A);
	int64_t packets = 0;
	for (; run->timeOf(packets * 1024) < gops[1]->endTime(); ++packets) {
		REQUIRE(ring.push({data, run->timeOf(packets * 1024), 1024}));
	}
	TempDirectory dir;
	ReplayWriter writer;
	const Captured captured = store(writer, dir.path(), clipOf(gops, ring));
	CHECK(captured.clip.endTime() - captured.clip.startTime() == tapeloop::kMaxBufferLength);
	CHECK(storedSource(captured).gops[0].audioSize > 19'000'000);
	StoredGops stored(captured.files->get()->manifest, storedSource(captured), {});
	for (int time = 0; time < 2; ++time) {
		const AudioRead all = stored.readAudio(kVideoStart, kAlways);
		CHECK_FALSE(all.damaged);
		CHECK(all.slice.packets.size() == static_cast<size_t>(packets));
	}
	// Both are still in the cache the second time.
	CHECK(stored.stats().audioRead == 2);
}

TEST_CASE("a read of audio gives up after so many damaged GOPs", "[audio]")
{
	constexpr size_t kMost = tapeloop::kMaxDamagedAudio;
	TempDirectory dir;
	ReplayWriter writer;
	const Gops gops = makeShortGops(kMost + 8);
	AudioRing ring;
	record(ring, 0ms, gops.back()->endTime() - kVideoStart);
	const Captured captured = store(writer, dir.path(), clipOf(gops, ring));
	const Nanoseconds end = captured.clip.endTime();
	const Nanoseconds good = gops[kMost]->startTime();
	StoredSource source = storedSource(captured);
	for (size_t gop = 0; gop < kMost; ++gop) {
		++source.gops[gop].audioHeaderCrc;
	}
	StoredGops stored(captured.files->get()->manifest, source, {});
	// The second time it knows that they are.
	for (int time = 0; time < 2; ++time) {
		CAPTURE(time);
		const AudioRead all = stored.readAudio(kVideoStart, end);
		CHECK(all.damaged);
		CHECK(std::string(all.reason) == "the audio in a-000001.tpls is damaged");
		CHECK(all.slice.empty());
		CHECK(stored.stats().audioRead == 0);
	}
	CHECK_FALSE(stored.readAudio(good, end).damaged);

	// With one less it goes on to the ones after them.
	source.gops[5] = storedSource(captured).gops[5];
	StoredGops fewer(captured.files->get()->manifest, source, {});
	const AudioRead all = fewer.readAudio(kVideoStart, end);
	CHECK(all.damaged);
	CHECK_FALSE(all.slice.empty());
	CHECK(all.slice.packets.back().time >= gops.back()->startTime() - 22ms);
	CHECK(fewer.stats().audioRead == 9);
}

TEST_CASE("audio that cannot be read now is unavailable, whole, and is read later", "[audio]")
{
	TempDirectory dir;
	ReplayWriter writer;
	AudioRing ring;
	record(ring, -300ms, 2s);
	const Gops gops = makeGops(18, kFirstFrame);
	Captured captured = store(writer, dir.path(), clipOf(gops, ring));
	REQUIRE(captured.held.size() > 3);
	captured.held[1].reset();
	const fs::path away = dir.path() / "away";
	const fs::path segment = segmentOf(captured);
	fs::rename(segment, away);

	StoredGops stored = captured.play();
	// Some of it is still in memory, but what is missing may come.
	const AudioRead gone = stored.readAudio(kVideoStart, captured.clip.endTime());
	CHECK(gone.unavailable);
	CHECK_FALSE(gone.damaged);
	CHECK(gone.slice.empty());
	CHECK(std::string(gone.reason).starts_with("a-000001.tpls"));
	const AudioRead live = stored.readAudio(gops[14]->startTime(), gops[16]->startTime());
	CHECK_FALSE(live.unavailable);
	CHECK_FALSE(live.slice.empty());
	fs::rename(away, segment);
	checkSpans(stored, captured.clip, 23);
}

TEST_CASE("the audio of a replay not saved yet waits for its files, and not for ever", "[audio]")
{
	TempDirectory dir;
	ReplayWriter writer;
	AudioRing ring;
	record(ring, -300ms, 2s);
	const Gops gops = makeGops(18, kFirstFrame);
	Captured captured = capture(clipOf(gops, ring));
	REQUIRE(captured.held.size() > 3);
	captured.held[1].reset();
	StoredGops stored = captured.play();
	const Nanoseconds end = captured.clip.endTime();

	const AudioRead live = stored.readAudio(gops[14]->startTime(), end);
	CHECK_FALSE(live.unavailable);
	CHECK(sameAudio(live.slice, sliceAudio(captured.clip.audio(), gops[14]->startTime(), end)));
	const AudioRead soon = stored.readAudio(kVideoStart, end);
	CHECK(soon.unavailable);
	CHECK(soon.slice.empty());
	CHECK_FALSE(std::string(soon.reason).empty());

	SECTION("they come")
	{
		const WrittenReplay written = writer.write(captureOf(dir.path(), {{"a", "Camera a", captured.clip}}));
		captured.files->set(written.manifest, std::make_shared<const ReplayIndex>(written.index));
		checkSpans(stored, captured.clip, 23);
	}
	SECTION("they never do")
	{
		int misses = 1;
		while (stored.readAudio(kVideoStart, end).unavailable) {
			REQUIRE(++misses < 100);
		}
		// The pictures have misses of their own.
		CHECK(stored.read(0).failure == GopFailure::Unavailable);
		const AudioRead never = stored.readAudio(kVideoStart, end);
		CHECK_FALSE(never.unavailable);
		CHECK(never.damaged);
		CHECK(std::string(never.reason) == "it was never saved");
		// What the buffer still holds plays.
		const std::vector<Nanoseconds> heard = heardTimes(never.slice);
		REQUIRE_FALSE(heard.empty());
		CHECK(heard.back() == heardTimes(live.slice).back());
		CHECK(heard.size() < heardTimes(sliceAudio(captured.clip.audio(), kVideoStart, end)).size());
	}
}

TEST_CASE("a replay captured without audio has none, before its files come and after", "[audio]")
{
	TempDirectory dir;
	ReplayWriter writer;
	const Captured captured = capture(clipOf(makeGops(4, kFirstFrame), AudioRing()));
	REQUIRE(captured.live.empty());
	StoredGops stored = captured.play();
	const auto silent = [&] {
		const AudioRead read = stored.readAudio(kVideoStart, captured.clip.endTime());
		return read.slice.empty() && !read.unavailable && !read.damaged;
	};
	for (int i = 0; i < 100; ++i) {
		REQUIRE(silent());
	}
	const WrittenReplay written = writer.write(captureOf(dir.path(), {{"a", "Camera a", captured.clip}}));
	captured.files->set(written.manifest, std::make_shared<const ReplayIndex>(written.index));
	CHECK(silent());
	CHECK(stored.stats().audioRead == 0);
}

TEST_CASE("a replay knows without a read whether it may have audio", "[audio]")
{
	TempDirectory dir;
	ReplayWriter writer;
	AudioRing ring;
	record(ring, 0ms, 2s);
	const Clip clip = clipOf(makeGops(4, kFirstFrame), ring);
	Captured captured = capture(clip);
	CHECK(captured.play().mayHaveAudio());
	// The buffer let go of it, and its files are on their way.
	captured.held.clear();
	CHECK(captured.play().mayHaveAudio());

	const Captured written = store(writer, dir.path(), clip);
	StoredGops found(written.files->get()->manifest, storedSource(written), {});
	CHECK(found.mayHaveAudio());
	StoredGops released(written.files, written.source, {});
	CHECK(released.mayHaveAudio());
	CHECK(found.stats().audioRead + released.stats().audioRead == 0);

	const Captured silent = capture(clipOf(makeGops(4, kFirstFrame + 1000), AudioRing()));
	StoredGops waiting = silent.play();
	CHECK(waiting.mayHaveAudio());
	const WrittenReplay files = writer.write(captureOf(dir.path(), {{"a", "Camera a", silent.clip}}));
	silent.files->set(files.manifest, std::make_shared<const ReplayIndex>(files.index));
	CHECK_FALSE(waiting.mayHaveAudio());
	CHECK_FALSE(silent.play().mayHaveAudio());
	StoredGops onDisk(files.manifest, storedSource(silent), {});
	CHECK_FALSE(onDisk.mayHaveAudio());

	// What the buffer holds plays, also when the files do not list it.
	captured.holdAll();
	captured.files->set(files.manifest, std::make_shared<const ReplayIndex>());
	CHECK(captured.play().mayHaveAudio());
	CHECK_FALSE(StoredGops(captured.files, captured.source, {}).mayHaveAudio());
}

TEST_CASE("a replay captured without audio has that of the GOPs it shares", "[audio]")
{
	TempDirectory dir;
	ReplayWriter writer;
	AudioRing ring;
	record(ring, 0ms, 2s);
	const Gops gops = makeGops(4, kFirstFrame);
	store(writer, dir.path(), clipOf(gops, ring));

	const Captured later = capture(clipOf(gops, AudioRing()));
	REQUIRE(later.live.empty());
	StoredGops stored = later.play();
	CHECK(stored.mayHaveAudio());
	const WrittenReplay written = writer.write(captureOf(dir.path(), {{"a", "Camera a", later.clip}}));
	later.files->set(written.manifest, std::make_shared<const ReplayIndex>(written.index));
	CHECK(stored.mayHaveAudio());
	CHECK_FALSE(stored.readAudio(kVideoStart, later.clip.endTime()).slice.empty());
}

TEST_CASE("audio on disk that could not be read for lack of memory is read later", "[audio]")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this build");
	}
	TempDirectory dir;
	ReplayWriter writer;
	AudioRing ring;
	record(ring, -300ms, 2s);
	const Gops gops = makeGops(12, kFirstFrame);
	Captured captured = store(writer, dir.path(), clipOf(gops, ring));
	captured.held.front().reset();
	const Nanoseconds from = gops[1]->startTime() + 10ms;
	const Nanoseconds to = gops[10]->startTime() + 10ms;
	const AudioSlice expected = sliceAudio(captured.clip.audio(), from, to);

	size_t unavailable = 0;
	bool triggered = true;
	for (size_t skip = 0; triggered; ++skip) {
		CAPTURE(skip);
		StoredGops stored = captured.play();
		AudioRead read;
		{
			const AllocationFailure failure(skip);
			read = stored.readAudio(from, to);
			triggered = failure.triggered();
		}
		CHECK_FALSE(read.damaged);
		CHECK(sameAudio(read.slice, read.unavailable ? AudioSlice() : expected));
		if (read.unavailable) {
			++unavailable;
			CHECK(std::string(read.reason) == "out of memory");
		}
		CHECK(sameAudio(stored.readAudio(from, to).slice, expected));
		REQUIRE((triggered || !read.unavailable));
	}
	CHECK(unavailable > 10);
}

TEST_CASE("going through the audio of a long replay reads each chunk once and no GOP again", "[audio]")
{
	TempDirectory dir;
	ReplayWriter writer;
	AudioRing ring;
	record(ring, -300ms, 12s);
	const Gops gops = makeGops(120, kFirstFrame);
	const Captured captured = store(writer, dir.path(), clipOf(gops, ring));
	// Room for the pictures of two GOPs.
	StoredGops stored(captured.files->get()->manifest, storedSource(captured), {}, 2 * gops[0]->byteSize());
	size_t heard = 0;
	Nanoseconds previous = kVideoStart - 1s;
	const Nanoseconds end = captured.clip.endTime();
	for (Nanoseconds at = kVideoStart; at < end; at += 50ms) {
		// The player's own reads, up to a second behind the audio.
		const size_t gop = stored.locate(at - 1s).gop;
		REQUIRE(stored.read(gop));
		const AudioRead read = stored.readAudio(at, at + 50ms);
		REQUIRE_FALSE(read.unavailable);
		for (const Nanoseconds time : heardTimes(read.slice)) {
			// Two spans that meet in a packet both have it.
			REQUIRE(time >= previous);
			heard += time > previous;
			previous = time;
		}
	}
	CHECK(heard == heardTimes(sliceAudio(captured.clip.audio(), kVideoStart, end)).size());
	CHECK(stored.stats().audioRead == gops.size());
	CHECK(stored.stats().read <= gops.size());
}

TEST_CASE("a read of audio looks at few places for each of its GOPs, however many they are", "[audio]")
{
	TempDirectory dir;
	ReplayWriter writer;
	AudioRing ring;
	const Gops gops = makeShortGops(1000);
	record(ring, 0ms, gops.back()->endTime() - kVideoStart);
	const Captured captured = store(writer, dir.path(), clipOf(gops, ring));
	const Nanoseconds end = captured.clip.endTime();
	StoredGops stored(captured.files->get()->manifest, storedSource(captured), {});
	// From the disk and then from the cache.
	for (int time = 0; time < 2; ++time) {
		CAPTURE(time);
		const size_t before = tapeloop::audioPlacesLookedAt();
		CHECK(sameAudio(stored.readAudio(kVideoStart, end).slice,
				sliceAudio(captured.clip.audio(), kVideoStart, end)));
		const size_t looked = tapeloop::audioPlacesLookedAt() - before;
		CHECK(looked >= gops.size() - 1);
		// Some ten for each lookup in a sorted set, whose number depends on the library. A look
		// at every GOP or entry instead would be hundreds.
		CHECK(looked <= 100 * gops.size());
	}
	CHECK(stored.stats().audioRead == gops.size());
	CHECK(stored.stats().audioCached == gops.size());
}

TEST_CASE("slicing compares a configuration once for each run, however many packets there are", "[audio]")
{
	const auto run = std::make_shared<const AudioRun>(
		AudioRun{AudioCodec::AacLc, kStereo, std::vector<uint8_t>(1000, 0x11), kVideoStart});
	const auto other = std::make_shared<const AudioRun>(*run);
	AudioBlockBuilder builder;
	Blocks blocks;
	const std::vector<uint8_t> data{0x5A};
	for (const auto &each : {run, other}) {
		builder.setRun(each);
		for (int64_t packet = 0; packet < 20 * 24; ++packet) {
			builder.append({data, run->timeOf((packet + (each == other ? 480 : 0)) * 1024), 1024});
			if (builder.full()) {
				blocks.push_back(builder.snapshot());
				builder.clear();
			}
		}
	}
	const size_t before = tapeloop::audioConfigComparisons();
	const AudioSlice all = sliceAudio(blocks, Nanoseconds::min(), kAlways);
	CHECK(all.packets.size() == 960);
	CHECK(tapeloop::audioConfigComparisons() - before <= 2);
}

namespace {

// Plays the audio of a replay from its start, with a tick every 20 ms, and fills its window as a
// player does.
class Listener {
public:
	Listener(StoredGops &replay, const Clip &clip)
		: filler_(window_, replay, decoder_, 1, {.clock = FakeClock::read})
	{
		FakeClock::now = 0ns;
		tick_.interval = 20ms;
		tick_.withAudio = true;
		tick_.shown = 1;
		tick_.clipStart = clip.startTime();
		tick_.clipEnd = clip.endTime();
		tick_.position = clip.startTime();
	}

	// How long there was audio to play for in the ticks of this long.
	Nanoseconds listen(Nanoseconds length)
	{
		Nanoseconds heard{0};
		for (const Nanoseconds end = FakeClock::now + length; FakeClock::now < end;) {
			heard += AudioWindow::Reading(window_, tick_).pcm() ? tick_.interval : 0ns;
			fill();
			FakeClock::now += tick_.interval;
			tick_.position += tick_.interval;
		}
		return heard;
	}

	int unavailable = 0;
	int damaged = 0;
	bool over = false;

private:
	void fill()
	{
		AudioFill fill;
		while (!over && fill.again == AudioFill::Again::Now) {
			fill = filler_.work();
			unavailable += fill.problem == AudioFill::Problem::Unavailable ? 1 : 0;
			damaged += fill.problem == AudioFill::Problem::Damaged ? 1 : 0;
			over = fill.again == AudioFill::Again::Never;
		}
	}

	AudioWindow window_;
	FakeAudioDecoder decoder_;
	AudioFiller filler_;
	AudioTick tick_;
};

} // namespace

TEST_CASE("a replay that plays before its files come is heard once they do", "[audio]")
{
	TempDirectory dir;
	ReplayWriter writer;
	const Gops gops = makeGops(120, kFirstFrame);
	FakeClipAudio audio(kVideoStart);
	audio.addRun(-4'800, 11 * 48'000);
	Clip clip(gops, Nanoseconds::min(), kAlways);
	clip.setAudio(audio.blocks());
	REQUIRE(clip.endTime() - clip.startTime() == 10s);
	Captured captured = capture(clip);
	// The audio left the memory before the files came.
	captured.held.clear();
	StoredGops stored = captured.play();
	Listener listener(stored, clip);

	SECTION("they come late")
	{
		CHECK(listener.listen(2s) == 0s);
		CHECK(listener.unavailable > 0);
		const WrittenReplay written = writer.write(captureOf(dir.path(), {{"a", "Camera a", clip}}));
		captured.files->set(written.manifest, std::make_shared<const ReplayIndex>(written.index));
		CHECK(listener.listen(7s) >= 6500ms);
		CHECK(listener.damaged == 0);
		CHECK_FALSE(listener.over);
	}
	SECTION("they never do")
	{
		CHECK(listener.listen(9s) == 0s);
		CHECK(listener.unavailable > 0);
		CHECK(listener.damaged > 0);
		CHECK(listener.over);
	}
}
