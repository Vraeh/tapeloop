// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/GopReader.hpp"

#include "core/AudioRing.hpp"
#include "core/AudioRun.hpp"
#include "core/AudioSlice.hpp"
#include "core/Crc32c.hpp"
#include "core/FileIo.hpp"
#include "core/ReplayFormat.hpp"
#include "core/ReplayWriter.hpp"

#include "AllocationCounter.hpp"
#include "AudioRecording.hpp"
#include "StoredReplays.hpp"
#include "TempDirectory.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

using tapeloop::AudioCodec;
using tapeloop::AudioRing;
using tapeloop::AudioRun;
using tapeloop::AudioSlice;
using tapeloop::CaptureSource;
using tapeloop::ChunkPlace;
using tapeloop::File;
using tapeloop::Gop;
using tapeloop::GopFailure;
using tapeloop::GopReader;
using tapeloop::Nanoseconds;
using tapeloop::playbackBytes;
using tapeloop::ReplayWriter;
using tapeloop::sliceAudio;
using tapeloop::StoredAudio;
using tapeloop::StoredGop;
using tapeloop::StoredSource;
using tapeloop::WrittenReplay;
using tapeloop::test::AllocationFailure;
using tapeloop::test::captureOf;
using tapeloop::test::Gops;
using tapeloop::test::kStereo;
using tapeloop::test::LiveBytes;
using tapeloop::test::makeGops;
using tapeloop::test::Recording;
using tapeloop::test::sameAudio;
using tapeloop::test::sourceOf;
using tapeloop::test::TempDirectory;

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

using Blocks = StoredAudio::Blocks;

constexpr int64_t kFirstFrame = 600;
constexpr Nanoseconds kVideoStart = 10s;

// A replay of one source with sound all along it, as it was in memory and as it is stored.
struct Stored {
	Gops gops;
	Blocks blocks;
	WrittenReplay written;

	const StoredSource &source() const { return written.index.sources.front(); }
	const fs::path &manifest() const { return written.manifest; }
	fs::path segment() const { return tapeloop::segmentPath(manifest(), source(), source().gops.front().segment); }
	AudioSlice audioOf(size_t gop) const { return sliceAudio(blocks, *gops.at(gop)); }
};

Stored store(const fs::path &folder, size_t count)
{
	Stored stored;
	stored.gops = makeGops(count, kFirstFrame);
	Recording recording(kVideoStart - 200ms);
	recording.recordUntil(stored.gops.back()->endTime() + 1s);
	stored.blocks = recording.blocks();
	stored.written = ReplayWriter().write(captureOf(folder, {recording.addedTo(sourceOf("a", stored.gops))}));
	return stored;
}

// All the audio read with a GOP.
AudioSlice audioIn(const StoredAudio &read, const Gop &gop)
{
	return read.blocks ? sliceAudio(*read.blocks, gop.startTime(), Nanoseconds::max()) : AudioSlice{};
}

// Appends to its segment a copy of a GOP with this chunk of audio after it, and lists that
// in place of the one the source has.
void replaceAudio(const Stored &stored, StoredSource &source, size_t gop, std::span<const uint8_t> audio,
		  uint32_t headerCrc)
{
	File segment(stored.segment(), File::Mode::ReadWrite);
	std::vector<uint8_t> bytes;
	const ChunkPlace pictures = tapeloop::appendGopChunk(bytes, 0, *stored.gops[gop]);
	bytes.insert(bytes.end(), audio.begin(), audio.end());
	StoredGop &listed = source.gops[gop];
	listed.offset = segment.size();
	listed.size = pictures.size;
	listed.headerCrc = pictures.headerCrc;
	listed.audioSize = static_cast<uint32_t>(audio.size());
	listed.audioHeaderCrc = headerCrc;
	segment.writeAt(listed.offset, bytes);
}

// Runs of packets of a byte, or of as many as given, one run right after another, from the
// start of the GOP on.
Blocks tinyPackets(const Gop &gop, size_t runs, int64_t packetsEach, size_t packetSize = 1)
{
	AudioRing ring;
	Nanoseconds start = gop.startTime();
	for (size_t i = 0; i < runs; ++i) {
		const auto run =
			std::make_shared<const AudioRun>(AudioRun{AudioCodec::AacLc, kStereo, {0x11, 0x90}, start});
		ring.startRun(run);
		int64_t pushed = 0;
		while (pushed < packetsEach &&
		       ring.push({std::vector<uint8_t>(packetSize, 0x5A), run->timeOf(pushed * 1024), 1024})) {
			++pushed;
		}
		REQUIRE(pushed == packetsEach);
		start = run->timeOf(packetsEach * 1024) + 1ms;
	}
	return ring.clip(Nanoseconds::min(), Nanoseconds::max());
}

// What is set aside for the audio of a GOP, without what is for its pictures.
uint64_t setAsideFor(StoredGop gop)
{
	gop.size = 0;
	return playbackBytes({&gop, 1}, {});
}

void replaceAudio(const Stored &stored, StoredSource &source, size_t gop, const Blocks &blocks)
{
	std::vector<uint8_t> chunk;
	const ChunkPlace place =
		tapeloop::appendAudioChunk(chunk, 0, tapeloop::gopKeyOf(*stored.gops[gop]),
					   sliceAudio(blocks, stored.gops[gop]->startTime(), Nanoseconds::max()));
	REQUIRE(place.size > 0);
	replaceAudio(stored, source, gop, std::span<const uint8_t>(chunk).first(place.size), place.headerCrc);
}

} // namespace

TEST_CASE("the audio of a GOP is read from its segment, apart from its pictures", "[audio]")
{
	TempDirectory dir;
	const Stored stored = store(dir.path(), 4);
	{
		// None of the pictures can be read.
		File segment(stored.segment(), File::Mode::ReadWrite);
		for (const StoredGop &gop : stored.source().gops) {
			segment.writeAt(gop.offset + gop.size - 1, std::vector<uint8_t>{0x5A});
		}
	}
	GopReader reader;
	for (size_t i = 0; i < 4; ++i) {
		CAPTURE(i);
		const StoredAudio read = reader.readAudio(stored.manifest(), stored.source(), i);
		CHECK_FALSE(read.failure);
		CHECK(std::string(read.reason).empty());
		REQUIRE(read.blocks);
		CHECK(sameAudio(audioIn(read, *stored.gops[i]), stored.audioOf(i)));
		CHECK_FALSE(reader.read(stored.manifest(), stored.source(), i));
	}
	CHECK(reader.stats().audioRead == 4);
	CHECK(reader.stats().audioFailed == 0);
	CHECK(reader.stats().read == 0);
	CHECK(reader.stats().failed == 4);
}

TEST_CASE("a GOP stored without audio has none, and that is no failure", "[audio]")
{
	TempDirectory dir;
	const WrittenReplay written =
		ReplayWriter().write(captureOf(dir.path(), {sourceOf("a", makeGops(2, kFirstFrame))}));
	// Nothing is looked for in its segment.
	fs::remove_all(dir.path() / "data");
	GopReader reader;
	const StoredAudio read = reader.readAudio(written.manifest, written.index.sources.front(), 1);
	CHECK_FALSE(read.blocks);
	CHECK_FALSE(read.failure);
	CHECK(reader.stats().audioRead == 0);
	CHECK(reader.stats().audioFailed == 0);
}

TEST_CASE("the audio of a GOP that is damaged is told from none, and leaves the rest", "[audio]")
{
	TempDirectory dir;
	const Stored stored = store(dir.path(), 4);
	StoredSource source = stored.source();
	const StoredGop third = source.gops[2];
	const auto lastByte = tapeloop::audioOffsetOf(third) + third.audioSize - 1;
	// Which GOPs still have their pictures, and which their audio, besides the first two.
	bool pictures = true;
	bool lastAudio = true;

	SECTION("a byte of its data changed")
	{
		File(stored.segment(), File::Mode::ReadWrite).writeAt(lastByte, std::vector<uint8_t>{0x5A});
	}
	SECTION("cut short")
	{
		fs::resize_file(stored.segment(), lastByte);
		lastAudio = false;
	}
	SECTION("past the end of its segment")
	{
		fs::resize_file(stored.segment(), tapeloop::audioOffsetOf(third));
		lastAudio = false;
	}
	SECTION("another chunk in its place")
	{
		source.gops[2].audioHeaderCrc = source.gops[3].audioHeaderCrc;
	}
	SECTION("a size its chunk does not give")
	{
		source.gops[2].audioSize -= 1;
	}
	SECTION("the audio of another GOP")
	{
		source.gops[2] = source.gops[3];
		pictures = false;
	}
	SECTION("a GOP that starts at another time")
	{
		source.frameTimes[2 * tapeloop::test::kGopLength] += 1ns;
		pictures = false;
	}
	SECTION("a GOP of another number of packets")
	{
		source.gops[2].packetCount += 1;
		pictures = false;
		lastAudio = false;
	}
	SECTION("a GOP of another run")
	{
		source.runs.push_back(source.runs[0]);
		source.runs[1].key += 1;
		source.gops[2].run = 1;
		pictures = false;
	}

	GopReader reader;
	const StoredAudio read = reader.readAudio(stored.manifest(), source, 2);
	CHECK_FALSE(read.blocks);
	CHECK(read.failure == GopFailure::Damaged);
	CHECK(std::string(read.reason) == "the audio in a-000001.tpls is damaged");
	CHECK(reader.stats().audioFailed == 1);
	CHECK(reader.stats().failed == 0);
	CHECK(static_cast<bool>(reader.read(stored.manifest(), source, 2)) == pictures);
	CHECK(reader.readAudio(stored.manifest(), source, 1).blocks);
	CHECK((reader.readAudio(stored.manifest(), source, 3).blocks != nullptr) == lastAudio);
}

TEST_CASE("the audio of a GOP its index does not list, or without a manifest, is not looked for", "[audio]")
{
	TempDirectory dir;
	const Stored stored = store(dir.path(), 2);
	GopReader reader;
	CHECK(reader.readAudio(stored.manifest(), stored.source(), 2).failure == GopFailure::Damaged);
	StoredSource changed = stored.source();
	changed.gops[1].run = 5;
	CHECK(reader.readAudio(stored.manifest(), changed, 1).failure == GopFailure::Damaged);
	changed = stored.source();
	changed.frameTimes.resize(tapeloop::test::kGopLength);
	CHECK(reader.readAudio(stored.manifest(), changed, 1).failure == GopFailure::Damaged);

	// From here, the path of a segment without the manifest's folder leads to the segment.
	const fs::path before = fs::current_path();
	fs::current_path(dir.path());
	const StoredAudio read = reader.readAudio({}, stored.source(), 1);
	fs::current_path(before);
	CHECK(read.failure == GopFailure::Damaged);
	CHECK(reader.stats().audioFailed == 4);
}

TEST_CASE("a chunk of audio larger than any may be is refused before there is memory for it", "[audio]")
{
	TempDirectory dir;
	const Stored stored = store(dir.path(), 2);
	StoredSource source = stored.source();
	// An intact header, in a segment as large as it says.
	std::vector<uint8_t> chunk(tapeloop::kReplayAlignment);
	File(stored.segment(), File::Mode::ReadOnly).readAt(tapeloop::audioOffsetOf(source.gops[1]), chunk);
	const uint64_t size = tapeloop::kMaxAudioChunkSize + 1;
	const uint64_t payload = size - tapeloop::kChunkHeaderSize;
	for (size_t i = 0; i < 8; ++i) {
		chunk[8 + i] = static_cast<uint8_t>(payload >> (8 * i));
	}
	const uint32_t headerCrc = tapeloop::crc32c(std::span<const uint8_t>(chunk).first(28));
	for (size_t i = 0; i < 4; ++i) {
		chunk[28 + i] = static_cast<uint8_t>(headerCrc >> (8 * i));
	}
	replaceAudio(stored, source, 1, chunk, headerCrc);
	source.gops[1].audioSize = static_cast<uint32_t>(size);
	fs::resize_file(stored.segment(), tapeloop::audioOffsetOf(source.gops[1]) + size);

	GopReader reader;
	CHECK(reader.readAudio(stored.manifest(), source, 1).failure == GopFailure::Damaged);
	CHECK(reader.scratchBytes() == 0);
	CHECK(reader.read(stored.manifest(), source, 1));
	CHECK(reader.readAudio(stored.manifest(), source, 0).blocks);
}

TEST_CASE("audio whose segment was gone for a while is read once it is back", "[audio]")
{
	TempDirectory dir;
	const Stored stored = store(dir.path(), 2);
	const fs::path away = dir.path() / "away";
	GopReader reader;
	fs::rename(stored.segment(), away);
	const StoredAudio gone = reader.readAudio(stored.manifest(), stored.source(), 1);
	CHECK_FALSE(gone.blocks);
	CHECK(gone.failure == GopFailure::Unavailable);
	// Names the file for the log, without the folders above it.
	const std::string reason = gone.reason;
	CHECK(reason.starts_with("a-000001.tpls"));
	CHECK(reason.find(tapeloop::utf8FromPath(dir.path().filename())) == std::string::npos);
	fs::rename(away, stored.segment());
	const StoredAudio back = reader.readAudio(stored.manifest(), stored.source(), 1);
	CHECK_FALSE(back.failure);
	CHECK(sameAudio(audioIn(back, *stored.gops[1]), stored.audioOf(1)));
	CHECK(reader.stats().audioFailed == 1);
}

TEST_CASE("audio is unavailable, not damaged, when memory runs out while it is read", "[audio]")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocation failures cannot be injected in this configuration");
	}
	TempDirectory dir;
	const Stored stored = store(dir.path(), 2);
	size_t unavailable = 0;
	size_t notRemembered = 0;
	// Each allocation of a read in turn, until none is left to fail.
	for (size_t skip = 0;; ++skip) {
		CAPTURE(skip);
		GopReader reader;
		StoredAudio read;
		bool triggered = false;
		{
			const AllocationFailure failure(skip);
			read = reader.readAudio(stored.manifest(), stored.source(), 1);
			triggered = failure.triggered();
		}
		if (!read.blocks) {
			++unavailable;
			CHECK(read.failure == GopFailure::Unavailable);
			CHECK(std::string(read.reason) == "out of memory");
		}
		// All of the cache's record of it is there or nothing is.
		CHECK((read.blocks.use_count() > 1) == (reader.cachedAudioBytes() > 0));
		const StoredAudio again = reader.readAudio(stored.manifest(), stored.source(), 1);
		CHECK(sameAudio(audioIn(again, *stored.gops[1]), stored.audioOf(1)));
		// Audio read with no memory left to cache it plays all the same.
		if (triggered && read.blocks) {
			++notRemembered;
			CHECK(reader.stats().audioRead == 2);
		}
		if (!triggered) {
			REQUIRE(read.blocks);
			break;
		}
	}
	CHECK(unavailable > 0);
	CHECK(notRemembered > 0);
}

TEST_CASE("audio read again comes from the cache, and what was damaged is not read again", "[audio]")
{
	TempDirectory dir;
	const Stored stored = store(dir.path(), 3);
	const StoredGop &last = stored.source().gops[2];
	File(stored.segment(), File::Mode::ReadWrite)
		.writeAt(tapeloop::audioOffsetOf(last) + last.audioSize - 1, std::vector<uint8_t>{0x5A});
	GopReader reader;
	const StoredAudio first = reader.readAudio(stored.manifest(), stored.source(), 1);
	REQUIRE(first.blocks);
	CHECK(reader.readAudio(stored.manifest(), stored.source(), 2).failure == GopFailure::Damaged);
	fs::remove(stored.segment());
	CHECK(reader.readAudio(stored.manifest(), stored.source(), 1).blocks == first.blocks);
	CHECK(reader.stats().audioRead == 1);
	CHECK(reader.stats().audioCached == 1);
	CHECK(reader.readAudio(stored.manifest(), stored.source(), 2).failure == GopFailure::Damaged);
	CHECK(reader.readAudio(stored.manifest(), stored.source(), 0).failure == GopFailure::Unavailable);

	// What the index lists differently in anything is another one.
	using Change = void (*)(StoredSource &);
	for (const Change change : std::initializer_list<Change>{
		     [](StoredSource &source) { source.gops[1].audioHeaderCrc += 1; },
		     [](StoredSource &source) { source.gops[1].audioSize += 1; },
		     [](StoredSource &source) { source.gops[1].offset += tapeloop::kReplayAlignment; },
		     [](StoredSource &source) { source.gops[1].packetCount += 1; },
		     [](StoredSource &source) { source.runs[0].key += 1; },
		     [](StoredSource &source) { source.gops[1].segment += 1; },
		     [](StoredSource &source) {
			     source.frameTimes[tapeloop::test::kGopLength] += 1ns;
		     }}) {
		StoredSource changed = stored.source();
		change(changed);
		CHECK(reader.readAudio(stored.manifest(), changed, 1).failure == GopFailure::Unavailable);
	}
}

TEST_CASE("audio that is damaged in one file is still read from a copy of it", "[audio]")
{
	TempDirectory dir;
	const fs::path copy = dir.path() / "copy";
	const Stored stored = store(dir.path() / "original", 2);
	fs::copy(stored.manifest().parent_path(), copy, fs::copy_options::recursive);
	const StoredGop &last = stored.source().gops[1];
	File(stored.segment(), File::Mode::ReadWrite)
		.writeAt(tapeloop::audioOffsetOf(last) + last.audioSize - 1, std::vector<uint8_t>{0x5A});

	// All but the file is the same in both.
	GopReader reader;
	CHECK(reader.readAudio(stored.manifest(), stored.source(), 1).failure == GopFailure::Damaged);
	const StoredAudio read = reader.readAudio(copy / stored.manifest().filename(), stored.source(), 1);
	CHECK(sameAudio(audioIn(read, *stored.gops[1]), stored.audioOf(1)));
	CHECK(reader.readAudio(stored.manifest(), stored.source(), 1).failure == GopFailure::Damaged);
}

TEST_CASE("the cache for audio keeps the last read within its size, and pushes out no GOP", "[audio]")
{
	TempDirectory dir;
	const Stored stored = store(dir.path(), 5);
	size_t largest = 0;
	for (size_t i = 0; i < 5; ++i) {
		GopReader one;
		REQUIRE(one.readAudio(stored.manifest(), stored.source(), i).blocks);
		largest = std::max(largest, one.cachedAudioBytes());
	}
	// Room for two GOPs of pictures, and for the audio of two.
	const size_t pictures = 2 * stored.gops[0]->byteSize();
	const size_t audio = 2 * largest;
	GopReader reader(pictures, audio);
	REQUIRE(reader.read(stored.manifest(), stored.source(), 0));
	REQUIRE(reader.read(stored.manifest(), stored.source(), 1));
	for (size_t i = 0; i < 3; ++i) {
		REQUIRE(reader.readAudio(stored.manifest(), stored.source(), i).blocks);
		// The first stays the last one asked for.
		REQUIRE(reader.readAudio(stored.manifest(), stored.source(), 0).blocks);
		CHECK(reader.cachedAudioBytes() <= audio);
	}
	CHECK(reader.cachedBytes() == pictures);
	fs::remove(stored.segment());
	CHECK(reader.read(stored.manifest(), stored.source(), 0));
	CHECK(reader.read(stored.manifest(), stored.source(), 1));
	CHECK(reader.readAudio(stored.manifest(), stored.source(), 0).blocks);
	CHECK(reader.readAudio(stored.manifest(), stored.source(), 2).blocks);
	CHECK(reader.readAudio(stored.manifest(), stored.source(), 1).failure == GopFailure::Unavailable);
}

TEST_CASE("a cache for audio too small for one GOP still keeps the last one read", "[audio]")
{
	TempDirectory dir;
	const Stored stored = store(dir.path(), 3);
	StoredSource source = stored.source();
	replaceAudio(stored, source, 1, tinyPackets(*stored.gops[1], 1, 1'000));
	const auto sizeOf = [&](size_t gop) {
		GopReader one;
		REQUIRE(one.readAudio(stored.manifest(), source, gop).blocks);
		return one.cachedAudioBytes();
	};
	const size_t ordinary = sizeOf(0);
	const size_t large = sizeOf(1);
	REQUIRE(large > 2 * ordinary);

	// Room for the first and the last, and not for the one between them.
	GopReader reader(tapeloop::kDefaultGopCacheBytes, large - 1);
	REQUIRE(reader.read(stored.manifest(), source, 0));
	REQUIRE(reader.readAudio(stored.manifest(), source, 0).blocks);
	const StoredAudio last = reader.readAudio(stored.manifest(), source, 1);
	REQUIRE(last.blocks);
	CHECK(reader.cachedAudioBytes() == large);
	CHECK(reader.cachedBytes() == stored.gops[0]->byteSize());
	CHECK(reader.readAudio(stored.manifest(), source, 1).blocks == last.blocks);
	CHECK(reader.stats().audioRead == 2);
	// Its memory goes with it.
	REQUIRE(reader.readAudio(stored.manifest(), source, 0).blocks);
	CHECK(reader.stats().audioRead == 3);
	CHECK(reader.cachedAudioBytes() == ordinary);
	REQUIRE(reader.readAudio(stored.manifest(), source, 2).blocks);
	CHECK(reader.cachedAudioBytes() == ordinary + sizeOf(2));

	// So does one with no room at all, as an export has.
	GopReader none(0, 0);
	REQUIRE(none.readAudio(stored.manifest(), source, 0).blocks);
	REQUIRE(none.readAudio(stored.manifest(), source, 1).blocks);
	CHECK(none.cachedAudioBytes() == large);
	REQUIRE(none.readAudio(stored.manifest(), source, 1).blocks);
	CHECK(none.stats().audioRead == 2);
}

TEST_CASE("a GOP with a lot of audio is read once to play all of it", "[audio]")
{
	TempDirectory dir;
	const Stored stored = store(dir.path(), 2);
	StoredSource source = stored.source();
	Blocks blocks;
	SECTION("more than the cache holds")
	{
		// As many packets as a read can have with this much data, which is when the audio takes
		// the most besides its chunk.
		blocks = tinyPackets(*stored.gops[0], 1, 189'000, 117);
		replaceAudio(stored, source, 0, blocks);
		GopReader reader;
		REQUIRE(reader.readAudio(stored.manifest(), source, 0).blocks);
		CHECK(reader.cachedAudioBytes() > tapeloop::kDefaultAudioCacheBytes);
		CHECK(reader.cachedAudioBytes() + reader.scratchBytes() <= setAsideFor(source.gops[0]));
	}
	SECTION("a run for each packet, all of which take far more than their chunk")
	{
		blocks = tinyPackets(*stored.gops[0], 2'000, 1);
		replaceAudio(stored, source, 0, blocks);
	}

	tapeloop::StoredGops played(stored.manifest(), source, {});
	const Nanoseconds start = stored.gops[0]->startTime();
	const Nanoseconds length = stored.gops[1]->startTime() - start;
	for (int piece = 0; piece < 4; ++piece) {
		const Nanoseconds from = start + piece * length / 4;
		const Nanoseconds to = start + (piece + 1) * length / 4;
		const tapeloop::AudioRead read = played.readAudio(from, to);
		CHECK_FALSE(read.damaged);
		CHECK(sameAudio(read.slice, sliceAudio(blocks, from, to)));
	}
	CHECK(played.stats().audioRead == 1);
	CHECK(played.stats().audioCached == 3);
}

TEST_CASE("the cache for audio counts what it really takes in memory", "[audio]")
{
	TempDirectory dir;
	const Stored stored = store(dir.path(), 2);
	StoredSource source = stored.source();
	// The manifest tells the size of the chunk, and not how many runs it has.
	bool foretold = true;
	SECTION("audio as it is recorded") {}
	SECTION("packets of a byte")
	{
		replaceAudio(stored, source, 1, tinyPackets(*stored.gops[1], 1, 20'000));
	}
	SECTION("a run for every few packets")
	{
		replaceAudio(stored, source, 1, tinyPackets(*stored.gops[1], 8, 2));
	}
	SECTION("a run for each packet, all of which take far more than their chunk")
	{
		replaceAudio(stored, source, 1, tinyPackets(*stored.gops[1], 2'000, 1));
		foretold = false;
	}

	int64_t live = 0;
	size_t counted = 0;
	{
		const LiveBytes bytes;
		GopReader reader;
		REQUIRE(reader.readAudio(stored.manifest(), source, 1).blocks);
		REQUIRE(reader.readAudio(stored.manifest(), source, 1).blocks);
		CHECK(reader.stats().audioCached == 1);
		live = bytes.bytes() - static_cast<int64_t>(reader.scratchBytes());
		counted = reader.cachedAudioBytes();
		CHECK((counted + reader.scratchBytes() <= setAsideFor(source.gops[1])) == foretold);
	}
	CAPTURE(live, counted);
	if (tapeloop::test::kAllocationHooks) {
		// With room for the runtime's own rounding.
		CHECK(live <= static_cast<int64_t>(counted + counted / 4 + 1024));
	}
}

TEST_CASE("the cache for audio takes off what it lets go of", "[audio]")
{
	TempDirectory dir;
	const Stored stored = store(dir.path(), 3);
	StoredSource source = stored.source();
	replaceAudio(stored, source, 2, tinyPackets(*stored.gops[2], 1, 20'000));
	const auto sizeOf = [&](size_t gop) {
		GopReader one;
		REQUIRE(one.readAudio(stored.manifest(), source, gop).blocks);
		return one.cachedAudioBytes();
	};
	const size_t first = sizeOf(0);
	const size_t second = sizeOf(1);
	const size_t large = sizeOf(2);
	REQUIRE(large > 3 * (first + second));
	GopReader reader(tapeloop::kDefaultGopCacheBytes, large + first);
	for (const size_t gop : {size_t{2}, size_t{0}, size_t{1}}) {
		REQUIRE(reader.readAudio(stored.manifest(), source, gop).blocks);
	}
	CHECK(reader.cachedAudioBytes() == first + second);
	REQUIRE(reader.readAudio(stored.manifest(), source, 0).blocks);
	CHECK(reader.stats().audioCached == 1);
}

TEST_CASE("audio that is too much for any read is decoded once, and what is after it plays", "[audio]")
{
	TempDirectory dir;
	const Stored stored = store(dir.path(), 3);
	StoredSource source = stored.source();
	replaceAudio(stored, source, 1, tinyPackets(*stored.gops[1], 1, 300'000));
	CHECK(source.gops[1].audioSize < 6'000'000);

	tapeloop::StoredGops played(stored.manifest(), source, {});
	const tapeloop::AudioRead all = played.readAudio(Nanoseconds::min(), Nanoseconds::max());
	CHECK(all.damaged);
	REQUIRE_FALSE(all.slice.empty());
	CHECK(all.slice.packets.front().time <= stored.gops[0]->startTime());
	CHECK(all.slice.packets.back().time > stored.gops[2]->startTime());

	// Too much for this cache too, but not that it is.
	GopReader reader(tapeloop::kDefaultGopCacheBytes, 100'000);
	CHECK(reader.readAudio(stored.manifest(), source, 1).failure == GopFailure::Damaged);
	fs::rename(stored.segment(), dir.path() / "away");
	CHECK(reader.readAudio(stored.manifest(), source, 1).failure == GopFailure::Damaged);
	CHECK(reader.readAudio(stored.manifest(), source, 0).failure == GopFailure::Unavailable);
}

TEST_CASE("the cache for audio counts what it takes to know that a chunk is damaged", "[audio]")
{
	if (!tapeloop::test::kAllocationHooks) {
		SKIP("allocations are not counted in this configuration");
	}
	TempDirectory dir;
	// Each one has the path of its segment, which can be long.
	const Stored stored = store(dir.path() / std::string(100, 'a'), 2);
	StoredSource source = stored.source();
	const LiveBytes bytes;
	GopReader reader;
	for (int chunk = 0; chunk < 1000; ++chunk) {
		// Another chunk each time, and none of them is there.
		++source.gops[1].audioHeaderCrc;
		REQUIRE(reader.readAudio(stored.manifest(), source, 1).failure == GopFailure::Damaged);
	}
	const size_t counted = reader.cachedAudioBytes();
	const int64_t live = bytes.bytes() - static_cast<int64_t>(reader.scratchBytes());
	CAPTURE(live, counted);
	CHECK(live > 0);
	CHECK(live <= static_cast<int64_t>(counted + 1024));

	// All of them are found again, and leave room when the cache has none.
	const size_t before = tapeloop::audioPlacesLookedAt();
	CHECK(reader.readAudio(stored.manifest(), source, 1).failure == GopFailure::Damaged);
	CHECK(tapeloop::audioPlacesLookedAt() - before < 50);
	GopReader small(tapeloop::kDefaultGopCacheBytes, counted / 100);
	for (int chunk = 0; chunk < 1000; ++chunk) {
		++source.gops[1].audioHeaderCrc;
		REQUIRE(small.readAudio(stored.manifest(), source, 1).failure == GopFailure::Damaged);
		REQUIRE(small.cachedAudioBytes() <= counted / 100);
	}
}

TEST_CASE("playing a source counts the audio that is read and kept for it", "[audio]")
{
	StoredGop silent;
	silent.size = 100'000;
	StoredGop heard = silent;
	heard.audioSize = 10'000;
	const std::vector<StoredGop> gops{silent, heard, heard};
	const uint64_t pictures = playbackBytes(std::vector<StoredGop>{silent, silent, silent}, {});
	CHECK(pictures == 400'000);
	const uint64_t counted = playbackBytes(gops, {});
	CHECK(counted >= pictures + 2 * 10'000);
	CHECK(counted <= pictures + 2 * 40'000);

	// The buffer can hold a GOP whose audio it let go of. That is read through its own chunk.
	const Gops held = makeGops(3);
	const std::vector<std::weak_ptr<const Gop>> live(held.begin(), held.end());
	const uint64_t liveOnly = playbackBytes(std::vector<StoredGop>{silent, silent, silent}, live);
	CHECK(playbackBytes(gops, live) == liveOnly + (counted - pictures) + 10'000);
	// Before the store has written it, the replay has no sizes.
	CHECK(playbackBytes({}, live) == liveOnly);

	// Never more than its cache holds, and the largest chunk, if each fits in it. So does the
	// longest one that is recorded.
	std::vector<StoredGop> large(100, heard);
	for (StoredGop &gop : large) {
		gop.size = 0;
		gop.audioSize = 5'000'000;
	}
	CHECK(playbackBytes(large, {}) == tapeloop::kDefaultAudioCacheBytes + 5'000'000);
	large[50].audioSize = 19'400'000;
	CHECK(playbackBytes(large, {}) == tapeloop::kDefaultAudioCacheBytes + 19'400'000);
	// The last one read is kept when it does not fit, and then nothing else is.
	constexpr uint64_t kLargest = tapeloop::kMaxAudioChunkSize;
	large[50].audioSize = static_cast<uint32_t>(kLargest);
	CHECK(playbackBytes(large, {}) >= 2 * kLargest);
	CHECK(playbackBytes(large, {}) <= 2 * kLargest + 10'000);
	CHECK(playbackBytes(std::span(large).subspan(50, 1), {}) == playbackBytes(large, {}));
	// One that says it takes more than a chunk may is not read at all.
	large.assign(100, heard);
	for (StoredGop &gop : large) {
		gop.size = 0;
		gop.audioSize = static_cast<uint32_t>(tapeloop::kMaxAudioChunkSize) + 1;
	}
	CHECK(playbackBytes(large, {}) == 0);
}
