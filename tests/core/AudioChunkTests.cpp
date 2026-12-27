// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioRing.hpp"
#include "core/AudioSlice.hpp"
#include "core/Crc32c.hpp"
#include "core/ReplayFormat.hpp"

#include "FakeAudioEncoder.hpp"
#include "StoredReplays.hpp"
#include "SyntheticEncoder.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

using tapeloop::AudioBlock;
using tapeloop::AudioCodec;
using tapeloop::AudioEncodeStatus;
using tapeloop::AudioFormat;
using tapeloop::AudioRing;
using tapeloop::AudioRun;
using tapeloop::AudioSlice;
using tapeloop::ChunkPlace;
using tapeloop::EncodedAudioPacket;
using tapeloop::Gop;
using tapeloop::GopBuilder;
using tapeloop::GopKey;
using tapeloop::Nanoseconds;
using tapeloop::Rational;
using tapeloop::sliceAudio;
using tapeloop::test::encodeSilence;
using tapeloop::test::FakeAudioEncoder;
using tapeloop::test::RingSink;
using tapeloop::test::sameAudio;
using tapeloop::test::SyntheticEncoder;

using namespace std::chrono_literals;

namespace {

using Blocks = std::vector<std::shared_ptr<const AudioBlock>>;

constexpr AudioFormat kStereo{48000, 2, 2};
constexpr Nanoseconds kStart{5'000'000'000};
constexpr int64_t kPacket = FakeAudioEncoder::kPacketSamples;

GopKey keyAt(Nanoseconds firstTime)
{
	return {0x89ABCDEF, -3, firstTime, 60};
}

std::shared_ptr<const AudioRun> runAt(Nanoseconds start, const AudioFormat &format = kStereo,
				      std::vector<uint8_t> config = {0x11, 0x90, 0x56})
{
	return std::make_shared<const AudioRun>(AudioRun{AudioCodec::AacLc, format, std::move(config), start});
}

struct PacketAt {
	Nanoseconds time{0};
	uint32_t samples = 0;
	bool preroll = false;
};

// Puts a run of these packets in the ring, each with other data and another size.
void record(AudioRing &ring, const std::shared_ptr<const AudioRun> &run, const std::vector<PacketAt> &packets)
{
	ring.startRun(run);
	std::vector<uint8_t> data;
	for (const PacketAt &packet : packets) {
		const auto number = static_cast<uint8_t>(ring.stats().packetCount);
		data.assign(1 + number % 40, number);
		REQUIRE(ring.push({data, packet.time, packet.samples, packet.preroll}));
	}
}

// Packets of 1024 samples, from this many before the start of the run on.
std::vector<PacketAt> wholePackets(const AudioRun &run, int64_t priming, int64_t heard)
{
	std::vector<PacketAt> packets;
	for (int64_t packet = -priming; packet < heard; ++packet) {
		packets.push_back({run.timeOf(packet * kPacket), kPacket, packet < 0});
	}
	return packets;
}

Blocks clipAll(const AudioRing &ring)
{
	return ring.clip(Nanoseconds::min(), Nanoseconds::max());
}

struct Chunk {
	std::vector<uint8_t> bytes;
	ChunkPlace place;
};

Chunk write(const AudioSlice &slice, const GopKey &gop)
{
	Chunk chunk;
	chunk.place = tapeloop::appendAudioChunk(chunk.bytes, 0, gop, slice);
	return chunk;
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

// A chunk with this payload and CRCs that match, so that only what the payload says can be
// wrong.
std::vector<uint8_t> chunkOf(std::span<const uint8_t> payload)
{
	std::vector<uint8_t> chunk(tapeloop::kChunkHeaderSize, 0);
	const std::vector<uint8_t> type = {'A', 'U', 'D', ' '};
	std::copy(type.begin(), type.end(), chunk.begin());
	putLe(chunk, 4, 4, tapeloop::kChunkHeaderSize);
	putLe(chunk, 8, 8, payload.size());
	putLe(chunk, 24, 4, tapeloop::crc32c(payload));
	putLe(chunk, 28, 4, tapeloop::crc32c(std::span<const uint8_t>(chunk).first(28)));
	chunk.insert(chunk.end(), payload.begin(), payload.end());
	return chunk;
}

Blocks decodePayload(std::span<const uint8_t> payload, const GopKey &gop)
{
	const std::vector<uint8_t> chunk = chunkOf(payload);
	return tapeloop::decodeAudioChunk(chunk, static_cast<uint32_t>(getLe(chunk, 28, 4)), gop);
}

// The payload of a chunk of these packets, each with one byte of data.
std::vector<uint8_t> payloadOf(const GopKey &gop, const std::vector<PacketAt> &packets,
			       const std::vector<uint8_t> &config = {0x11, 0x90, 0x56})
{
	std::vector<uint8_t> payload(44, 0);
	putLe(payload, 0, 4, 1);
	putLe(payload, 4, 4, kStereo.sampleRate);
	putLe(payload, 8, 2, kStereo.channels);
	putLe(payload, 10, 2, kStereo.layout);
	putLe(payload, 12, 4, packets.size());
	putLe(payload, 16, 4, config.size());
	putLe(payload, 20, 4, gop.runKey);
	putLe(payload, 24, 8, static_cast<uint64_t>(gop.firstPts));
	putLe(payload, 32, 8, static_cast<uint64_t>(gop.firstTime.count()));
	putLe(payload, 40, 4, gop.packetCount);
	payload.insert(payload.end(), config.begin(), config.end());
	payload.resize((payload.size() + 7) / 8 * 8);
	size_t entry = payload.size();
	payload.resize(entry + 16 * packets.size());
	for (const PacketAt &packet : packets) {
		putLe(payload, entry, 8, static_cast<uint64_t>(packet.time.count()));
		putLe(payload, entry + 8, 4, 1);
		putLe(payload, entry + 12, 2, packet.samples);
		putLe(payload, entry + 14, 2, packet.preroll ? 1 : 0);
		entry += 16;
	}
	payload.resize(payload.size() + packets.size(), 0x5A);
	return payload;
}

} // namespace

TEST_CASE("a chunk of audio gives back the audio of its GOP", "[audio]")
{
	const AudioFormat format =
		GENERATE(AudioFormat{48000, 2, 2}, AudioFormat{44100, 1, 1}, AudioFormat{48000, 8, 8});
	const Rational frame = GENERATE(Rational{1, 60}, Rational{1001, 60000}, Rational{1, 30});
	AudioRing ring;
	RingSink sink(ring);
	// The second run starts before the first one ends, and the third after a gap.
	for (const Nanoseconds start : {kStart, kStart + 2500ms, kStart + 5'123'456'789ns}) {
		FakeAudioEncoder encoder;
		REQUIRE(encoder.start(format, start) == AudioEncodeStatus::Ok);
		ring.startRun(encoder.run());
		REQUIRE(encodeSilence(encoder, format.sampleRate * 5 / 2 + 333, sink) == AudioEncodeStatus::Ok);
		REQUIRE(encoder.finish(sink) == AudioEncodeStatus::Ok);
	}
	REQUIRE(sink.refused == 0);
	const Blocks blocks = clipAll(ring);

	SyntheticEncoder::Config config;
	config.frameTimebase = frame;
	config.keyframeSize = 64;
	config.frameSize = 16;
	config.origin = kStart - 300ms;
	SyntheticEncoder video(config);
	GopBuilder builder(video.frameDuration());
	std::vector<uint8_t> segment(tapeloop::kReplayAlignment, 0);
	size_t heard = 0;
	while (video.timeOf(video.nextFrame()) < kStart + 8s) {
		for (int64_t i = 0; i < config.gopLength; ++i) {
			builder.append(video.next());
		}
		const std::shared_ptr<const Gop> gop = builder.seal();
		const GopKey key = tapeloop::gopKeyOf(*gop);
		const AudioSlice written = sliceAudio(blocks, *gop);
		const size_t before = segment.size();
		const ChunkPlace place = tapeloop::appendAudioChunk(segment, 7, key, written);
		CHECK(place.offset == before);
		CHECK(segment.size() - before == tapeloop::audioChunkSize(written));
		if (written.empty()) {
			CHECK(place.size == 0);
			continue;
		}
		heard += written.packets.size();
		const auto chunk = std::span<const uint8_t>(segment).subspan(place.offset, place.size);
		const Blocks read = tapeloop::decodeAudioChunk(chunk, place.headerCrc, key);
		CHECK(sameAudio(sliceAudio(read, *gop), written));
		// Later times add nothing, since the chunk has no more than was heard there.
		CHECK(sameAudio(sliceAudio(read, gop->startTime(), Nanoseconds::max()), written));
	}
	CHECK(heard > 300);
}

TEST_CASE("a chunk of audio gives back any slice", "[audio]")
{
	AudioRing ring;
	Blocks blocks;
	SECTION("runs with one packet of priming")
	{
		record(ring, runAt(kStart), wholePackets(*runAt(kStart), 1, 6));
		// It takes the place of the last packets of the first one.
		const auto second = runAt(kStart + 100ms);
		record(ring, second, wholePackets(*second, 1, 3));
		const auto third = runAt(kStart + 200ms);
		record(ring, third, wholePackets(*third, 1, 3));
	}
	SECTION("runs with more priming")
	{
		record(ring, runAt(kStart), wholePackets(*runAt(kStart), 3, 5));
		const auto second = runAt(kStart + 100ms);
		record(ring, second, wholePackets(*second, 3, 3));
	}
	SECTION("priming longer than a block")
	{
		record(ring, runAt(kStart), wholePackets(*runAt(kStart), 30, 4));
	}
	SECTION("priming that ends inside a packet")
	{
		const auto run = runAt(kStart);
		const auto at = [&run](int64_t packet) {
			return run->timeOf(packet * kPacket - 64);
		};
		record(ring, run,
		       {{at(-2), 1024, true}, {at(-1), 1024, true}, {at(0), 1024}, {at(1), 1024}, {at(2), 1024}});
		// The first packet heard of this one is timed before the last one of the run before.
		const auto second = runAt(kStart + 20ms);
		record(ring, second, {{kStart - 5ms, 1920}, {kStart + 35ms, 480}, {kStart + 45ms, 480}});
	}
	SECTION("runs without priming, one right after another")
	{
		record(ring, runAt(kStart), {{kStart, 480}, {kStart + 10ms, 480}});
		record(ring, runAt(kStart + 20ms), {{kStart + 20ms, 480}, {kStart + 30ms, 480}});
		record(ring, runAt(kStart + 41ms), {{kStart + 41ms, 480}, {kStart + 51ms, 480}});
	}
	SECTION("gaps and overlaps in a run")
	{
		record(ring, runAt(kStart),
		       {{kStart, 480},
			{kStart + 10ms, 4800},
			{kStart + 20ms, 480},
			{kStart + 200ms, 480},
			{kStart + 210ms, 480},
			{kStart + 219ms, 480},
			{kStart + 230ms, 480}});
	}
	SECTION("a gap between the priming and the first packet heard")
	{
		record(ring, runAt(kStart),
		       {{kStart - 90ms, 480, true}, {kStart - 50ms, 480, true}, {kStart, 480}, {kStart + 10ms, 480}});
	}
	SECTION("pre-roll in the middle of a run")
	{
		record(ring, runAt(kStart),
		       {{kStart, 480},
			{kStart + 10ms, 480, true},
			{kStart + 20ms, 480, true},
			{kStart + 30ms, 480},
			{kStart + 40ms, 480, true}});
	}
	SECTION("packets shorter than a nanosecond")
	{
		record(ring, runAt(kStart, {2'000'000'000, 2, 2}),
		       {{kStart, 1}, {kStart + 1ns, 1}, {kStart + 2ns, 3}, {kStart + 3ns, 1}, {kStart + 4ns, 4}});
	}
	SECTION("a block missing in the middle")
	{
		record(ring, runAt(kStart), wholePackets(*runAt(kStart), 1, 50));
		blocks = clipAll(ring);
		REQUIRE(blocks.size() == 3);
		blocks.erase(blocks.begin() + 1);
	}
	SECTION("the ends of the clock")
	{
		record(ring, runAt(Nanoseconds::min()),
		       {{Nanoseconds::min(), 48000}, {Nanoseconds::min() + 1s, 48000}});
		const Nanoseconds late = Nanoseconds::max() - 30ms;
		record(ring, runAt(late),
		       {{late - 10ms, 480, true}, {late, 480}, {late + 10ms, 65535}, {late + 20ms, 480}});
	}
	if (blocks.empty()) {
		blocks = clipAll(ring);
	}

	// The moments at which a slice changes, and those right beside them.
	std::vector<Nanoseconds> moments;
	for (const auto &block : blocks) {
		for (const tapeloop::AudioPacketRecord &packet : block->packets()) {
			for (const Nanoseconds time :
			     {packet.time, endTimeOf(packet, block->run().format), block->run().start}) {
				moments.push_back(tapeloop::saturatingSub(time, 1ns));
				moments.push_back(time);
				moments.push_back(tapeloop::saturatingAdd(time, 1ns));
			}
		}
	}
	std::sort(moments.begin(), moments.end());
	moments.erase(std::unique(moments.begin(), moments.end()), moments.end());

	size_t slices = 0;
	for (size_t from = 0; from < moments.size(); ++from) {
		for (size_t to = from + 1; to < moments.size(); ++to) {
			const AudioSlice written = sliceAudio(blocks, moments[from], moments[to]);
			const GopKey key = keyAt(moments[from]);
			const Chunk chunk = write(written, key);
			REQUIRE(chunk.bytes.size() == tapeloop::audioChunkSize(written));
			if (written.empty()) {
				REQUIRE(chunk.bytes.empty());
				continue;
			}
			CAPTURE(moments[from].count(), moments[to].count());
			const Blocks read = tapeloop::decodeAudioChunk(chunk.bytes, chunk.place.headerCrc, key);
			REQUIRE(sameAudio(sliceAudio(read, moments[from], moments[to]), written));
			++slices;
		}
	}
	CHECK(slices > 0);
}

TEST_CASE("a chunk of audio is laid out as the format says", "[audio]")
{
	AudioRing ring;
	const auto run = runAt(kStart, kStereo, {0x11, 0x90, 0x56, 0xE5, 0x00});
	record(ring, run, wholePackets(*run, 1, 2));
	const AudioSlice slice = sliceAudio(clipAll(ring), kStart, kStart + 1s);
	REQUIRE(slice.packets.size() == 3);
	const GopKey key = keyAt(kStart);

	std::vector<uint8_t> segment(tapeloop::kReplayAlignment, 0);
	const ChunkPlace place = tapeloop::appendAudioChunk(segment, 9, key, slice);
	// 44 bytes and 5 of configuration take 56, the entries 48, and the packets 1, 2 and 3.
	const size_t payloadSize = 56 + 48 + 6;
	CHECK(place.offset == tapeloop::kReplayAlignment);
	CHECK(place.size == tapeloop::kChunkHeaderSize + payloadSize);
	CHECK(segment.size() == 2 * tapeloop::kReplayAlignment);

	const auto chunk = std::span<const uint8_t>(segment).subspan(place.offset);
	CHECK(getLe(chunk, 0, 4) == 0x20445541);
	CHECK(getLe(chunk, 8, 8) == payloadSize);
	CHECK(getLe(chunk, 20, 4) == 9);
	CHECK(getLe(chunk, 24, 4) == tapeloop::crc32c(chunk.subspan(32, payloadSize)));
	CHECK(getLe(chunk, 28, 4) == place.headerCrc);

	const auto payload = chunk.subspan(tapeloop::kChunkHeaderSize, payloadSize);
	CHECK(getLe(payload, 0, 4) == 1);
	CHECK(getLe(payload, 4, 4) == 48000);
	CHECK(getLe(payload, 8, 2) == 2);
	CHECK(getLe(payload, 10, 2) == 2);
	CHECK(getLe(payload, 12, 4) == 3);
	CHECK(getLe(payload, 16, 4) == 5);
	CHECK(getLe(payload, 20, 4) == key.runKey);
	CHECK(getLe(payload, 24, 8) == static_cast<uint64_t>(key.firstPts));
	CHECK(getLe(payload, 32, 8) == static_cast<uint64_t>(key.firstTime.count()));
	CHECK(getLe(payload, 40, 4) == key.packetCount);
	CHECK(std::equal(run->config.begin(), run->config.end(), payload.begin() + 44));
	CHECK(getLe(payload, 49, 7) == 0);
	size_t data = 56 + 48;
	for (size_t i = 0; i < 3; ++i) {
		const size_t entry = 56 + 16 * i;
		CHECK(getLe(payload, entry, 8) == static_cast<uint64_t>(slice.packets[i].time.count()));
		CHECK(getLe(payload, entry + 8, 4) == i + 1);
		CHECK(getLe(payload, entry + 12, 2) == 1024);
		CHECK(getLe(payload, entry + 14, 2) == (i == 0 ? 1 : 0));
		for (size_t byte = 0; byte <= i; ++byte) {
			CHECK(payload[data++] == i);
		}
	}
	CHECK(data == payloadSize);
}

TEST_CASE("a chunk of audio holds a slice up to the largest there is", "[audio]")
{
	const auto run = runAt(kStart, kStereo, {});
	tapeloop::AudioBlockBuilder builder;
	// The head takes 44 bytes, 48 with its padding, and the entry 16.
	const std::vector<uint8_t> data(tapeloop::kMaxAudioChunkSize - tapeloop::kChunkHeaderSize - 48 - 16 + 1, 0x33);
	const auto sliceOf = [&](size_t size) {
		builder.clear();
		builder.setRun(run);
		builder.append({std::span<const uint8_t>(data).first(size), kStart, 1024});
		return sliceAudio(Blocks{builder.snapshot()}, kStart, kStart + 1s);
	};
	const GopKey key = keyAt(kStart);
	std::vector<uint8_t> payload;
	{
		const Chunk chunk = write(sliceOf(data.size() - 1), key);
		CHECK(chunk.place.size == tapeloop::kMaxAudioChunkSize);
		CHECK(chunk.bytes.size() == tapeloop::kMaxAudioChunkSize);
		CHECK_FALSE(tapeloop::decodeAudioChunk(chunk.bytes, chunk.place.headerCrc, key).empty());
		payload.assign(chunk.bytes.begin() + tapeloop::kChunkHeaderSize, chunk.bytes.end());
	}
	{
		std::vector<uint8_t> out(tapeloop::kReplayAlignment, 0);
		const AudioSlice larger = sliceOf(data.size());
		REQUIRE(larger.packets.size() == 1);
		const ChunkPlace place = tapeloop::appendAudioChunk(out, 0, key, larger);
		CHECK(place.offset == out.size());
		CHECK(place.size == 0);
		CHECK(out.size() == tapeloop::kReplayAlignment);
		CHECK(tapeloop::audioChunkSize(larger) == 0);
	}
	// Nor is one read.
	payload.push_back(0x33);
	putLe(payload, 48 + 8, 4, data.size());
	CHECK(decodePayload(payload, key).empty());
}

TEST_CASE("the runs of a chunk of audio are made out from its packets", "[audio]")
{
	const GopKey key = keyAt(kStart);
	constexpr Nanoseconds kLength = 10ms;
	const auto at = [&](int64_t packet) {
		return kStart + packet * kLength;
	};
	const auto decode = [&](const std::vector<PacketAt> &packets) {
		return decodePayload(payloadOf(key, packets), key);
	};

	SECTION("a run is shared by the blocks it takes")
	{
		std::vector<PacketAt> packets{{at(-1), 480, true}};
		for (int64_t packet = 0; packet < 30; ++packet) {
			packets.push_back({at(packet), 480});
		}
		const Blocks blocks = decode(packets);
		REQUIRE(blocks.size() == 2);
		CHECK(blocks[0]->packets().size() == tapeloop::kAudioBlockPackets);
		CHECK(blocks[1]->packets().size() == 7);
		CHECK(blocks[0]->firstIndex() == 0);
		CHECK(blocks[1]->firstIndex() == tapeloop::kAudioBlockPackets);
		CHECK(&blocks[0]->run() == &blocks[1]->run());
		CHECK(blocks[0]->run().start == kStart);
		CHECK(blocks[0]->run().format == kStereo);
		CHECK(blocks[0]->run().config == std::vector<uint8_t>{0x11, 0x90, 0x56});
	}
	SECTION("pre-roll after a packet that is heard starts another")
	{
		const Blocks blocks =
			decode({{at(0), 480}, {at(1), 480, true}, {at(2), 480}, {at(1), 480, true}, {at(4), 480}});
		REQUIRE(blocks.size() == 3);
		CHECK(blocks[1]->run().start == at(2));
		CHECK(blocks[2]->run().start == at(4));
		CHECK(blocks[1]->firstIndex() == 0);
		CHECK(blocks[2]->firstIndex() == 0);
	}
	SECTION("a packet that does not go on from the one before it starts another")
	{
		// The third packet starts 1 ns off the end of the second, as rounding can leave it.
		const Nanoseconds off = GENERATE(Nanoseconds{-1ns}, Nanoseconds{1ns});
		const Blocks rounded = decode({{at(0), 480}, {at(1), 480}, {at(2) + off, 480}});
		REQUIRE(rounded.size() == 1);
		const Nanoseconds other = GENERATE(Nanoseconds{-1s}, Nanoseconds{-10ms}, Nanoseconds{-2ns},
						   Nanoseconds{2ns}, Nanoseconds{1s});
		const Blocks blocks = decode({{at(0), 480}, {at(1), 480}, {at(2) + other, 480}});
		REQUIRE(blocks.size() == 2);
		CHECK(blocks[1]->run().start == at(2) + other);
		CHECK(blocks[1]->firstIndex() == 0);
	}
	SECTION("a packet that plays across the start of its run does not end it")
	{
		// With 65 samples of the first packet before the start, its time is rounded up by more
		// than the end of its length is down.
		const auto run = runAt(kStart);
		const std::vector<PacketAt> packets{{run->timeOf(-65), 1024}, {run->timeOf(1024 - 65), 1024}};
		REQUIRE(packets[1].time == packets[0].time + tapeloop::framesToTime(1024, 48000) - 1ns);
		CHECK(decode(packets).size() == 1);
	}
	SECTION("packets shorter than a nanosecond go on in a run only if their times rise")
	{
		const Nanoseconds time = GENERATE(Nanoseconds{kStart}, Nanoseconds{kStart - 1ns});
		std::vector<uint8_t> payload = payloadOf(key, {{kStart, 1}, {time, 1}});
		putLe(payload, 4, 4, 2'000'000'000);
		const Blocks blocks = decodePayload(payload, key);
		REQUIRE(blocks.size() == 2);
		CHECK(blocks[1]->run().start == time);
	}
	SECTION("only pre-roll of a run from before the GOP has packets before it")
	{
		// The first packet heard plays across the start of the GOP.
		const Blocks before = decode({{at(-1) - 5ms, 480, true}, {at(0) - 5ms, 480}});
		REQUIRE(before.size() == 1);
		CHECK(before[0]->firstIndex() != 0);
		CHECK(before[0]->run().start == kStart - 5ms);
		const Blocks first = decode({{at(0) - 5ms, 480}, {at(1) - 5ms, 480}});
		REQUIRE(first.size() == 1);
		CHECK(first[0]->firstIndex() == 0);
		const Blocks starts = decode({{at(-1), 480, true}, {at(0), 480}});
		REQUIRE(starts.size() == 1);
		CHECK(starts[0]->firstIndex() == 0);
		// Two packets of pre-roll are the priming of a run that starts in the GOP.
		const Blocks priming =
			decode({{at(-2) - 5ms, 480, true}, {at(-1) - 5ms, 480, true}, {at(0) - 5ms, 480}});
		REQUIRE(priming.size() == 1);
		CHECK(priming[0]->firstIndex() == 0);
		CHECK(priming[0]->run().start == kStart);
	}
}

TEST_CASE("a chunk of audio that is damaged, cut short or not the one meant is refused", "[audio]")
{
	AudioRing ring;
	const auto run = runAt(kStart);
	record(ring, run, wholePackets(*run, 1, 8));
	const GopKey key = keyAt(kStart);
	const Chunk written = write(sliceAudio(clipAll(ring), kStart, kStart + 1s), key);
	const uint32_t headerCrc = written.place.headerCrc;
	const auto chunk = std::span<const uint8_t>(written.bytes).first(written.place.size);
	REQUIRE_FALSE(tapeloop::decodeAudioChunk(chunk, headerCrc, key).empty());
	// What is read can be longer than the chunk, padding included.
	CHECK_FALSE(tapeloop::decodeAudioChunk(written.bytes, headerCrc, key).empty());

	for (size_t at = 0; at < chunk.size(); ++at) {
		std::vector<uint8_t> damaged(chunk.begin(), chunk.end());
		damaged[at] ^= 0x10;
		CAPTURE(at);
		CHECK(tapeloop::decodeAudioChunk(damaged, headerCrc, key).empty());
	}
	for (size_t size = 0; size < chunk.size(); ++size) {
		CHECK(tapeloop::decodeAudioChunk(chunk.first(size), headerCrc, key).empty());
	}
	CHECK(tapeloop::decodeAudioChunk(chunk, headerCrc + 1, key).empty());

	for (const GopKey &other : {GopKey{key.runKey + 1, key.firstPts, key.firstTime, key.packetCount},
				    GopKey{key.runKey, key.firstPts + 1, key.firstTime, key.packetCount},
				    GopKey{key.runKey, key.firstPts, key.firstTime + 1ns, key.packetCount},
				    GopKey{key.runKey, key.firstPts, key.firstTime, key.packetCount + 1}}) {
		CHECK(tapeloop::decodeAudioChunk(chunk, headerCrc, other).empty());
	}

	// A GOP where audio was meant, and audio where a GOP was.
	SyntheticEncoder video({});
	GopBuilder builder(video.frameDuration());
	builder.append(video.next());
	const std::shared_ptr<const Gop> gop = builder.seal();
	std::vector<uint8_t> segment;
	const ChunkPlace place = tapeloop::appendGopChunk(segment, 0, *gop);
	CHECK(tapeloop::decodeAudioChunk(segment, place.headerCrc, tapeloop::gopKeyOf(*gop)).empty());
	CHECK_FALSE(tapeloop::peekGopKey(chunk));
	CHECK_FALSE(tapeloop::gopChunkSizeFromHeader(chunk, headerCrc));
	CHECK_FALSE(tapeloop::peekAudioGopKey(segment));
	CHECK_FALSE(tapeloop::audioChunkSizeFromHeader(segment, place.headerCrc));
}

TEST_CASE("the start of a chunk of audio says its size and which GOP it goes with", "[audio]")
{
	AudioRing ring;
	const auto run = runAt(kStart);
	record(ring, run, wholePackets(*run, 1, 8));
	const GopKey key = keyAt(kStart);
	const Chunk written = write(sliceAudio(clipAll(ring), kStart, kStart + 1s), key);
	const uint32_t headerCrc = written.place.headerCrc;
	const std::span<const uint8_t> chunk(written.bytes);
	const auto header = chunk.first(tapeloop::kChunkHeaderSize);
	const auto start = chunk.first(tapeloop::kChunkHeaderSize + 44);

	CHECK(tapeloop::audioChunkSizeFromHeader(header, headerCrc) == written.place.size);
	CHECK_FALSE(tapeloop::audioChunkSizeFromHeader(header, headerCrc + 1));
	CHECK_FALSE(tapeloop::audioChunkSizeFromHeader(header.first(header.size() - 1), headerCrc));
	CHECK(tapeloop::peekAudioGopKey(start) == key);
	CHECK_FALSE(tapeloop::peekAudioGopKey(start.first(start.size() - 1)));
	std::vector<uint8_t> damaged(start.begin(), start.end());
	damaged[8] ^= 0x01;
	CHECK_FALSE(tapeloop::audioChunkSizeFromHeader(damaged, headerCrc));
	CHECK_FALSE(tapeloop::peekAudioGopKey(damaged));

	// Headers that are intact, of chunks that say another size.
	const auto saying = [&](uint64_t payloadSize) {
		std::vector<uint8_t> other(start.begin(), start.end());
		putLe(other, 8, 8, payloadSize);
		putLe(other, 28, 4, tapeloop::crc32c(std::span<const uint8_t>(other).first(28)));
		return other;
	};
	const auto sizeOf = [](const std::vector<uint8_t> &other) {
		return tapeloop::audioChunkSizeFromHeader(other, static_cast<uint32_t>(getLe(other, 28, 4)));
	};
	const uint64_t most = tapeloop::kMaxAudioChunkSize;
	CHECK(sizeOf(saying(most - tapeloop::kChunkHeaderSize)) == most);
	CHECK_FALSE(sizeOf(saying(most - tapeloop::kChunkHeaderSize + 1)));
	CHECK_FALSE(sizeOf(saying(std::numeric_limits<uint64_t>::max())));
	CHECK(tapeloop::peekAudioGopKey(saying(44)) == key);
	CHECK_FALSE(tapeloop::peekAudioGopKey(saying(43)));
}

TEST_CASE("a chunk of audio that says what cannot be is refused", "[audio]")
{
	// The CRCs match in all of these, as in a file made up to break a reader.
	const GopKey key = keyAt(kStart);
	const std::vector<PacketAt> packets{{kStart - 10ms, 480, true}, {kStart, 480}, {kStart + 10ms, 480}};
	const std::vector<uint8_t> written = payloadOf(key, packets);
	const size_t entries = 48;
	const size_t data = entries + 16 * packets.size();
	REQUIRE(written.size() == data + packets.size());
	REQUIRE_FALSE(decodePayload(written, key).empty());
	const auto with = [&](size_t at, size_t size, uint64_t value) {
		std::vector<uint8_t> payload = written;
		putLe(payload, at, size, value);
		return !decodePayload(payload, key).empty();
	};

	SECTION("a codec there is not")
	{
		CHECK_FALSE(with(0, 4, 0));
		CHECK_FALSE(with(0, 4, 2));
		CHECK_FALSE(with(0, 4, 0x10001));
	}
	SECTION("a format there is not")
	{
		CHECK(with(4, 4, 96000));
		CHECK_FALSE(with(4, 4, 0));
		CHECK_FALSE(with(4, 4, 0x80000000));
		CHECK_FALSE(with(8, 2, 1));
		CHECK_FALSE(with(10, 2, 1));
		CHECK_FALSE(with(8, 4, 0));
		CHECK_FALSE(with(8, 4, 0x70007));
		CHECK(with(8, 4, 0x80008));
	}
	SECTION("another number of packets")
	{
		for (const uint64_t count : {uint64_t{0}, uint64_t{2}, uint64_t{4}, uint64_t{0xFFFFFFFF}}) {
			CHECK_FALSE(with(12, 4, count));
		}
		std::vector<uint8_t> none(written.begin(), written.begin() + entries);
		putLe(none, 12, 4, 0);
		CHECK(decodePayload(none, key).empty());
	}
	SECTION("a configuration past the end")
	{
		// The configuration can take up to its padding, which is not looked at.
		CHECK(with(16, 4, 4));
		CHECK(with(47, 1, 0xFF));
		CHECK_FALSE(with(16, 4, 5));
		CHECK_FALSE(with(16, 4, written.size() - 44));
		CHECK_FALSE(with(16, 4, written.size()));
		CHECK_FALSE(with(16, 4, 0xFFFFFFFF));
		CHECK(decodePayload(std::span<const uint8_t>(written).first(43), key).empty());
		CHECK(decodePayload(std::span<const uint8_t>(written).first(44), key).empty());
		CHECK(decodePayload({}, key).empty());
	}
	SECTION("sizes that do not add up")
	{
		CHECK_FALSE(with(entries + 8, 4, 2));
		CHECK_FALSE(with(entries + 2 * 16 + 8, 4, 2));
		CHECK_FALSE(with(entries + 8, 4, 0xFFFFFFFF));
		std::vector<uint8_t> payload = written;
		payload.push_back(0);
		CHECK(decodePayload(payload, key).empty());
		putLe(payload, entries + 2 * 16 + 8, 4, 2);
		CHECK_FALSE(decodePayload(payload, key).empty());
	}
	SECTION("a packet without data")
	{
		std::vector<uint8_t> payload = written;
		putLe(payload, entries + 16 + 8, 4, 0);
		payload.pop_back();
		CHECK(decodePayload(payload, key).empty());
	}
	SECTION("a packet that plays nothing")
	{
		CHECK_FALSE(with(entries + 16 + 12, 2, 0));
		CHECK(with(entries + 16 + 12, 2, 0xFFFF));
	}
	SECTION("pre-roll that is not before the packet it is for")
	{
		CHECK(with(entries, 8, static_cast<uint64_t>((kStart - 1ns).count())));
		CHECK_FALSE(with(entries, 8, static_cast<uint64_t>(kStart.count())));
		CHECK_FALSE(with(entries, 8, static_cast<uint64_t>((kStart + 1s).count())));
	}
	SECTION("pre-roll for nothing")
	{
		CHECK_FALSE(with(entries + 2 * 16 + 14, 2, 1));
		CHECK(decodePayload(payloadOf(key, {{kStart, 480, true}}), key).empty());
	}
	SECTION("flags this version does not know, which it leaves alone")
	{
		std::vector<uint8_t> payload = written;
		putLe(payload, entries + 14, 2, 0xFFFF);
		putLe(payload, entries + 16 + 14, 2, 0xFFFE);
		const Blocks blocks = decodePayload(payload, key);
		REQUIRE(blocks.size() == 1);
		CHECK(blocks[0]->packets()[0].preroll);
		CHECK_FALSE(blocks[0]->packets()[1].preroll);
	}
}

TEST_CASE("a chunk of audio cannot make its runs take far more memory than it", "[audio]")
{
	// Each packet is a run, 1 s after the one before, with the whole configuration. In memory
	// a run counts as 256 bytes and its configuration, a packet as 48 besides its data, and
	// all of them can take 64 MiB.
	const GopKey key = keyAt(kStart);
	const std::vector<uint8_t> config((size_t{1} << 20) - 256 - 48, 0x11);
	std::vector<PacketAt> packets;
	for (int run = 0; run < 64; ++run) {
		packets.push_back({kStart + run * 1s, 480});
	}
	CHECK(decodePayload(payloadOf(key, packets, config), key).size() == 64);
	packets.push_back({kStart + 64s, 480});
	CHECK(decodePayload(payloadOf(key, packets, config), key).empty());

	packets.clear();
	for (int64_t run = 0; run < (64 << 20) / (256 + 48); ++run) {
		packets.push_back({kStart + run * 1s, 480});
	}
	CHECK(decodePayload(payloadOf(key, packets, {}), key).size() == packets.size());
	packets.push_back({kStart - 1s, 480});
	CHECK(decodePayload(payloadOf(key, packets, {}), key).empty());
}

TEST_CASE("a chunk of audio cannot make its packets take far more memory than it", "[audio]")
{
	// All in one run, so that only the packets count.
	const GopKey key = keyAt(kStart);
	std::vector<PacketAt> packets;
	for (int64_t packet = 0; packet < ((64 << 20) - 256) / 48; ++packet) {
		packets.push_back({kStart + packet * 10ms, 480});
	}
	size_t held = 0;
	for (const auto &block : decodePayload(payloadOf(key, packets, {}), key)) {
		held += block->packets().size();
	}
	CHECK(held == packets.size());
	packets.push_back({packets.back().time + 10ms, 480});
	CHECK(decodePayload(payloadOf(key, packets, {}), key).empty());
}
