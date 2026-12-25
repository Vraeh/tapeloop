// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/GopReader.hpp"

#include "core/BufferBudget.hpp"
#include "core/FileIo.hpp"
#include "core/ReplayWriter.hpp"

#include "FifoWatchdog.hpp"
#include "StoredReplays.hpp"
#include "TempDirectory.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <vector>

using tapeloop::File;
using tapeloop::Gop;
using tapeloop::GopReader;
using tapeloop::playbackBytes;
using tapeloop::readableSizes;
using tapeloop::ReplayIndex;
using tapeloop::ReplayWriter;
using tapeloop::StoredSource;
using tapeloop::WrittenReplay;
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

fs::path segmentOf(const Stored &stored, size_t gop)
{
	return tapeloop::segmentPath(stored.manifest(), stored.source(), stored.source().gops.at(gop).segment);
}

} // namespace

TEST_CASE("a GOP comes from the buffer while the buffer holds it")
{
	TempDirectory dir;
	const Gops gops = makeGops(3);
	const Stored stored = store(dir.path(), gops);
	fs::remove(segmentOf(stored, 0));
	GopReader reader;
	CHECK(reader.read(stored.manifest(), stored.source(), 1, gops[1]) == gops[1]);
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
		const std::shared_ptr<const Gop> read = reader.read(stored.manifest(), stored.source(), i, expired);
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
	const std::shared_ptr<const Gop> first = reader.read(stored.manifest(), stored.source(), 1);
	REQUIRE(first);
	CHECK(reader.cachedBytes() == first->byteSize());
	fs::remove(segmentOf(stored, 1));
	CHECK(reader.read(stored.manifest(), stored.source(), 1) == first);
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
	const bool read = reader.read({}, stored.source(), 1) != nullptr;
	fs::current_path(before);
	CHECK_FALSE(read);
	CHECK(reader.stats().failed == 1);
}

TEST_CASE("a cache too small for one GOP still keeps the last one read")
{
	TempDirectory dir;
	const Gops gops = makeGops(2);
	const Stored stored = store(dir.path(), gops);
	GopReader reader(0);
	REQUIRE(reader.read(stored.manifest(), stored.source(), 0));
	const std::shared_ptr<const Gop> last = reader.read(stored.manifest(), stored.source(), 1);
	REQUIRE(last);
	CHECK(reader.cachedBytes() == last->byteSize());
	CHECK(reader.read(stored.manifest(), stored.source(), 1) == last);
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
		CHECK_FALSE(reader.read(stored.manifest(), stored.source(), 2));
		CHECK_FALSE(reader.read(stored.manifest(), stored.source(), 3));
	}
	SECTION("a byte of its data changed")
	{
		File(segment, File::Mode::ReadWrite).writeAt(third.offset + third.size - 1, std::vector<uint8_t>{0x5A});
		GopReader reader;
		CHECK_FALSE(reader.read(stored.manifest(), stored.source(), 2));
		CHECK(reader.read(stored.manifest(), stored.source(), 3));
	}
	SECTION("gone")
	{
		fs::remove(segment);
		GopReader reader;
		CHECK_FALSE(reader.read(stored.manifest(), stored.source(), 0));
	}
	SECTION("not the chunk the manifest meant")
	{
		StoredSource changed = stored.source();
		changed.gops[2].offset = changed.gops[3].offset;
		GopReader reader;
		CHECK_FALSE(reader.read(stored.manifest(), changed, 2));
		changed = stored.source();
		changed.gops[2].packetCount += 1;
		CHECK_FALSE(reader.read(stored.manifest(), changed, 2));
	}
	SECTION("its times other than the ones its index gives")
	{
		StoredSource changed = stored.source();
		// The fourth frame of the third GOP, still between its neighbours.
		changed.frameTimes[13] += tapeloop::Nanoseconds{1};
		GopReader reader;
		CHECK(reader.read(stored.manifest(), changed, 1));
		CHECK_FALSE(reader.read(stored.manifest(), changed, 2));
		// Nor from the cache, once read for an index that agrees with it.
		REQUIRE(reader.read(stored.manifest(), stored.source(), 2));
		CHECK_FALSE(reader.read(stored.manifest(), changed, 2));
		CHECK(reader.stats().failed == 2);
	}
	SECTION("larger than the segment holds")
	{
		StoredSource changed = stored.source();
		changed.gops[1].size = uint64_t{1} << 40;
		changed.gops[2].offset = uint64_t{1} << 40;
		GopReader reader;
		CHECK_FALSE(reader.read(stored.manifest(), changed, 1));
		CHECK_FALSE(reader.read(stored.manifest(), changed, 2));
		CHECK(reader.read(stored.manifest(), changed, 3));
	}
	SECTION("a size its chunk's header does not give")
	{
		StoredSource changed = stored.source();
		changed.gops[1].size += tapeloop::kReplayAlignment;
		GopReader reader;
		CHECK_FALSE(reader.read(stored.manifest(), changed, 1));
		CHECK(reader.read(stored.manifest(), changed, 2));
	}
	SECTION("past the end of the replay")
	{
		GopReader reader;
		CHECK_FALSE(reader.read(stored.manifest(), stored.source(), 4));
		StoredSource changed = stored.source();
		changed.gops[0].run = 5;
		CHECK_FALSE(reader.read(stored.manifest(), changed, 0));
		CHECK(reader.stats().failed == 2);
	}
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
	CHECK_FALSE(reader.read(stored.manifest(), stored.source(), 0));
	CHECK_FALSE(watchdog.released());
}
#endif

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
		const std::shared_ptr<const Gop> gop = reader.read(path, read->sources.front(), i);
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

	CHECK(stored.read(0) == gops[0]);
	const std::shared_ptr<const Gop> fromDisk = stored.read(2);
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
	const std::vector<uint64_t> sizes = readableSizes(stored.manifest(), stored.source());
	REQUIRE(sizes.size() == gops.size());
	const uint64_t one = gops.back()->byteSize();
	const uint64_t chunk = *std::max_element(sizes.begin(), sizes.end());

	// The buffer holds them all; the player may outlive it with the one it is paused on.
	CHECK(playbackBytes(sizes, live) == one);
	// Before the store has written it, the replay has no sizes.
	CHECK(playbackBytes({}, live) == one);
	// What the buffer let go of is read into the cache, whether it was read yet or not.
	gops.erase(gops.begin(), gops.begin() + 2);
	CHECK(playbackBytes(sizes, live) == sizes[0] + sizes[1] + std::max(sizes[0], sizes[1]) + one);
	// The GOP the player is paused on, which only it holds by now, is not counted twice.
	const std::shared_ptr<const Gop> paused = gops[1];
	gops.clear();
	const uint64_t all = std::accumulate(sizes.begin(), sizes.end(), uint64_t{0});
	CHECK(playbackBytes(sizes, live) == all - sizes[3] + chunk + paused->byteSize());
	// A replay read back from disk has no live GOPs.
	CHECK(playbackBytes(sizes, {}) == all + chunk);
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
	const std::vector<uint64_t> sizes = readableSizes(stored.manifest(), stored.source());
	const size_t largest = static_cast<size_t>(sizes.back());
	REQUIRE(sizes.front() < largest);
	for (const size_t limit : {size_t{1}, largest, 2 * largest + 1, 20 * largest}) {
		GopReader reader(limit);
		size_t most = 0;
		for (size_t i = 0; i < sizes.size(); ++i) {
			REQUIRE(reader.read(stored.manifest(), stored.source(), i));
			most = std::max(most, reader.cachedBytes() + reader.scratchBytes());
		}
		CHECK(reader.scratchBytes() == largest);
		CHECK(most <= playbackBytes(sizes, {}, limit));
		CHECK(playbackBytes(sizes, {}, limit) <= std::max(limit, largest) + largest);
	}
}

TEST_CASE("a GOP that does not lie inside its segment takes no memory from the buffers")
{
	TempDirectory dir;
	const Stored stored = store(dir.path(), makeGops(4));
	const std::vector<uint64_t> right = readableSizes(stored.manifest(), stored.source());
	const fs::path manifest = dir.path() / "from elsewhere.tplp";
	const auto readWith = [&](uint64_t lastSize) {
		ReplayIndex index = stored.written.index;
		index.sources.front().gops.back().size = lastSize;
		fs::remove(manifest);
		File(manifest, File::Mode::CreateNew).writeAt(0, tapeloop::encodeManifest(index, {}));
		return tapeloop::readReplayIndex(manifest);
	};
	const uint64_t last = stored.source().gops.back().size;
	const uint64_t segment = fs::file_size(segmentOf(stored, 0));
	for (const uint64_t lastSize : {segment, uint64_t{1} << 40, std::numeric_limits<uint64_t>::max()}) {
		const std::optional<ReplayIndex> index = readWith(lastSize);
		REQUIRE(index);
		const StoredSource &source = index->sources.front();
		const std::vector<uint64_t> sizes = readableSizes(manifest, source);
		REQUIRE(sizes.size() == 4);
		CHECK(std::equal(sizes.begin(), sizes.end() - 1, right.begin()));
		CHECK(sizes.back() == 0);

		GopReader reader;
		for (size_t i = 0; i < 3; ++i) {
			REQUIRE(reader.read(manifest, source, i));
		}
		CHECK_FALSE(reader.read(manifest, source, 3));
		const uint64_t held = playbackBytes(sizes, {});
		CHECK(held >= reader.cachedBytes() + reader.scratchBytes());
		CHECK(held == right[0] + right[1] + right[2] + *std::max_element(right.begin(), right.end() - 1));
		constexpr uint64_t kBudget = uint64_t{256} << 20;
		const std::vector<size_t> needs(2, size_t{200} << 20);
		for (const size_t share : tapeloop::shareBudget(needs, tapeloop::budgetBesidePlayback(kBudget, held))) {
			CHECK(share >= (kBudget - held) / 2 - 1);
		}
	}

	// Nor does one of a segment that is gone.
	const std::optional<ReplayIndex> index = readWith(last);
	REQUIRE(index);
	CHECK(readableSizes(manifest, index->sources.front()) == right);
	fs::remove(segmentOf(stored, 0));
	CHECK(readableSizes(manifest, index->sources.front()) == std::vector<uint64_t>(4, 0));
	CHECK(playbackBytes(std::vector<uint64_t>(4, 0), {}) == 0);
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
	CHECK(stored.read(0) == gops[0]);
	CHECK_FALSE(stored.read(1));

	const WrittenReplay written = ReplayWriter().write(capture);
	files->set(written.manifest, std::make_shared<const ReplayIndex>(written.index));
	const std::shared_ptr<const Gop> fromDisk = stored.read(1);
	REQUIRE(fromDisk);
	CHECK(sameGop(*fromDisk, *gops[1]));
	CHECK(stored.read(0) == gops[0]);
	CHECK(stored.stats().read == 1);
	// The files of a replay without the source have none of its GOPs.
	CHECK_FALSE(absent.read(1));
}
