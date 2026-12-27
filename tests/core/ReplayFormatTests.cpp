// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/Crc32c.hpp"
#include "core/ReplayFormat.hpp"

#include "SyntheticEncoder.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using tapeloop::ChunkPlace;
using tapeloop::CodecConfig;
using tapeloop::Gop;
using tapeloop::GopBuilder;
using tapeloop::GopKey;
using tapeloop::Nanoseconds;
using tapeloop::ReplayIndex;
using tapeloop::StoredGop;
using tapeloop::StoredRun;
using tapeloop::StoredSource;
using tapeloop::VideoCodec;
using tapeloop::test::SyntheticEncoder;

namespace {

using Gops = std::vector<std::shared_ptr<const Gop>>;

SyntheticEncoder::Config smallFrames(int64_t firstFrame = 0)
{
	SyntheticEncoder::Config config;
	config.gopLength = 5;
	config.keyframeSize = 300;
	config.frameSize = 100;
	config.firstFrame = firstFrame;
	return config;
}

Gops makeGops(size_t count, VideoCodec codec, std::shared_ptr<const CodecConfig> config, int64_t firstFrame = 0)
{
	SyntheticEncoder encoder(smallFrames(firstFrame));
	GopBuilder builder(encoder.frameDuration());
	builder.setCodecConfig(codec, std::move(config));
	Gops gops;
	for (size_t gop = 0; gop < count; ++gop) {
		for (int frame = 0; frame < 5; ++frame) {
			builder.append(encoder.next());
		}
		gops.push_back(builder.seal());
	}
	return gops;
}

StoredRun runOf(const Gop &gop)
{
	return {gop.codec(), gop.frameDuration(),
		gop.codecConfig() ? std::make_shared<const CodecConfig>(*gop.codecConfig()) : nullptr,
		tapeloop::runKeyOf(gop.codec(), gop.codecConfig())};
}

void requireSame(const Gop &read, const Gop &written)
{
	REQUIRE(read.packets().size() == written.packets().size());
	for (size_t i = 0; i < read.packets().size(); ++i) {
		const tapeloop::PacketRecord &a = read.packets()[i];
		const tapeloop::PacketRecord &b = written.packets()[i];
		CHECK(a.pts == b.pts);
		CHECK(a.dts == b.dts);
		CHECK(a.time == b.time);
		CHECK(a.keyframe == b.keyframe);
		const std::span<const uint8_t> readData = read.packetData(i);
		const std::span<const uint8_t> writtenData = written.packetData(i);
		CHECK(std::equal(readData.begin(), readData.end(), writtenData.begin(), writtenData.end()));
	}
	CHECK(read.codec() == written.codec());
	CHECK(read.frameDuration() == written.frameDuration());
	REQUIRE((read.codecConfig() == nullptr) == (written.codecConfig() == nullptr));
	if (read.codecConfig()) {
		CHECK(*read.codecConfig() == *written.codecConfig());
	}
}

// A source of the index for these GOPs, as if they were written at these places of
// segment 0.
StoredSource sourceOf(const std::string &key, const Gops &gops, const std::vector<ChunkPlace> &places)
{
	StoredSource source;
	source.key = key;
	source.name = "Camera " + key;
	for (size_t i = 0; i < gops.size(); ++i) {
		const Gop &gop = *gops[i];
		const uint32_t runKey = tapeloop::runKeyOf(gop.codec(), gop.codecConfig());
		if (source.runs.empty() || source.runs.back().key != runKey) {
			source.runs.push_back(runOf(gop));
		}
		source.gops.push_back({0, static_cast<uint32_t>(gop.packets().size()), places[i].offset, places[i].size,
				       places[i].headerCrc, static_cast<uint32_t>(source.runs.size() - 1)});
		for (const tapeloop::PacketRecord &packet : gop.packets()) {
			source.frameTimes.push_back(packet.time);
		}
	}
	source.in = source.frameTimes.at(1);
	source.out = source.frameTimes.back();
	return source;
}

// twoSources with audio in some of its GOPs. Their chunks lie 4096 bytes apart, so those with
// audio move further on to make room for it.
ReplayIndex withAudio(ReplayIndex index)
{
	std::vector<StoredGop> &gops = index.sources[0].gops;
	for (size_t i = 0; i < gops.size(); ++i) {
		gops[i].offset = 4096 + 3 * 4096 * i;
	}
	gops[0].audioSize = 500;
	gops[0].audioHeaderCrc = 0xCAFE0001;
	gops[2].audioSize = 8192;
	gops[2].audioHeaderCrc = 0xCAFE0002;
	return index;
}

ReplayIndex twoSources()
{
	const auto config = std::make_shared<const CodecConfig>(CodecConfig{0, 0, 0, 1, 0x67, 0x42});
	Gops first = makeGops(2, VideoCodec::H264, config);
	const Gops hevc = makeGops(2, VideoCodec::Hevc, nullptr, 10);
	first.insert(first.end(), hevc.begin(), hevc.end());
	const Gops second = makeGops(3, VideoCodec::H264, config);
	std::vector<ChunkPlace> places;
	for (size_t i = 0; i < 4; ++i) {
		places.push_back({4096 * (i + 1), 1000 + i, static_cast<uint32_t>(i * 77)});
	}
	ReplayIndex index;
	index.id = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
	index.capturedAtUtc = 1'791'000'000'000'000'000;
	index.capturedAtClock = Nanoseconds{123'456'789};
	index.sources.push_back(sourceOf("a", first, places));
	index.sources.push_back(sourceOf("b", second, places));
	index.start = index.sources[0].in;
	index.end = index.sources[0].out;
	return index;
}

void requireSame(const ReplayIndex &a, const ReplayIndex &b)
{
	CHECK(a.id == b.id);
	CHECK(a.capturedAtUtc == b.capturedAtUtc);
	CHECK(a.capturedAtClock == b.capturedAtClock);
	CHECK(a.start == b.start);
	CHECK(a.end == b.end);
	REQUIRE(a.sources.size() == b.sources.size());
	for (size_t s = 0; s < a.sources.size(); ++s) {
		const StoredSource &x = a.sources[s];
		const StoredSource &y = b.sources[s];
		CHECK(x.key == y.key);
		CHECK(x.name == y.name);
		CHECK(x.in == y.in);
		CHECK(x.out == y.out);
		CHECK(x.frameTimes == y.frameTimes);
		REQUIRE(x.runs.size() == y.runs.size());
		for (size_t r = 0; r < x.runs.size(); ++r) {
			CHECK(x.runs[r].codec == y.runs[r].codec);
			CHECK(x.runs[r].frameDuration == y.runs[r].frameDuration);
			CHECK(x.runs[r].key == y.runs[r].key);
			REQUIRE((x.runs[r].config == nullptr) == (y.runs[r].config == nullptr));
			if (x.runs[r].config) {
				CHECK(*x.runs[r].config == *y.runs[r].config);
			}
		}
		REQUIRE(x.gops.size() == y.gops.size());
		for (size_t g = 0; g < x.gops.size(); ++g) {
			CHECK(x.gops[g].segment == y.gops[g].segment);
			CHECK(x.gops[g].packetCount == y.gops[g].packetCount);
			CHECK(x.gops[g].offset == y.gops[g].offset);
			CHECK(x.gops[g].size == y.gops[g].size);
			CHECK(x.gops[g].headerCrc == y.gops[g].headerCrc);
			CHECK(x.gops[g].run == y.gops[g].run);
			CHECK(x.gops[g].audioSize == y.gops[g].audioSize);
			CHECK(x.gops[g].audioHeaderCrc == y.gops[g].audioHeaderCrc);
		}
	}
}

uint64_t getLe(std::span<const uint8_t> bytes, size_t at, size_t size)
{
	uint64_t value = 0;
	for (size_t i = 0; i < size; ++i) {
		value |= uint64_t{bytes[at + i]} << (8 * i);
	}
	return value;
}

void putLe(std::span<uint8_t> bytes, size_t at, size_t size, uint64_t value)
{
	for (size_t i = 0; i < size; ++i) {
		bytes[at + i] = static_cast<uint8_t>(value >> (8 * i));
	}
}

// The index payload of a manifest, between its chunk header and its footer.
std::vector<uint8_t> indexPayloadOf(const std::vector<uint8_t> &manifest)
{
	const auto at = static_cast<std::ptrdiff_t>(tapeloop::kManifestIndexOffset + tapeloop::kChunkHeaderSize);
	return {manifest.begin() + at, manifest.end() - tapeloop::kManifestFooterSize};
}

// The manifest with another index payload, and the sizes and CRCs that depend on it
// written again, so that only what the payload says can be wrong.
std::vector<uint8_t> withIndexPayload(const std::vector<uint8_t> &manifest, const std::vector<uint8_t> &payload)
{
	const size_t chunkAt = tapeloop::kManifestIndexOffset;
	std::vector<uint8_t> file(manifest.begin(),
				  manifest.begin() + static_cast<std::ptrdiff_t>(chunkAt + tapeloop::kChunkHeaderSize));
	putLe(file, chunkAt + 8, 8, payload.size());
	putLe(file, chunkAt + 24, 4, tapeloop::crc32c(payload));
	putLe(file, chunkAt + 28, 4, tapeloop::crc32c(std::span<const uint8_t>(file).subspan(chunkAt, 28)));
	file.insert(file.end(), payload.begin(), payload.end());
	const size_t footerAt = file.size();
	file.insert(file.end(), manifest.end() - tapeloop::kManifestFooterSize, manifest.end());
	putLe(file, footerAt + 24, 8, tapeloop::kChunkHeaderSize + payload.size());
	putLe(file, footerAt + 48, 8, file.size());
	putLe(file, footerAt + 60, 4, tapeloop::crc32c(std::span<const uint8_t>(file).subspan(footerAt, 60)));
	return file;
}

} // namespace

TEST_CASE("a GOP chunk gives back the GOP it was written from")
{
	const auto config = std::make_shared<const CodecConfig>(CodecConfig{0, 0, 0, 1, 0x67, 0x64, 0x00, 0x28});
	const Gops gops = makeGops(3, VideoCodec::Hevc, config);
	std::vector<uint8_t> segment(tapeloop::kReplayAlignment, 0);
	const ChunkPlace run = tapeloop::appendRunChunk(segment, 0, *gops[0]);
	CHECK(run.offset == tapeloop::kReplayAlignment);
	std::vector<ChunkPlace> places;
	for (size_t i = 0; i < gops.size(); ++i) {
		places.push_back(tapeloop::appendGopChunk(segment, static_cast<uint32_t>(i + 1), *gops[i]));
	}
	CHECK(segment.size() % tapeloop::kReplayAlignment == 0);
	for (size_t i = 0; i < gops.size(); ++i) {
		const ChunkPlace &place = places[i];
		CHECK(place.offset % tapeloop::kReplayAlignment == 0);
		const std::span<const uint8_t> chunk =
			std::span<const uint8_t>(segment).subspan(place.offset, place.size);
		const std::shared_ptr<const Gop> read =
			tapeloop::decodeGopChunk(chunk, place.headerCrc, runOf(*gops[i]));
		REQUIRE(read);
		requireSame(*read, *gops[i]);
		const std::optional<GopKey> key = tapeloop::peekGopKey(chunk);
		REQUIRE(key);
		CHECK(*key == tapeloop::gopKeyOf(*gops[i]));
		CHECK(tapeloop::gopChunkSizeFromHeader(chunk.first(tapeloop::kChunkHeaderSize), place.headerCrc) ==
		      place.size);
	}
	// The chunk read can be longer than the chunk, padding included.
	const std::span<const uint8_t> padded = std::span<const uint8_t>(segment).subspan(places[0].offset, 8192);
	CHECK(tapeloop::decodeGopChunk(padded, places[0].headerCrc, runOf(*gops[0])));
	// Reading a RUN chunk where a GOP was meant finds nothing.
	CHECK_FALSE(tapeloop::decodeGopChunk(std::span<const uint8_t>(segment).subspan(run.offset, run.size),
					     run.headerCrc, runOf(*gops[0])));
	CHECK_FALSE(tapeloop::gopChunkSizeFromHeader(std::span<const uint8_t>(segment).subspan(run.offset, run.size),
						     run.headerCrc));
}

TEST_CASE("a chunk's size is known before it is appended")
{
	// A configuration that takes the RUN chunk past one aligned block.
	const auto large = std::make_shared<const CodecConfig>(CodecConfig(5000, 0x42));
	for (const auto &config : {std::shared_ptr<const CodecConfig>(), large}) {
		const Gops gops = makeGops(2, VideoCodec::H264, config);
		std::vector<uint8_t> segment(tapeloop::kReplayAlignment, 0);
		size_t before = segment.size();
		tapeloop::appendRunChunk(segment, 0, *gops[0]);
		CHECK(segment.size() - before == tapeloop::runChunkSize(*gops[0]));
		before = segment.size();
		tapeloop::appendGopChunk(segment, 1, *gops[1]);
		CHECK(segment.size() - before == tapeloop::gopChunkSize(*gops[1]));
	}
	CHECK(tapeloop::runChunkSize(*makeGops(1, VideoCodec::H264, large)[0]) == 2 * tapeloop::kReplayAlignment);
}

TEST_CASE("a GOP chunk that is damaged, cut short or not the one meant is refused")
{
	const Gops gops = makeGops(1, VideoCodec::H264, nullptr);
	std::vector<uint8_t> segment;
	const ChunkPlace place = tapeloop::appendGopChunk(segment, 0, *gops[0]);
	const StoredRun run = runOf(*gops[0]);
	const auto decode = [&](std::span<const uint8_t> chunk) {
		return tapeloop::decodeGopChunk(chunk, place.headerCrc, run);
	};
	const std::span<const uint8_t> chunk = std::span<const uint8_t>(segment).first(place.size);
	REQUIRE(decode(chunk));
	for (size_t at = 0; at < place.size; at += 7) {
		std::vector<uint8_t> damaged(chunk.begin(), chunk.end());
		damaged[at] ^= 0x10;
		CAPTURE(at);
		CHECK_FALSE(decode(damaged));
	}
	for (size_t size = 0; size < place.size; size += 11) {
		CHECK_FALSE(decode(chunk.first(size)));
	}
	CHECK_FALSE(tapeloop::decodeGopChunk(chunk, place.headerCrc + 1, run));
	CHECK_FALSE(tapeloop::gopChunkSizeFromHeader(chunk, place.headerCrc + 1));
	CHECK_FALSE(tapeloop::gopChunkSizeFromHeader(chunk.first(tapeloop::kChunkHeaderSize - 1), place.headerCrc));
	std::vector<uint8_t> header(chunk.begin(), chunk.begin() + tapeloop::kChunkHeaderSize);
	header[8] ^= 0x01;
	CHECK_FALSE(tapeloop::gopChunkSizeFromHeader(header, place.headerCrc));
	StoredRun other = run;
	other.key += 1;
	CHECK_FALSE(tapeloop::decodeGopChunk(chunk, place.headerCrc, other));
}

TEST_CASE("a GOP chunk whose packets are shown long after they are decoded is refused")
{
	// A keyframe, then a frame decoded at dts and shown at pts.
	const auto decodes = [](int64_t pts, int64_t dts) {
		GopBuilder builder(Nanoseconds{16'666'667});
		builder.setCodecConfig(VideoCodec::H264, nullptr);
		const std::vector<uint8_t> data(10, 0x42);
		builder.append({data, 0, 0, Nanoseconds{0}, true});
		builder.append({data, pts, dts, Nanoseconds{16'666'667}, false});
		const std::shared_ptr<const Gop> gop = builder.seal();
		std::vector<uint8_t> segment;
		const ChunkPlace place = tapeloop::appendGopChunk(segment, 0, *gop);
		return tapeloop::decodeGopChunk(segment, place.headerCrc, runOf(*gop)) != nullptr;
	};
	constexpr int64_t kLargest = std::numeric_limits<int64_t>::max();
	constexpr int64_t kSmallest = std::numeric_limits<int64_t>::min();
	CHECK(decodes(1, 1));
	CHECK(decodes(17, 1));
	CHECK_FALSE(decodes(18, 1));
	CHECK_FALSE(decodes(1, 2));
	CHECK_FALSE(decodes(kLargest, 0));
	CHECK_FALSE(decodes(kLargest, kSmallest));
	CHECK_FALSE(decodes(kSmallest, kLargest));
}

TEST_CASE("the GOP still being encoded has another key than the GOP it becomes")
{
	SyntheticEncoder encoder(smallFrames());
	GopBuilder builder(encoder.frameDuration());
	for (int frame = 0; frame < 3; ++frame) {
		builder.append(encoder.next());
	}
	const std::shared_ptr<const Gop> open = builder.snapshot();
	builder.append(encoder.next());
	const std::shared_ptr<const Gop> sealed = builder.seal();
	const GopKey a = tapeloop::gopKeyOf(*open);
	const GopKey b = tapeloop::gopKeyOf(*sealed);
	CHECK(a.runKey == b.runKey);
	CHECK(a.firstTime == b.firstTime);
	CHECK(a.firstPts == b.firstPts);
	CHECK(a.packetCount == 3);
	CHECK(b.packetCount == 4);
	CHECK_FALSE(a == b);
	// The run key tells codecs and configurations apart.
	const CodecConfig config{1, 2, 3};
	CHECK(tapeloop::runKeyOf(VideoCodec::H264, nullptr) != tapeloop::runKeyOf(VideoCodec::Hevc, nullptr));
	CHECK(tapeloop::runKeyOf(VideoCodec::H264, nullptr) != tapeloop::runKeyOf(VideoCodec::H264, &config));
}

TEST_CASE("a segment header names its broadcast, sequence and source")
{
	tapeloop::SegmentHeader header;
	header.broadcast = {9, 8, 7};
	header.sequence = 12;
	header.sourceKey = "0d6a8f2c-uuid";
	header.sourceName = "Cámara tribuna";
	const std::vector<uint8_t> bytes = tapeloop::encodeSegmentHeader(header);
	REQUIRE(bytes.size() == tapeloop::kReplayAlignment);
	const std::optional<tapeloop::SegmentHeader> read = tapeloop::decodeSegmentHeader(bytes);
	REQUIRE(read);
	CHECK(read->broadcast == header.broadcast);
	CHECK(read->sequence == 12);
	CHECK(read->sourceKey == header.sourceKey);
	CHECK(read->sourceName == header.sourceName);
	for (size_t at = 0; at < 64 + header.sourceKey.size() + header.sourceName.size(); ++at) {
		std::vector<uint8_t> damaged = bytes;
		damaged[at] ^= 0x01;
		CAPTURE(at);
		CHECK_FALSE(tapeloop::decodeSegmentHeader(damaged));
	}
	header.sourceName.assign(5000, 'x');
	CHECK_THROWS_AS(tapeloop::encodeSegmentHeader(header), std::length_error);
}

TEST_CASE("a manifest gives back its replay index and tags")
{
	const ReplayIndex index = twoSources();
	const std::vector<std::string> tags = {"goal", "Gol de visita"};
	const std::vector<uint8_t> file = tapeloop::encodeManifest(index, tags);
	const std::optional<ReplayIndex> read = tapeloop::decodeManifest(file);
	REQUIRE(read);
	requireSame(*read, index);
	CHECK(tapeloop::decodeTags(file) == tags);
	// Two runs of the first source, one of the second.
	CHECK(read->sources[0].runs.size() == 2);
	CHECK(read->sources[0].gops[2].run == 1);
	CHECK(read->sources[1].runs.size() == 1);
}

TEST_CASE("a manifest cut short or damaged where it is checked is refused")
{
	const ReplayIndex index = twoSources();
	const std::vector<uint8_t> file = tapeloop::encodeManifest(index, {});
	for (size_t size = 0; size < file.size(); size += 97) {
		CHECK_FALSE(tapeloop::decodeManifest(std::span<const uint8_t>(file).first(size)));
	}
	const auto flipFails = [&](size_t at) {
		std::vector<uint8_t> damaged = file;
		damaged[at] ^= 0x04;
		return !tapeloop::decodeManifest(damaged).has_value();
	};
	for (size_t at = 0; at < 64; ++at) {
		CAPTURE(at);
		CHECK(flipFails(at));
	}
	for (size_t at = tapeloop::kManifestIndexOffset; at < file.size(); at += 5) {
		CAPTURE(at);
		CHECK(flipFails(at));
	}
	// The padding after the header and the tag slots are not part of the index.
	CHECK_FALSE(flipFails(100));
	CHECK_FALSE(flipFails(tapeloop::kTagSlotA + 40));
	// Something longer than the manifest, as a file that grew, is refused too.
	std::vector<uint8_t> longer = file;
	longer.push_back(0);
	CHECK_FALSE(tapeloop::decodeManifest(longer));
}

TEST_CASE("a manifest whose frame lengths or frame times cannot be counted with is refused")
{
	const auto decodes = [](const ReplayIndex &index) {
		return tapeloop::decodeManifest(tapeloop::encodeManifest(index, {})).has_value();
	};
	ReplayIndex index = twoSources();
	REQUIRE(decodes(index));
	// The longest frame a 32-bit frame rate gives.
	const Nanoseconds longest = std::chrono::seconds{std::numeric_limits<int32_t>::max()};
	index.sources[0].runs[1].frameDuration = longest;
	CHECK(decodes(index));
	for (const Nanoseconds duration :
	     {longest + Nanoseconds{1}, Nanoseconds::max(), Nanoseconds{0}, Nanoseconds{-1}}) {
		CAPTURE(duration.count());
		index.sources[0].runs[1].frameDuration = duration;
		CHECK_FALSE(decodes(index));
	}

	// The span from the first frame to the last must fit in a signed 64-bit count.
	index = twoSources();
	StoredSource &source = index.sources[1];
	source.frameTimes.front() = Nanoseconds{-5'000'000'000'000'000'000};
	source.frameTimes.back() = Nanoseconds{4'000'000'000'000'000'000};
	source.out = source.frameTimes.back();
	CHECK(decodes(index));
	source.frameTimes.front() = Nanoseconds{-6'000'000'000'000'000'000};
	CHECK_FALSE(decodes(index));
	source.frameTimes.front() = Nanoseconds::min();
	source.frameTimes.back() = Nanoseconds::max();
	source.out = source.frameTimes.back();
	CHECK_FALSE(decodes(index));
}

TEST_CASE("a manifest whose index reads part of its blob twice, or leaves part out, is refused")
{
	// The blob holds each source's key and name, then the configs of its runs. Each edit
	// below has its CRCs computed again and decodes if the blob may be read in any order:
	// a small file could then decode into gigabytes.
	const std::vector<uint8_t> manifest = tapeloop::encodeManifest(twoSources(), {});
	const std::vector<uint8_t> written = indexPayloadOf(manifest);
	REQUIRE(tapeloop::decodeManifest(withIndexPayload(manifest, written)));
	const uint64_t blobSize = getLe(written, 16, 4);
	const size_t blobAt = written.size() - blobSize;
	// A 40-byte head, then 48 bytes for each source and 32 for each run.
	const size_t sourceA = 40;
	const size_t sourceB = sourceA + 48;
	const size_t firstRun = sourceB + 48;
	const size_t lastRun = firstRun + 2 * 32;
	// The first and the last run have the same config, the last one at the end of the blob.
	const uint64_t configSize = getLe(written, lastRun + 24, 4);
	REQUIRE(getLe(written, firstRun + 24, 4) == configSize);
	REQUIRE(getLe(written, lastRun + 20, 4) + configSize == blobSize);

	SECTION("two runs on the same config bytes")
	{
		std::vector<uint8_t> payload = written;
		putLe(payload, lastRun + 20, 4, getLe(written, firstRun + 20, 4));
		putLe(payload, 16, 4, blobSize - configSize);
		payload.resize(payload.size() - configSize);
		CHECK_FALSE(tapeloop::decodeManifest(withIndexPayload(manifest, payload)));
	}
	SECTION("a source's key and name on another source's")
	{
		// Both sources have keys and names of the same sizes.
		REQUIRE(getLe(written, sourceA + 36, 4) == getLe(written, sourceB + 36, 4));
		const uint64_t keyB = getLe(written, sourceB + 32, 4);
		const uint64_t stringsB = getLe(written, sourceB + 36, 2) + getLe(written, sourceB + 38, 2);
		std::vector<uint8_t> payload = written;
		putLe(payload, sourceB + 32, 4, getLe(written, sourceA + 32, 4));
		putLe(payload, lastRun + 20, 4, getLe(written, lastRun + 20, 4) - stringsB);
		putLe(payload, 16, 4, blobSize - stringsB);
		const auto from = payload.begin() + static_cast<std::ptrdiff_t>(blobAt + keyB);
		payload.erase(from, from + static_cast<std::ptrdiff_t>(stringsB));
		CHECK_FALSE(tapeloop::decodeManifest(withIndexPayload(manifest, payload)));
	}
	SECTION("a byte between a source's name and its first config")
	{
		const uint64_t gapAt = getLe(written, firstRun + 20, 4);
		std::vector<uint8_t> payload = written;
		// Everything from the first run's config on moves one byte further.
		for (const size_t field : {firstRun + 20, firstRun + 32 + 20, sourceB + 32, lastRun + 20}) {
			putLe(payload, field, 4, getLe(written, field, 4) + 1);
		}
		putLe(payload, 16, 4, blobSize + 1);
		payload.insert(payload.begin() + static_cast<std::ptrdiff_t>(blobAt + gapAt), 0);
		CHECK_FALSE(tapeloop::decodeManifest(withIndexPayload(manifest, payload)));
	}
	SECTION("a byte after the last config")
	{
		std::vector<uint8_t> payload = written;
		payload.push_back(0);
		putLe(payload, 16, 4, blobSize + 1);
		CHECK_FALSE(tapeloop::decodeManifest(withIndexPayload(manifest, payload)));
	}
}

TEST_CASE("a manifest that lists a byte of a segment in two GOPs is refused")
{
	// twoSources puts the GOPs of both sources at the same places of segment 0, which are
	// different chunks: each source has segments of its own.
	const auto decodes = [](const ReplayIndex &index) {
		return tapeloop::decodeManifest(tapeloop::encodeManifest(index, {})).has_value();
	};
	ReplayIndex index = twoSources();
	REQUIRE(decodes(index));

	SECTION("two sources with one key")
	{
		index.sources[1].key = "a";
		CHECK_FALSE(decodes(index));
		// In another segment of that source they are other chunks.
		for (StoredGop &gop : index.sources[1].gops) {
			gop.segment = 1;
		}
		CHECK(decodes(index));
	}
	SECTION("two keys that make one file name")
	{
		index.sources[0].key = "cam:1";
		index.sources[1].key = "cam/1";
		CHECK_FALSE(decodes(index));
	}
	SECTION("one source with a chunk twice")
	{
		// A source's GOPs need not lie in the order of their places: a later capture
		// that reaches further back appends its older GOPs after newer ones.
		std::vector<StoredGop> &gops = index.sources[0].gops;
		std::swap(gops[0].offset, gops[1].offset);
		CHECK(decodes(index));
		gops[2].offset = gops[0].offset;
		CHECK_FALSE(decodes(index));
	}
	SECTION("a chunk that runs into the next")
	{
		std::vector<StoredGop> &gops = index.sources[0].gops;
		REQUIRE(gops[1].offset == gops[0].offset + 4096);
		gops[0].size = 4096;
		CHECK(decodes(index));
		gops[0].size = 4097;
		CHECK_FALSE(decodes(index));
	}
	SECTION("a chunk that runs into a later one past a chunk of another segment")
	{
		std::vector<StoredGop> &gops = index.sources[0].gops;
		REQUIRE(gops[1].offset == 8192);
		REQUIRE(gops[2].offset == 12288);
		gops[0].size = 8192;
		gops[1].segment = 1;
		CHECK(decodes(index));
		// The chunk of segment 1 lies between them by offset and must not hide the overlap.
		gops[0].size = 8193;
		CHECK_FALSE(decodes(index));
	}
}

TEST_CASE("a manifest gives back which of its GOPs have audio")
{
	const ReplayIndex index = withAudio(twoSources());
	const std::vector<uint8_t> manifest = tapeloop::encodeManifest(index, {});
	const std::optional<ReplayIndex> read = tapeloop::decodeManifest(manifest);
	REQUIRE(read);
	requireSame(*read, index);
	// The chunk of the audio starts at the next aligned offset after that of the GOP.
	StoredGop gop;
	gop.offset = 8192;
	gop.size = 4096;
	CHECK(tapeloop::audioOffsetOf(gop) == 12288);
	gop.size = 4097;
	CHECK(tapeloop::audioOffsetOf(gop) == 16384);

	ReplayIndex silent = index;
	for (StoredGop &stored : silent.sources[0].gops) {
		stored.audioSize = 0;
		stored.audioHeaderCrc = 0;
	}
	std::vector<uint8_t> payload = indexPayloadOf(manifest);
	const std::vector<uint8_t> without = indexPayloadOf(tapeloop::encodeManifest(silent, {}));
	// The GOP entries come after the head, two sources and three runs.
	const size_t gopsAt = 40 + 2 * 48 + 3 * 32;
	CHECK(getLe(payload, 20, 4) == 1);
	CHECK(getLe(without, 20, 4) == 0);
	CHECK(getLe(payload, gopsAt + 32, 4) == 500);
	CHECK(getLe(payload, gopsAt + 36, 4) == 0xCAFE0001);
	CHECK(getLe(payload, gopsAt + 40 + 32, 8) == 0);
	CHECK(getLe(payload, gopsAt + 2 * 40 + 32, 4) == 8192);

	// The entries say which GOPs have audio, whatever the head says.
	putLe(payload, 20, 4, 0);
	const std::optional<ReplayIndex> unflagged = tapeloop::decodeManifest(withIndexPayload(manifest, payload));
	REQUIRE(unflagged);
	requireSame(*unflagged, index);

	// Nothing else tells a replay with audio from the same one without, so a reader that does
	// not know of it finds what it knows where it was.
	for (const size_t entry : {gopsAt, gopsAt + 2 * 40}) {
		putLe(payload, entry + 32, 8, 0);
	}
	CHECK(payload == without);

	// A GOP whose chunk of audio has no size has none, whatever its CRC.
	putLe(payload, 20, 4, 0xFFFFFFFF);
	putLe(payload, gopsAt + 36, 4, 0xCAFE0001);
	const std::optional<ReplayIndex> none = tapeloop::decodeManifest(withIndexPayload(manifest, payload));
	REQUIRE(none);
	requireSame(*none, silent);
}

TEST_CASE("replays are written as version 1.1 and those of 1.0 are read")
{
	const std::vector<uint8_t> segment = tapeloop::encodeSegmentHeader({});
	CHECK(getLe(segment, 8, 2) == 1);
	CHECK(getLe(segment, 10, 2) == 1);
	for (const ReplayIndex &index : {twoSources(), withAudio(twoSources())}) {
		std::vector<uint8_t> manifest = tapeloop::encodeManifest(index, {});
		const size_t footerAt = manifest.size() - tapeloop::kManifestFooterSize;
		for (const size_t at : {size_t{0}, footerAt}) {
			CHECK(getLe(manifest, at + 8, 2) == 1);
			CHECK(getLe(manifest, at + 10, 2) == 1);
		}
		for (const uint64_t minor : {uint64_t{0}, uint64_t{2}}) {
			for (const size_t at : {size_t{0}, footerAt}) {
				putLe(manifest, at + 10, 2, minor);
				putLe(manifest, at + 60, 4,
				      tapeloop::crc32c(std::span<const uint8_t>(manifest).subspan(at, 60)));
			}
			const std::optional<ReplayIndex> read = tapeloop::decodeManifest(manifest);
			REQUIRE(read);
			requireSame(*read, index);
		}
	}
}

TEST_CASE("a manifest whose audio cannot be where it says is refused")
{
	const auto decodes = [](const ReplayIndex &index) {
		return tapeloop::decodeManifest(tapeloop::encodeManifest(index, {})).has_value();
	};
	ReplayIndex index = withAudio(twoSources());
	REQUIRE(decodes(index));
	std::vector<StoredGop> &gops = index.sources[0].gops;

	SECTION("less than a header")
	{
		gops[0].audioSize = 32;
		CHECK(decodes(index));
		gops[0].audioSize = 31;
		CHECK_FALSE(decodes(index));
		gops[0].audioSize = 1;
		CHECK_FALSE(decodes(index));
	}
	SECTION("past the last offset there is")
	{
		constexpr uint64_t kLastBlock = std::numeric_limits<uint64_t>::max() - 4095;
		gops[0].offset = kLastBlock - 4096;
		gops[0].audioSize = 4095;
		CHECK(decodes(index));
		gops[0].audioSize = 4096;
		CHECK_FALSE(decodes(index));
		// It would start at 0, right after a GOP that ends where offsets do.
		gops[0].offset = kLastBlock;
		gops[0].audioSize = 500;
		CHECK_FALSE(decodes(index));
		// Sizes of GOPs that wrap around by themselves and with their padding.
		gops[0].offset = 4096;
		for (const uint64_t size : {kLastBlock - 4096, kLastBlock, kLastBlock + 4095}) {
			gops[0].size = size;
			CHECK_FALSE(decodes(index));
		}
	}
	SECTION("on the next GOP")
	{
		REQUIRE(tapeloop::audioOffsetOf(gops[0]) + 2 * 4096 == gops[1].offset);
		gops[0].audioSize = 2 * 4096;
		CHECK(decodes(index));
		gops[0].audioSize = 2 * 4096 + 1;
		CHECK_FALSE(decodes(index));
		// In another segment it is not in the way.
		gops[1].segment = 1;
		CHECK(decodes(index));
	}
	SECTION("on a GOP of another source")
	{
		gops[0].audioSize = 0;
		StoredGop &other = index.sources[1].gops[0];
		other.offset = gops[0].offset + 4096;
		index.sources[1].gops[1].segment = 1;
		index.sources[1].gops[2].segment = 1;
		REQUIRE(tapeloop::audioOffsetOf(other) + 4096 == gops[1].offset);
		other.audioSize = 4097;
		CHECK(decodes(index));
		// With one key both read one file.
		index.sources[1].key = index.sources[0].key;
		CHECK_FALSE(decodes(index));
		other.audioSize = 4096;
		CHECK(decodes(index));
	}
}

TEST_CASE("a self-contained replay holds its audio before its index")
{
	const Gops gops = makeGops(2, VideoCodec::H264, nullptr);
	std::vector<uint8_t> file(tapeloop::kManifestIndexOffset, 0);
	std::vector<ChunkPlace> places;
	for (const auto &gop : gops) {
		places.push_back(tapeloop::appendGopChunk(file, 0, *gop));
		file.resize(file.size() + 2 * tapeloop::kReplayAlignment);
	}
	ReplayIndex index;
	index.sources.push_back(sourceOf("a", gops, places));
	index.start = index.sources[0].in;
	index.end = index.sources[0].out;
	for (StoredGop &gop : index.sources[0].gops) {
		gop.segment = tapeloop::kOwnFile;
		gop.audioSize = 2 * tapeloop::kReplayAlignment;
		gop.audioHeaderCrc = 7;
	}
	const auto decode = [&] {
		std::vector<uint8_t> bytes = file;
		const std::vector<uint8_t> head = tapeloop::encodeManifestHead(index, {});
		std::copy(head.begin(), head.end(), bytes.begin());
		const std::vector<uint8_t> tail = tapeloop::encodeManifestTail(index, file.size());
		bytes.insert(bytes.end(), tail.begin(), tail.end());
		return tapeloop::decodeManifest(bytes);
	};
	const std::optional<ReplayIndex> read = decode();
	REQUIRE(read);
	requireSame(*read, index);
	index.sources[0].gops[1].audioSize += 1;
	CHECK_FALSE(decode());
	index.sources[0].gops[1].audioSize = 0;
	CHECK(decode());
	index.sources[0].gops[0].audioSize += 1;
	CHECK_FALSE(decode());
}

TEST_CASE("a self-contained replay that lists one of its chunks in two GOPs is refused")
{
	const Gops gops = makeGops(2, VideoCodec::H264, nullptr);
	std::vector<uint8_t> chunks(tapeloop::kManifestIndexOffset, 0);
	const auto append = [&] {
		std::vector<ChunkPlace> places;
		for (const auto &gop : gops) {
			places.push_back(tapeloop::appendGopChunk(chunks, 0, *gop));
		}
		return places;
	};
	const auto decodes = [&](ReplayIndex index) {
		for (StoredSource &source : index.sources) {
			for (StoredGop &gop : source.gops) {
				gop.segment = tapeloop::kOwnFile;
			}
		}
		std::vector<uint8_t> file = chunks;
		const std::vector<uint8_t> head = tapeloop::encodeManifestHead(index, {});
		std::copy(head.begin(), head.end(), file.begin());
		const std::vector<uint8_t> tail = tapeloop::encodeManifestTail(index, file.size());
		file.insert(file.end(), tail.begin(), tail.end());
		return tapeloop::decodeManifest(file).has_value();
	};
	const std::vector<ChunkPlace> places = append();
	ReplayIndex index;
	index.sources.push_back(sourceOf("a", gops, places));
	index.start = index.sources[0].in;
	index.end = index.sources[0].out;
	REQUIRE(decodes(index));

	// Whatever their keys, the sources of a self-contained replay read its one file.
	index.sources.push_back(sourceOf("b", gops, places));
	CHECK_FALSE(decodes(index));
	index.sources[1] = sourceOf("b", gops, append());
	CHECK(decodes(index));
}

TEST_CASE("a self-contained replay holds its GOP chunks between its tag slots and its index")
{
	const auto config = std::make_shared<const CodecConfig>(CodecConfig{0, 0, 0, 1, 0x67, 0x42});
	Gops gops = makeGops(2, VideoCodec::H264, config);
	const Gops hevc = makeGops(1, VideoCodec::Hevc, nullptr, 10);
	gops.insert(gops.end(), hevc.begin(), hevc.end());
	std::vector<uint8_t> file(tapeloop::kManifestIndexOffset, 0);
	std::vector<ChunkPlace> places;
	for (const auto &gop : gops) {
		places.push_back(tapeloop::appendGopChunk(file, 0, *gop));
	}
	ReplayIndex index;
	index.id = {9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 1, 2, 3, 4, 5, 6};
	index.sources.push_back(sourceOf("a", gops, places));
	for (StoredGop &gop : index.sources[0].gops) {
		gop.segment = tapeloop::kOwnFile;
	}
	index.start = index.sources[0].in;
	index.end = index.sources[0].out;
	REQUIRE(tapeloop::selfContained(index));
	CHECK_THROWS_AS(tapeloop::encodeManifest(index, {}), std::invalid_argument);

	const std::vector<std::string> tags = {"save"};
	const std::vector<uint8_t> head = tapeloop::encodeManifestHead(index, tags);
	REQUIRE(head.size() == tapeloop::kManifestIndexOffset);
	std::copy(head.begin(), head.end(), file.begin());
	const uint64_t indexOffset = file.size();
	const std::vector<uint8_t> tail = tapeloop::encodeManifestTail(index, indexOffset);
	file.insert(file.end(), tail.begin(), tail.end());

	const std::optional<ReplayIndex> read = tapeloop::decodeManifest(file);
	REQUIRE(read);
	requireSame(*read, index);
	CHECK(tapeloop::selfContained(*read));
	CHECK(tapeloop::decodeTags(file) == tags);
	for (size_t g = 0; g < gops.size(); ++g) {
		const StoredGop &stored = read->sources[0].gops[g];
		const auto chunk = std::span<const uint8_t>(file).subspan(stored.offset, stored.size);
		const auto gop = tapeloop::decodeGopChunk(chunk, stored.headerCrc, read->sources[0].runs[stored.run]);
		REQUIRE(gop);
		requireSame(*gop, *gops[g]);
	}

	// Its index is found from its footer, without reading the GOPs.
	const std::span<const uint8_t> footer = std::span<const uint8_t>(file).last(tapeloop::kManifestFooterSize);
	const std::optional<tapeloop::IndexPlace> place = tapeloop::decodeManifestFooter(footer, file.size());
	REQUIRE(place);
	CHECK(place->offset == indexOffset);
	CHECK(tapeloop::decodeManifest(std::span<const uint8_t>(file).first(tapeloop::kManifestIndexOffset),
				       std::span<const uint8_t>(file).subspan(place->offset, place->size), footer,
				       file.size()));
	CHECK_FALSE(tapeloop::decodeManifestFooter(footer, file.size() + 1));
	CHECK_FALSE(tapeloop::decodeManifest(std::span<const uint8_t>(file).first(tapeloop::kManifestIndexOffset),
					     std::span<const uint8_t>(file).subspan(place->offset, place->size - 1),
					     footer, file.size()));
}

TEST_CASE("a replay is self-contained or uses segments, never both")
{
	const auto config = std::make_shared<const CodecConfig>(CodecConfig{0, 0, 0, 1, 0x67, 0x42});
	const Gops gops = makeGops(2, VideoCodec::H264, config);
	std::vector<uint8_t> file(tapeloop::kManifestIndexOffset, 0);
	std::vector<ChunkPlace> places;
	for (const auto &gop : gops) {
		places.push_back(tapeloop::appendGopChunk(file, 0, *gop));
	}
	ReplayIndex index;
	index.sources.push_back(sourceOf("a", gops, places));
	index.start = index.sources[0].in;
	index.end = index.sources[0].out;
	// The head says which, from the index it is encoded with, and the tail holds the
	// index itself.
	const auto join = [&](const ReplayIndex &headOf, const ReplayIndex &tailOf, uint64_t indexOffset) {
		std::vector<uint8_t> bytes = file;
		const std::vector<uint8_t> head = tapeloop::encodeManifestHead(headOf, {});
		std::copy(head.begin(), head.end(), bytes.begin());
		bytes.resize(indexOffset);
		const std::vector<uint8_t> tail = tapeloop::encodeManifestTail(tailOf, indexOffset);
		bytes.insert(bytes.end(), tail.begin(), tail.end());
		return bytes;
	};
	const auto build = [&](const ReplayIndex &written, uint64_t indexOffset) {
		return join(written, written, indexOffset);
	};

	// A manifest, which refers to segments, has its index right after its tag slots.
	CHECK(tapeloop::decodeManifest(build(index, tapeloop::kManifestIndexOffset)));
	CHECK_FALSE(tapeloop::decodeManifest(build(index, file.size())));
	// Its index names segments only.
	ReplayIndex mixed = index;
	mixed.sources[0].gops[1].segment = tapeloop::kOwnFile;
	CHECK_FALSE(tapeloop::decodeManifest(join(index, mixed, tapeloop::kManifestIndexOffset)));

	index.sources[0].gops[1].segment = tapeloop::kOwnFile;
	CHECK_THROWS_AS(tapeloop::encodeManifestHead(index, {}), std::invalid_argument);
	index.sources[0].gops[0].segment = tapeloop::kOwnFile;
	CHECK(tapeloop::decodeManifest(build(index, file.size())));
	// A self-contained replay never sends a read to a segment.
	mixed = index;
	mixed.sources[0].gops[1].segment = 0;
	CHECK_FALSE(tapeloop::decodeManifest(join(index, mixed, file.size())));
	// Its own GOPs must lie between the tag slots and the index.
	CHECK_FALSE(tapeloop::decodeManifest(build(index, tapeloop::kManifestIndexOffset)));
	index.sources[0].gops[1].offset = file.size();
	CHECK_FALSE(tapeloop::decodeManifest(build(index, file.size())));
	index.sources[0].gops[1].offset = 0;
	CHECK_FALSE(tapeloop::decodeManifest(build(index, file.size())));
	CHECK_THROWS_AS(tapeloop::encodeManifestTail(index, file.size() + 1), std::invalid_argument);
	CHECK_THROWS_AS(tapeloop::encodeManifestTail(index, 4096), std::invalid_argument);
}

TEST_CASE("a replay with a header flag this version does not know is refused")
{
	// Rewrites the flags and reseals the header, so only the flags are wrong.
	const auto withFlags = [](std::vector<uint8_t> file, uint32_t flags) {
		REQUIRE(file.size() >= tapeloop::kManifestIndexOffset);
		const auto put = [&](size_t at, uint32_t value) {
			for (size_t i = 0; i < 4; ++i) {
				file[at + i] = static_cast<uint8_t>(value >> (8 * i));
			}
		};
		put(16, flags);
		put(60, tapeloop::crc32c(std::span<const uint8_t>(file).first(60)));
		return file;
	};
	const std::vector<uint8_t> manifest = tapeloop::encodeManifest(twoSources(), {});
	CHECK(tapeloop::decodeManifest(withFlags(manifest, 1)));
	CHECK_FALSE(tapeloop::decodeManifest(withFlags(manifest, 1 | 2)));
	CHECK_FALSE(tapeloop::decodeManifest(withFlags(manifest, 1 | 0x8000'0000)));

	const auto config = std::make_shared<const CodecConfig>(CodecConfig{0, 0, 0, 1, 0x67, 0x42});
	const Gops gops = makeGops(2, VideoCodec::H264, config);
	std::vector<uint8_t> own(tapeloop::kManifestIndexOffset, 0);
	std::vector<ChunkPlace> places;
	for (const auto &gop : gops) {
		places.push_back(tapeloop::appendGopChunk(own, 0, *gop));
	}
	ReplayIndex index;
	index.sources.push_back(sourceOf("a", gops, places));
	for (StoredGop &gop : index.sources[0].gops) {
		gop.segment = tapeloop::kOwnFile;
	}
	index.start = index.sources[0].in;
	index.end = index.sources[0].out;
	const std::vector<uint8_t> head = tapeloop::encodeManifestHead(index, {});
	std::copy(head.begin(), head.end(), own.begin());
	const std::vector<uint8_t> tail = tapeloop::encodeManifestTail(index, own.size());
	own.insert(own.end(), tail.begin(), tail.end());
	CHECK(tapeloop::decodeManifest(withFlags(own, 0)));
	CHECK_FALSE(tapeloop::decodeManifest(withFlags(own, 2)));
	CHECK_FALSE(tapeloop::decodeManifest(withFlags(own, 0x8000'0000)));
}

TEST_CASE("a tag edit goes to the older slot, and a torn edit leaves the previous tags")
{
	const std::vector<std::string> before = {"goal"};
	std::vector<uint8_t> file = tapeloop::encodeManifest(twoSources(), before);
	const auto head = [&] {
		return std::span<const uint8_t>(file).first(tapeloop::kManifestIndexOffset);
	};

	tapeloop::TagWrite write = tapeloop::nextTagWrite(head());
	CHECK(write.offset == tapeloop::kTagSlotB);
	CHECK(write.generation == 2);
	const std::vector<std::string> after = {"goal", "foul"};
	std::vector<uint8_t> slot = tapeloop::encodeTagSlot(after, write.generation);
	std::copy(slot.begin(), slot.end(), file.begin() + static_cast<ptrdiff_t>(write.offset));
	CHECK(tapeloop::decodeTags(head()) == after);
	CHECK(tapeloop::decodeManifest(file));

	write = tapeloop::nextTagWrite(head());
	CHECK(write.offset == tapeloop::kTagSlotA);
	CHECK(write.generation == 3);
	// Half of the next edit reaches the disk: the slot fails its check, and the tags of
	// the other slot stand.
	const std::vector<std::string> third = {"save"};
	slot = tapeloop::encodeTagSlot(third, write.generation);
	std::copy(slot.begin(), slot.begin() + 20, file.begin() + static_cast<ptrdiff_t>(write.offset));
	CHECK(tapeloop::decodeTags(head()) == after);
	// The torn slot is the one written next.
	CHECK(tapeloop::nextTagWrite(head()).offset == tapeloop::kTagSlotA);

	const std::vector<std::string> tooMany(400, std::string(20, 't'));
	CHECK_THROWS_AS(tapeloop::encodeTagSlot(tooMany, 1), std::length_error);
}

TEST_CASE("a tag edit goes to a slot that does not decode before one at generation 0")
{
	std::vector<uint8_t> file = tapeloop::encodeManifest(twoSources(), std::vector<std::string>{"goal"});
	const auto head = [&] {
		return std::span<const uint8_t>(file).first(tapeloop::kManifestIndexOffset);
	};
	const auto put = [&](uint64_t offset, const std::vector<uint8_t> &bytes, size_t count) {
		std::copy(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(count),
			  file.begin() + static_cast<std::ptrdiff_t>(offset));
	};
	const std::vector<uint8_t> damaged(64, 0xEE);

	// Only a crafted file has a slot at generation 0, here B, the only intact one.
	const std::vector<std::string> before = {"foul"};
	const std::vector<uint8_t> zero = tapeloop::encodeTagSlot(before, 0);
	put(tapeloop::kTagSlotA, damaged, damaged.size());
	put(tapeloop::kTagSlotB, zero, zero.size());
	REQUIRE(tapeloop::decodeTags(head()) == before);
	const tapeloop::TagWrite write = tapeloop::nextTagWrite(head());
	CHECK(write.offset == tapeloop::kTagSlotA);
	CHECK(write.generation == 1);
	CHECK_FALSE(write.then);

	const std::vector<std::string> after = {"save"};
	const std::vector<uint8_t> slot = tapeloop::encodeTagSlot(after, write.generation);
	put(write.offset, slot, 20);
	CHECK(tapeloop::decodeTags(head()) == before);
	put(write.offset, slot, slot.size());
	CHECK(tapeloop::decodeTags(head()) == after);

	put(tapeloop::kTagSlotA, zero, zero.size());
	put(tapeloop::kTagSlotB, damaged, damaged.size());
	CHECK(tapeloop::nextTagWrite(head()).offset == tapeloop::kTagSlotB);
}

TEST_CASE("a tag edit past the last generation starts both slots over, the older first")
{
	constexpr uint64_t kLast = std::numeric_limits<uint64_t>::max();
	std::vector<uint8_t> file = tapeloop::encodeManifest(twoSources(), std::vector<std::string>{"goal"});
	const auto head = [&] {
		return std::span<const uint8_t>(file).first(tapeloop::kManifestIndexOffset);
	};
	const auto put = [&](uint64_t offset, const std::vector<uint8_t> &slot, size_t count) {
		std::copy(slot.begin(), slot.begin() + static_cast<std::ptrdiff_t>(count),
			  file.begin() + static_cast<std::ptrdiff_t>(offset));
	};

	const std::vector<std::string> before = {"foul"};
	put(tapeloop::kTagSlotB, tapeloop::encodeTagSlot(before, kLast), tapeloop::kTagSlotSize);
	REQUIRE(tapeloop::decodeTags(head()) == before);
	const tapeloop::TagWrite write = tapeloop::nextTagWrite(head());
	CHECK(write.offset == tapeloop::kTagSlotA);
	CHECK(write.generation == 1);
	REQUIRE(write.then);
	CHECK(*write.then == tapeloop::kTagSlotB);

	// Only the first write reaches the disk, and the newer slot keeps the previous tags.
	// Then half of the second does, and the first slot has the new tags.
	const std::vector<std::string> after = {"save"};
	const std::vector<uint8_t> slot = tapeloop::encodeTagSlot(after, write.generation);
	put(write.offset, slot, slot.size());
	CHECK(tapeloop::decodeTags(head()) == before);
	put(*write.then, slot, 20);
	CHECK(tapeloop::decodeTags(head()) == after);
	put(*write.then, slot, slot.size());
	CHECK(tapeloop::decodeTags(head()) == after);
	CHECK(tapeloop::decodeManifest(file));
	const tapeloop::TagWrite next = tapeloop::nextTagWrite(head());
	CHECK(next.offset == tapeloop::kTagSlotB);
	CHECK(next.generation == 2);
	CHECK_FALSE(next.then);

	// With both slots at the last generation, B is the older one, as on any tie.
	const std::vector<uint8_t> last = tapeloop::encodeTagSlot(before, kLast);
	put(tapeloop::kTagSlotA, last, last.size());
	put(tapeloop::kTagSlotB, last, last.size());
	const tapeloop::TagWrite tie = tapeloop::nextTagWrite(head());
	CHECK(tie.offset == tapeloop::kTagSlotB);
	CHECK(tie.generation == 1);
	REQUIRE(tie.then);
	CHECK(*tie.then == tapeloop::kTagSlotA);
}

TEST_CASE("tags fit a slot exactly when they can be encoded")
{
	// A slot has 4096 bytes: a 32-byte head, then 8 bytes and the name per tag.
	const std::vector<std::string> fits{std::string(4056, 'a')};
	const std::vector<std::string> over{std::string(4057, 'a')};
	CHECK(tapeloop::tagsFit(fits));
	CHECK_NOTHROW(tapeloop::encodeTagSlot(fits, 1));
	CHECK_FALSE(tapeloop::tagsFit(over));
	CHECK_THROWS_AS(tapeloop::encodeTagSlot(over, 1), std::length_error);
	const std::vector<std::string> many(4064 / 9, "x");
	CHECK(tapeloop::tagsFit(many));
	std::vector<std::string> more = many;
	more.emplace_back("x");
	CHECK_FALSE(tapeloop::tagsFit(more));
	CHECK_THROWS_AS(tapeloop::encodeTagSlot(more, 1), std::length_error);
	CHECK(tapeloop::tagsFit({}));
}

TEST_CASE("a stored source locates frames as a clip does")
{
	const StoredSource source = twoSources().sources[1];
	// GOPs of five frames; the clip starts at the second frame.
	const tapeloop::FrameLocation first = tapeloop::locate(source, Nanoseconds{0});
	CHECK(first.gop == 0);
	CHECK(first.packet == 1);
	const tapeloop::FrameLocation middle = tapeloop::locate(source, source.frameTimes[7] + Nanoseconds{1});
	CHECK(middle.gop == 1);
	CHECK(middle.packet == 2);
	const tapeloop::FrameLocation last = tapeloop::locate(source, source.out + Nanoseconds{1'000'000'000});
	CHECK(last.gop == 2);
	CHECK(last.packet == 4);
	CHECK(tapeloop::firstFrameOf(source, 2) == 10);
}
