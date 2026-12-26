// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/GopReader.hpp"

#include "core/BufferBudget.hpp"
#include "core/DecodePlanner.hpp"
#include "core/FileIo.hpp"
#include "core/ReplayWriter.hpp"

#include "AllocationCounter.hpp"
#include "FifoWatchdog.hpp"
#include "StoredReplays.hpp"
#include "TempDirectory.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <vector>

using tapeloop::File;
using tapeloop::Gop;
using tapeloop::GopFailure;
using tapeloop::GopRead;
using tapeloop::GopReader;
using tapeloop::playbackBytes;
using tapeloop::ReplayIndex;
using tapeloop::ReplayWriter;
using tapeloop::StoredGop;
using tapeloop::StoredSource;
using tapeloop::WrittenReplay;
using tapeloop::test::AllocationFailure;
using tapeloop::test::captureOf;
using tapeloop::test::Gops;
using tapeloop::test::kGopLength;
using tapeloop::test::makeGops;
using tapeloop::test::sameGop;
using tapeloop::test::sourceOf;
using tapeloop::test::SyntheticEncoder;
using tapeloop::test::TempDirectory;

namespace fs = std::filesystem;

namespace {

struct Stored {
	WrittenReplay written;
	const StoredSource &source() const { return written.index.sources.front(); }
	const fs::path &manifest() const { return written.manifest; }
};

Stored store(const fs::path &folder, const Gops &gops)
{
	return {ReplayWriter().write(captureOf(folder, {sourceOf("a", gops)}))};
}

// Nothing when the GOP was read.
std::optional<GopFailure> failureOf(const GopRead &read)
{
	return read ? std::nullopt : std::optional(read.failure);
}

fs::path segmentOf(const Stored &stored, size_t gop)
{
	return tapeloop::segmentPath(stored.manifest(), stored.source(), stored.source().gops.at(gop).segment);
}

uint64_t largestOf(const std::vector<StoredGop> &gops)
{
	uint64_t largest = 0;
	for (const StoredGop &gop : gops) {
		largest = std::max(largest, gop.size);
	}
	return largest;
}

} // namespace

TEST_CASE("a GOP comes from the buffer while the buffer holds it")
{
	TempDirectory dir;
	const Gops gops = makeGops(3);
	const Stored stored = store(dir.path(), gops);
	fs::remove(segmentOf(stored, 0));
	GopReader reader;
	CHECK(reader.read(stored.manifest(), stored.source(), 1, gops[1]).gop == gops[1]);
	CHECK(reader.stats().live == 1);
	CHECK(reader.cachedBytes() == 0);
}

TEST_CASE("a GOP the buffer let go of is read from its segment")
{
	TempDirectory dir;
	const Gops gops = makeGops(3);
	const Stored stored = store(dir.path(), gops);
	std::weak_ptr<const Gop> expired = makeGops(1).front();
	REQUIRE(expired.expired());
	GopReader reader;
	for (size_t i = 0; i < gops.size(); ++i) {
		const std::shared_ptr<const Gop> read = reader.read(stored.manifest(), stored.source(), i, expired).gop;
		REQUIRE(read);
		CHECK(read != gops[i]);
		CHECK(sameGop(*read, *gops[i]));
	}
	CHECK(reader.stats().read == 3);
	CHECK(reader.stats().live == 0);
}

TEST_CASE("a GOP read again comes from the cache")
{
	TempDirectory dir;
	const Gops gops = makeGops(2);
	const Stored stored = store(dir.path(), gops);
	GopReader reader;
	const std::shared_ptr<const Gop> first = reader.read(stored.manifest(), stored.source(), 1).gop;
	REQUIRE(first);
	CHECK(reader.cachedBytes() == first->byteSize());
	fs::remove(segmentOf(stored, 1));
	CHECK(reader.read(stored.manifest(), stored.source(), 1).gop == first);
	CHECK(reader.stats().cached == 1);
	CHECK(reader.stats().read == 1);
}

TEST_CASE("the cache stays within its size and keeps the GOPs read last")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	const Stored stored = store(dir.path(), gops);
	GopReader reader(2 * gops[0]->byteSize());
	for (size_t i = 0; i < 3; ++i) {
		REQUIRE(reader.read(stored.manifest(), stored.source(), i));
	}
	CHECK(reader.cachedBytes() == 2 * gops[0]->byteSize());
	// Reading GOP 1 again makes GOP 2 the oldest, so GOP 3 pushes GOP 2 out.
	REQUIRE(reader.read(stored.manifest(), stored.source(), 1));
	REQUIRE(reader.read(stored.manifest(), stored.source(), 3));
	fs::remove(segmentOf(stored, 0));
	CHECK(reader.read(stored.manifest(), stored.source(), 1));
	CHECK(reader.read(stored.manifest(), stored.source(), 3));
	CHECK_FALSE(reader.read(stored.manifest(), stored.source(), 2));
	CHECK_FALSE(reader.read(stored.manifest(), stored.source(), 0));
	CHECK(reader.stats().failed == 2);
}

TEST_CASE("a GOP is not looked for without a manifest")
{
	TempDirectory dir;
	const Gops gops = makeGops(2);
	const Stored stored = store(dir.path(), gops);
	// From here, the path of a segment without the manifest's folder leads to the segment.
	const fs::path before = fs::current_path();
	fs::current_path(dir.path());
	GopReader reader;
	const GopRead read = reader.read({}, stored.source(), 1);
	fs::current_path(before);
	CHECK_FALSE(read);
	CHECK(read.failure == GopFailure::Damaged);
	CHECK(reader.stats().failed == 1);
}

TEST_CASE("only a GOP that could be read counts as cached")
{
	TempDirectory dir;
	const Stored stored = store(dir.path(), makeGops(2));
	StoredSource changed = stored.source();
	changed.gops[1].run = static_cast<uint32_t>(changed.runs.size());
	GopReader reader;
	// With the replay in the working folder, its segments have the paths they would have
	// without a manifest.
	const fs::path before = fs::current_path();
	fs::current_path(dir.path());
	const fs::path manifest = stored.manifest().filename();
	const GopRead read = reader.read(manifest, stored.source(), 1);
	fs::current_path(before);
	REQUIRE(read);
	CHECK(reader.cached(manifest, stored.source(), 1));
	CHECK_FALSE(reader.cached({}, stored.source(), 1));
	CHECK_FALSE(reader.cached(manifest, stored.source(), 2));
	CHECK_FALSE(reader.cached(manifest, changed, 1));
}

TEST_CASE("a cache too small for one GOP still keeps the last one read")
{
	TempDirectory dir;
	const Gops gops = makeGops(2);
	const Stored stored = store(dir.path(), gops);
	GopReader reader(0);
	REQUIRE(reader.read(stored.manifest(), stored.source(), 0));
	const std::shared_ptr<const Gop> last = reader.read(stored.manifest(), stored.source(), 1).gop;
	REQUIRE(last);
	CHECK(reader.cachedBytes() == last->byteSize());
	CHECK(reader.read(stored.manifest(), stored.source(), 1).gop == last);
}

TEST_CASE("a GOP whose segment is damaged or gone is not read")
{
	TempDirectory dir;
	const Gops gops = makeGops(4);
	const Stored stored = store(dir.path(), gops);
	const tapeloop::StoredGop &third = stored.source().gops[2];
	const fs::path segment = segmentOf(stored, 0);

	SECTION("cut short")
	{
		fs::resize_file(segment, third.offset + third.size / 2);
		GopReader reader;
		CHECK(reader.read(stored.manifest(), stored.source(), 1));
		CHECK(failureOf(reader.read(stored.manifest(), stored.source(), 2)) == GopFailure::Damaged);
		CHECK(failureOf(reader.read(stored.manifest(), stored.source(), 3)) == GopFailure::Damaged);
	}
	SECTION("a byte of its data changed")
	{
		File(segment, File::Mode::ReadWrite).writeAt(third.offset + third.size - 1, std::vector<uint8_t>{0x5A});
		GopReader reader;
		CHECK(failureOf(reader.read(stored.manifest(), stored.source(), 2)) == GopFailure::Damaged);
		CHECK(reader.read(stored.manifest(), stored.source(), 3));
	}
	SECTION("gone")
	{
		fs::remove(segment);
		GopReader reader;
		CHECK(failureOf(reader.read(stored.manifest(), stored.source(), 0)) == GopFailure::Unavailable);
	}
	SECTION("not the chunk the manifest meant")
	{
		StoredSource changed = stored.source();
		changed.gops[2].offset = changed.gops[3].offset;
		GopReader reader;
		CHECK(failureOf(reader.read(stored.manifest(), changed, 2)) == GopFailure::Damaged);
		changed = stored.source();
		changed.gops[2].packetCount += 1;
		CHECK(failureOf(reader.read(stored.manifest(), changed, 2)) == GopFailure::Damaged);
	}
	SECTION("its times other than the ones its index gives")
	{
		StoredSource changed = stored.source();
		// The fourth frame of the third GOP, still between its neighbours.
		changed.frameTimes[13] += tapeloop::Nanoseconds{1};
		GopReader reader;
		CHECK(reader.read(stored.manifest(), changed, 1));
		CHECK(failureOf(reader.read(stored.manifest(), changed, 2)) == GopFailure::Damaged);
		// Nor from the cache, once read for an index that agrees with it.
		REQUIRE(reader.read(stored.manifest(), stored.source(), 2));
		CHECK(failureOf(reader.read(stored.manifest(), changed, 2)) == GopFailure::Damaged);
		CHECK(reader.stats().failed == 2);
	}
	SECTION("larger than the segment holds")
	{
		StoredSource changed = stored.source();
		changed.gops[1].size = uint64_t{1} << 40;
		changed.gops[2].offset = uint64_t{1} << 40;
		GopReader reader;
		CHECK(failureOf(reader.read(stored.manifest(), changed, 1)) == GopFailure::Damaged);
		CHECK(failureOf(reader.read(stored.manifest(), changed, 2)) == GopFailure::Damaged);
		CHECK(reader.read(stored.manifest(), changed, 3));
	}
	SECTION("a size its chunk's header does not give")
	{
		StoredSource changed = stored.source();
		changed.gops[1].size += tapeloop::kReplayAlignment;
		GopReader reader;
		CHECK(failureOf(reader.read(stored.manifest(), changed, 1)) == GopFailure::Damaged);
		CHECK(reader.read(stored.manifest(), changed, 2));
	}
	SECTION("past the end of the replay")
	{
		GopReader reader;
		CHECK(failureOf(reader.read(stored.manifest(), stored.source(), 4)) == GopFailure::Damaged);
		StoredSource changed = stored.source();
		changed.gops[0].run = 5;
		CHECK(failureOf(reader.read(stored.manifest(), changed, 0)) == GopFailure::Damaged);
		// Just past the last run.
		changed.gops[0].run = static_cast<uint32_t>(changed.runs.size());
		CHECK(failureOf(reader.read(stored.manifest(), changed, 0)) == GopFailure::Damaged);
		CHECK(reader.stats().failed == 3);
	}
}

TEST_CASE("a GOP that ends where its segment does is read")
{
	TempDirectory dir;
	const Gops gops = makeGops(3);
	const Stored stored = store(dir.path(), gops);
	const StoredGop &last = stored.source().gops[2];
	fs::resize_file(segmentOf(stored, 2), last.offset + last.size);
	GopReader reader;
	const GopRead read = reader.read(stored.manifest(), stored.source(), 2);
	REQUIRE(read);
	CHECK(sameGop(*read.gop, *gops[2]));
}

#ifndef _WIN32
TEST_CASE("a named pipe in place of a segment is refused without waiting for a writer")
{
	TempDirectory dir;
	const Stored stored = store(dir.path(), makeGops(2));
	const fs::path segment = segmentOf(stored, 0);
	fs::remove(segment);
	// The watchdog lets a read that waits for a writer go, so that it fails the test
	// instead of hanging it.
	const tapeloop::test::FifoWatchdog watchdog(segment);
	GopReader reader;
	CHECK(failureOf(reader.read(stored.manifest(), stored.source(), 0)) == GopFailure::Unavailable);
	CHECK_FALSE(watchdog.released());
}
#endif

TEST_CASE("a GOP whose segment was gone for a while is read once it is back")
{
	TempDirectory dir;
	const Gops gops = makeGops(2);
	const Stored stored = store(dir.path(), gops);
	const fs::path segment = segmentOf(stored, 0);
	const fs::path away = dir.path() / "away";
	GopReader reader;
	fs::rename(segment, away);
	const GopRead gone = reader.read(stored.manifest(), stored.source(), 1);
	CHECK(failureOf(gone) == GopFailure::Unavailable);
	// Names the file for the log, without the folders above it.
	const std::string reason = gone.reason;
	CHECK(reason.starts_with(tapeloop::utf8FromPath(segment.filename())));
	CHECK(reason.find(tapeloop::utf8FromPath(dir.path().filename())) == std::string::npos);
	fs::rename(away, segment);
	const GopRead back = reader.read(stored.manifest(), stored.source(), 1);
	REQUIRE(back);
	CHECK(sameGop(*back.gop, *gops[1]));
	CHECK(reader.stats().failed == 1);
}

TEST_CASE("a GOP is unavailable, not damaged, when memory runs out while it is read")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocation failures cannot be injected in this configuration");
	}
	TempDirectory dir;
	const Gops gops = makeGops(2);
	const Stored stored = store(dir.path(), gops);
	size_t unavailable = 0;
	size_t notRemembered = 0;
	// Each allocation of a read in turn, until none is left to fail.
	for (size_t skip = 0;; ++skip) {
		CAPTURE(skip);
		GopReader reader;
		GopRead read;
		bool triggered = false;
		{
			const AllocationFailure failure(skip);
			read = reader.read(stored.manifest(), stored.source(), 1);
			triggered = failure.triggered();
		}
		if (!read) {
			++unavailable;
			CHECK(read.failure == GopFailure::Unavailable);
			CHECK(std::string(read.reason) == "out of memory");
		}
		const GopRead again = reader.read(stored.manifest(), stored.source(), 1);
		REQUIRE(again);
		CHECK(sameGop(*again.gop, *gops[1]));
		// A GOP read with no memory left to cache it plays all the same.
		if (triggered && read) {
			++notRemembered;
			CHECK(reader.stats().read == 2);
		}
		if (!triggered) {
			REQUIRE(read);
			break;
		}
	}
	CHECK(unavailable > 0);
	CHECK(notRemembered > 0);
}

TEST_CASE("a self-contained replay is read from its own file, its index without its GOPs")
{
	TempDirectory dir;
	const Gops gops = makeGops(3);
	const Stored stored = store(dir.path(), gops);
	ReplayIndex index = stored.written.index;
	std::vector<uint8_t> bytes(tapeloop::kManifestIndexOffset, 0);
	for (size_t i = 0; i < gops.size(); ++i) {
		const tapeloop::ChunkPlace place = tapeloop::appendGopChunk(bytes, 0, *gops[i]);
		tapeloop::StoredGop &gop = index.sources.front().gops[i];
		gop = {tapeloop::kOwnFile, gop.packetCount, place.offset, place.size, place.headerCrc, gop.run};
	}
	const std::vector<uint8_t> head = tapeloop::encodeManifestHead(index, {});
	std::copy(head.begin(), head.end(), bytes.begin());
	const std::vector<uint8_t> tail = tapeloop::encodeManifestTail(index, bytes.size());
	bytes.insert(bytes.end(), tail.begin(), tail.end());
	const fs::path path = dir.path() / "exported.tplp";
	File(path, File::Mode::CreateNew).writeAt(0, bytes);

	const std::optional<ReplayIndex> read = tapeloop::readReplayIndex(path);
	REQUIRE(read);
	REQUIRE(tapeloop::selfContained(*read));
	CHECK(tapeloop::segmentPath(path, read->sources.front(), tapeloop::kOwnFile) == path);
	// The segments it was copied from are not needed.
	fs::remove_all(dir.path() / "data");
	GopReader reader;
	for (size_t i = 0; i < gops.size(); ++i) {
		const std::shared_ptr<const Gop> gop = reader.read(path, read->sources.front(), i).gop;
		REQUIRE(gop);
		CHECK(sameGop(*gop, *gops[i]));
	}
}

TEST_CASE("a stored source gives a planner its GOPs from the buffer while it holds them, else from disk")
{
	TempDirectory dir;
	const Gops gops = makeGops(3);
	tapeloop::CaptureSource trimmed{
		"a", "Camera a", tapeloop::Clip(gops, gops.front()->packets()[2].time, gops.back()->packets()[1].time)};
	const WrittenReplay written = ReplayWriter().write(captureOf(dir.path(), {trimmed}));
	const StoredSource &source = written.index.sources.front();
	tapeloop::StoredGops stored(written.manifest, source, {gops[0]});
	CHECK(stored.gopCount() == 3);
	CHECK(stored.packetCount(1) == gops[1]->packets().size());
	// Only the frames between the in and out points play; the others serve decoding.
	const std::vector<tapeloop::Nanoseconds> times = stored.frameTimes();
	REQUIRE_FALSE(times.empty());
	CHECK(times.front() == gops.front()->packets()[2].time);
	CHECK(times.back() == gops.back()->packets()[1].time);
	CHECK(times.size() == source.frameTimes.size() - 2 - (gops.back()->packets().size() - 2));
	CHECK(stored.locate(gops[1]->packets()[3].time).gop == 1);
	CHECK(stored.locate(gops[1]->packets()[3].time).packet == 3);

	CHECK(stored.read(0).gop == gops[0]);
	const std::shared_ptr<const Gop> fromDisk = stored.read(2).gop;
	REQUIRE(fromDisk);
	CHECK(sameGop(*fromDisk, *gops[2]));
	CHECK(stored.stats().live == 1);
	CHECK(stored.stats().read == 1);
}

TEST_CASE("playing a source holds the GOPs the buffer let go of, their chunk and one more")
{
	TempDirectory dir;
	Gops gops = makeGops(6);
	const Stored stored = store(dir.path(), gops);
	const std::vector<std::weak_ptr<const Gop>> live(gops.begin(), gops.end());
	const std::vector<StoredGop> &onDisk = stored.source().gops;
	REQUIRE(onDisk.size() == gops.size());
	const uint64_t one = gops.back()->byteSize();
	const uint64_t chunk = largestOf(onDisk);

	// The buffer holds them all; the player may outlive it with the one it is paused on.
	CHECK(playbackBytes(onDisk, live) == one);
	// Before the store has written it, the replay has no sizes.
	CHECK(playbackBytes({}, live) == one);
	// What the buffer let go of is read into the cache, whether it was read yet or not.
	gops.erase(gops.begin(), gops.begin() + 2);
	CHECK(playbackBytes(onDisk, live) ==
	      onDisk[0].size + onDisk[1].size + std::max(onDisk[0].size, onDisk[1].size) + one);
	// The GOP the player is paused on, which only it holds by now, is not counted twice.
	const std::shared_ptr<const Gop> paused = gops[1];
	gops.clear();
	const uint64_t all = std::accumulate(onDisk.begin(), onDisk.end(), uint64_t{0},
					     [](uint64_t sum, const StoredGop &gop) { return sum + gop.size; });
	CHECK(playbackBytes(onDisk, live) == all - onDisk[3].size + chunk + paused->byteSize());
	// A replay read back from disk has no live GOPs.
	CHECK(playbackBytes(onDisk, {}) == all + chunk);
}

TEST_CASE("a GOP let go of before the store has written the replay counts for nothing")
{
	const std::vector<std::weak_ptr<const Gop>> live(2);
	CHECK(playbackBytes({}, live) == 0);
}

TEST_CASE("reading a source never holds more than playing it is counted for")
{
	TempDirectory dir;
	// Each GOP is larger than the one before, so the chunk they are read through grows.
	Gops gops;
	for (size_t frameSize = 500; frameSize <= 1500; frameSize += 200) {
		SyntheticEncoder::Config settings;
		settings.gopLength = kGopLength;
		settings.keyframeSize = 3 * frameSize;
		settings.frameSize = frameSize;
		settings.firstFrame = static_cast<int64_t>(gops.size()) * kGopLength;
		SyntheticEncoder encoder(settings);
		tapeloop::GopBuilder builder(encoder.frameDuration());
		builder.setCodecConfig(tapeloop::VideoCodec::H264, tapeloop::test::h264Config());
		for (int64_t frame = 0; frame < kGopLength; ++frame) {
			builder.append(encoder.next());
		}
		gops.push_back(builder.seal());
	}
	const Stored stored = store(dir.path(), gops);
	const std::vector<StoredGop> &onDisk = stored.source().gops;
	const auto largest = static_cast<size_t>(onDisk.back().size);
	REQUIRE(onDisk.front().size < largest);
	for (const size_t limit : {largest, 2 * largest + 1, 20 * largest}) {
		GopReader reader(limit);
		size_t most = 0;
		for (size_t i = 0; i < onDisk.size(); ++i) {
			REQUIRE(reader.read(stored.manifest(), stored.source(), i));
			most = std::max(most, reader.cachedBytes() + reader.scratchBytes());
		}
		CHECK(reader.scratchBytes() == largest);
		CHECK(most <= playbackBytes(onDisk, {}, limit));
		CHECK(playbackBytes(onDisk, {}, limit) <= limit + largest);
	}
}

TEST_CASE("a GOP counts for no more than the read cache holds, whatever size its manifest gives")
{
	TempDirectory dir;
	const Stored stored = store(dir.path(), makeGops(4));
	const fs::path manifest = dir.path() / "from elsewhere.tplp";
	const auto readWith = [&](size_t changed, uint64_t size) {
		ReplayIndex index = stored.written.index;
		std::vector<StoredGop> &gops = index.sources.front().gops;
		// Each in a segment of its own, as a manifest whose GOPs overlap is refused.
		for (size_t i = gops.size() - changed; i < gops.size(); ++i) {
			gops[i].segment = static_cast<uint32_t>(i);
			gops[i].size = size;
		}
		fs::remove(manifest);
		File(manifest, File::Mode::CreateNew).writeAt(0, tapeloop::encodeManifest(index, {}));
		return tapeloop::readReplayIndex(manifest);
	};
	constexpr uint64_t kCache = tapeloop::kDefaultGopCacheBytes;
	constexpr uint64_t kLargest = std::numeric_limits<uint64_t>::max();
	for (const uint64_t size : {uint64_t{1} << 40, kLargest}) {
		for (const size_t changed : {size_t{1}, size_t{4}}) {
			const std::optional<ReplayIndex> index = readWith(changed, size);
			REQUIRE(index);
			const std::vector<StoredGop> &gops = index->sources.front().gops;
			REQUIRE(gops.back().size == size);
			// Full, and a chunk as large.
			CHECK(playbackBytes(gops, {}) == 2 * kCache);
			// The automatic budget of a computer with 8 GiB.
			constexpr uint64_t kBudget = uint64_t{2} << 30;
			CHECK(tapeloop::budgetBesidePlayback(kBudget, playbackBytes(gops, {})) == kBudget - 2 * kCache);
			CHECK(playbackBytes(gops, {}, std::numeric_limits<size_t>::max()) >= size);
		}
	}
	const std::optional<ReplayIndex> all = readWith(4, kLargest);
	REQUIRE(all);
	CHECK(playbackBytes(all->sources.front().gops, {}, std::numeric_limits<size_t>::max()) == kLargest);
}

TEST_CASE("a source played while its replay is written reads its files once they are set")
{
	TempDirectory dir;
	const Gops gops = makeGops(3);
	const tapeloop::ReplayCapture capture = captureOf(dir.path(), {sourceOf("a", gops)});
	// The capture's index, without segments, and a buffer that holds the first GOP only.
	const StoredSource captured = tapeloop::indexOf(capture).sources.front();
	auto files = std::make_shared<tapeloop::ReplayFiles>();
	tapeloop::StoredGops stored(files, captured, {gops[0]});
	StoredSource other = captured;
	other.key = "b";
	tapeloop::StoredGops absent(files, other, {});
	CHECK(stored.read(0).gop == gops[0]);
	// Its files may still come, so this is no damage.
	CHECK(failureOf(stored.read(1)) == GopFailure::Unavailable);

	const WrittenReplay written = ReplayWriter().write(capture);
	files->set(written.manifest, std::make_shared<const ReplayIndex>(written.index));
	const std::shared_ptr<const Gop> fromDisk = stored.read(1).gop;
	REQUIRE(fromDisk);
	CHECK(sameGop(*fromDisk, *gops[1]));
	CHECK(stored.read(0).gop == gops[0]);
	CHECK(stored.stats().read == 1);
	// The files of a replay without the source have none of its GOPs.
	CHECK(failureOf(absent.read(1)) == GopFailure::Damaged);
}

TEST_CASE("a source whose replay is never saved stops being unavailable")
{
	TempDirectory dir;
	const Gops gops = makeGops(3);
	const tapeloop::ReplayCapture capture = captureOf(dir.path(), {sourceOf("a", gops)});
	auto files = std::make_shared<tapeloop::ReplayFiles>();
	tapeloop::StoredGops stored(files, tapeloop::indexOf(capture).sources.front(), {gops[0]});
	int misses = 0;
	while (failureOf(stored.read(1)) == GopFailure::Unavailable) {
		REQUIRE(++misses < 100);
	}
	// Some seconds' worth at the pace of a planner, for the library's poll to set the files.
	CHECK(misses * tapeloop::kGopRetryInterval >= std::chrono::seconds{3});
	const GopRead never = stored.read(2);
	CHECK(failureOf(never) == GopFailure::Damaged);
	CHECK(std::string(never.reason) == "it was never saved");
	CHECK(stored.read(0).gop == gops[0]);

	// Files that come later all the same are taken.
	const WrittenReplay written = ReplayWriter().write(capture);
	files->set(written.manifest, std::make_shared<const ReplayIndex>(written.index));
	const GopRead read = stored.read(1);
	REQUIRE(read);
	CHECK(sameGop(*read.gop, *gops[1]));
}
