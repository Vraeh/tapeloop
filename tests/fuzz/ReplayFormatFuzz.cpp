// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/ReplayFormat.hpp"
#include "core/ReplayNames.hpp"

#include "../core/SyntheticEncoder.hpp"
#include "FuzzInput.hpp"
#include "ReplayDamage.hpp"
#include "StoredAudio.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

using tapeloop::AudioSlice;
using tapeloop::ChunkPlace;
using tapeloop::CodecConfig;
using tapeloop::Gop;
using tapeloop::GopBuilder;
using tapeloop::GopKey;
using tapeloop::Nanoseconds;
using tapeloop::ReplayIndex;
using tapeloop::StoredRun;
using tapeloop::StoredSource;
using tapeloop::VideoCodec;
using tapeloop::fuzz::AudioBlocks;
using tapeloop::fuzz::damage;
using tapeloop::fuzz::FuzzInput;
using tapeloop::fuzz::readAudioBlocks;
using tapeloop::fuzz::require;
using tapeloop::fuzz::requireSound;
using tapeloop::fuzz::resealChunk;
using tapeloop::fuzz::resealManifest;
using tapeloop::fuzz::sameAudio;
using tapeloop::test::SyntheticEncoder;

namespace {

std::vector<std::shared_ptr<const Gop>> readGops(FuzzInput &input, int64_t &frame)
{
	SyntheticEncoder::Config config;
	config.gopLength = 1 + input.byte() % 6;
	config.keyframeSize = 1 + input.byte() % 64;
	config.frameSize = input.byte() % 32;
	// The run starts on a keyframe of its own GOP length, whatever the run before it had.
	config.firstFrame = (frame + config.gopLength - 1) / config.gopLength * config.gopLength;
	SyntheticEncoder encoder(config);
	GopBuilder builder(encoder.frameDuration());
	const std::span<const uint8_t> bytes = input.bytes(input.byte() % 6);
	builder.setCodecConfig(input.flag() ? VideoCodec::Hevc : VideoCodec::H264,
			       bytes.empty() ? nullptr
					     : std::make_shared<const CodecConfig>(bytes.begin(), bytes.end()));
	std::vector<std::shared_ptr<const Gop>> gops;
	for (int gop = 1 + input.byte() % 3; gop > 0; --gop) {
		for (int64_t i = 0; i < config.gopLength; ++i) {
			builder.append(encoder.next());
		}
		gops.push_back(builder.seal());
	}
	frame = encoder.nextFrame();
	return gops;
}

StoredRun runOf(const Gop &gop)
{
	return {gop.codec(), gop.frameDuration(),
		gop.codecConfig() ? std::make_shared<const CodecConfig>(*gop.codecConfig()) : nullptr,
		tapeloop::runKeyOf(gop.codec(), gop.codecConfig())};
}

bool sameIndex(const ReplayIndex &a, const ReplayIndex &b)
{
	if (a.id != b.id || a.capturedAtUtc != b.capturedAtUtc || a.capturedAtClock != b.capturedAtClock ||
	    a.start != b.start || a.end != b.end || a.sources.size() != b.sources.size()) {
		return false;
	}
	for (size_t s = 0; s < a.sources.size(); ++s) {
		const StoredSource &x = a.sources[s];
		const StoredSource &y = b.sources[s];
		if (x.key != y.key || x.name != y.name || x.in != y.in || x.out != y.out ||
		    x.frameTimes != y.frameTimes || x.runs.size() != y.runs.size() || x.gops.size() != y.gops.size()) {
			return false;
		}
		for (size_t r = 0; r < x.runs.size(); ++r) {
			const bool configs = x.runs[r].config && y.runs[r].config
						     ? *x.runs[r].config == *y.runs[r].config
						     : x.runs[r].config == y.runs[r].config;
			if (x.runs[r].codec != y.runs[r].codec || x.runs[r].key != y.runs[r].key || !configs ||
			    x.runs[r].frameDuration != y.runs[r].frameDuration) {
				return false;
			}
		}
		for (size_t g = 0; g < x.gops.size(); ++g) {
			const tapeloop::StoredGop &p = x.gops[g];
			const tapeloop::StoredGop &q = y.gops[g];
			if (p.segment != q.segment || p.packetCount != q.packetCount || p.offset != q.offset ||
			    p.size != q.size || p.headerCrc != q.headerCrc || p.run != q.run ||
			    p.audioSize != q.audioSize || p.audioHeaderCrc != q.audioHeaderCrc) {
				return false;
			}
		}
	}
	return true;
}

// The file again from its decoded index: a manifest, or a self-contained replay with the
// GOP chunks of the original between its head and its index.
std::vector<uint8_t> encodeAgain(const ReplayIndex &index, std::span<const uint8_t> original)
{
	if (!tapeloop::selfContained(index)) {
		return tapeloop::encodeManifest(index, {});
	}
	const std::optional<tapeloop::IndexPlace> place =
		tapeloop::decodeManifestFooter(original.last(tapeloop::kManifestFooterSize), original.size());
	require(place.has_value());
	std::vector<uint8_t> file = tapeloop::encodeManifestHead(index, {});
	file.insert(file.end(), original.begin() + tapeloop::kManifestIndexOffset,
		    original.begin() + static_cast<std::ptrdiff_t>(place->offset));
	const std::vector<uint8_t> tail = tapeloop::encodeManifestTail(index, place->offset);
	file.insert(file.end(), tail.begin(), tail.end());
	return file;
}

// No two chunks, of GOPs or of their audio, share a byte of one file: the replay's own, whose
// size this is, or a segment of one sequence whose name both sources' keys make.
void requireChunksApart(const ReplayIndex &index, uint64_t fileSize)
{
	struct Chunk {
		size_t source = 0;
		uint32_t segment = 0;
		uint64_t offset = 0;
		uint64_t size = 0;
	};
	std::vector<std::string> names;
	std::vector<Chunk> chunks;
	for (size_t s = 0; s < index.sources.size(); ++s) {
		names.push_back(tapeloop::safeFileName(index.sources[s].key));
		for (const tapeloop::StoredGop &gop : index.sources[s].gops) {
			const uint64_t end = gop.segment == tapeloop::kOwnFile ? fileSize
									       : std::numeric_limits<uint64_t>::max();
			chunks.push_back({s, gop.segment, gop.offset, gop.size});
			if (gop.audioSize > 0) {
				// Found from the end of the GOP's chunk, so neither may wrap around.
				const uint64_t offset = tapeloop::audioOffsetOf(gop);
				require(gop.size <= end - gop.offset && offset > gop.offset && offset <= end &&
					gop.audioSize <= end - offset);
				chunks.push_back({s, gop.segment, offset, gop.audioSize});
			}
		}
	}
	for (size_t i = 0; i < chunks.size(); ++i) {
		const Chunk &a = chunks[i];
		require(a.segment != tapeloop::kOwnFile || (a.offset <= fileSize && a.size <= fileSize - a.offset));
		for (size_t j = i + 1; j < chunks.size(); ++j) {
			const Chunk &b = chunks[j];
			if (a.segment != b.segment ||
			    (a.segment != tapeloop::kOwnFile && names[a.source] != names[b.source])) {
				continue;
			}
			require(a.offset <= b.offset ? b.offset - a.offset >= a.size : a.offset - b.offset >= b.size);
		}
	}
}

// What decodes lists no byte of a file for two chunks, and encodes again to a file that
// decodes the same. That file is no larger than the original, or some part of the original
// was decoded more than once.
void requireEncodesAgain(const ReplayIndex &index, std::span<const uint8_t> original)
{
	requireChunksApart(index, original.size());
	const std::vector<uint8_t> file = encodeAgain(index, original);
	require(file.size() <= original.size());
	const std::optional<ReplayIndex> again = tapeloop::decodeManifest(file);
	require(again && sameIndex(*again, index));
}

// A manifest of real GOP chunks, some with their audio after them, or a self-contained replay
// holding them, damaged a little: it either decodes to what was written or is refused, and
// every GOP it lists and the audio of each read back or are refused. Resealed, the damage
// passes the CRCs: the file is then refused or decodes to an index of its own, and the chunks
// at the places it gives are read the way the reader reads them.
void writtenThenDamaged(FuzzInput &input, bool withAudio)
{
	const bool reseal = input.flag();
	const bool own = input.flag();
	ReplayIndex index;
	index.capturedAtUtc = static_cast<int64_t>(input.u64());
	index.capturedAtClock = Nanoseconds{static_cast<int64_t>(input.u64() >> 1)};
	// A self-contained replay's chunks start after its tag slots.
	std::vector<uint8_t> segment(own ? tapeloop::kManifestIndexOffset : tapeloop::kReplayAlignment, 0);
	// The GOPs of every source and the audio of each, in the order of the index.
	std::vector<GopKey> keys;
	std::vector<AudioSlice> slices;
	int64_t frame = 0;
	for (int sources = 1 + input.byte() % 3; sources > 0; --sources) {
		StoredSource source;
		source.key = std::to_string(sources);
		for (int runs = 1 + input.byte() % 2; runs > 0; --runs) {
			const std::vector<std::shared_ptr<const Gop>> gops = readGops(input, frame);
			AudioBlocks audio;
			if (withAudio) {
				audio = readAudioBlocks(input, gops.front()->startTime(), gops.back()->endTime());
			}
			for (const std::shared_ptr<const Gop> &gop : gops) {
				const StoredRun run = runOf(*gop);
				if (source.runs.empty() || source.runs.back().key != run.key) {
					source.runs.push_back(run);
				}
				const ChunkPlace place = tapeloop::appendGopChunk(segment, 0, *gop);
				keys.push_back(tapeloop::gopKeyOf(*gop));
				slices.push_back(sliceAudio(audio, *gop));
				const ChunkPlace audioPlace =
					tapeloop::appendAudioChunk(segment, 0, keys.back(), slices.back());
				source.gops.push_back({own ? tapeloop::kOwnFile : 0,
						       static_cast<uint32_t>(gop->packets().size()), place.offset,
						       place.size, place.headerCrc,
						       static_cast<uint32_t>(source.runs.size() - 1),
						       static_cast<uint32_t>(audioPlace.size), audioPlace.headerCrc});
				for (const tapeloop::PacketRecord &packet : gop->packets()) {
					source.frameTimes.push_back(packet.time);
				}
			}
		}
		source.in = source.frameTimes[input.byte() % source.frameTimes.size()];
		source.out = std::max(source.in, source.frameTimes.back());
		index.sources.push_back(std::move(source));
	}
	index.start = index.sources.front().in;
	index.end = index.sources.front().out;

	std::vector<uint8_t> manifest;
	const uint64_t indexOffset = own ? segment.size() : tapeloop::kManifestIndexOffset;
	if (own) {
		manifest = tapeloop::encodeManifestHead(index, {});
		manifest.insert(manifest.end(), segment.begin() + tapeloop::kManifestIndexOffset, segment.end());
		const std::vector<uint8_t> tail = tapeloop::encodeManifestTail(index, indexOffset);
		manifest.insert(manifest.end(), tail.begin(), tail.end());
	} else {
		manifest = tapeloop::encodeManifest(index, {});
	}
	damage(input, manifest);
	if (reseal) {
		resealManifest(manifest, indexOffset);
	}
	const std::optional<ReplayIndex> read = tapeloop::decodeManifest(manifest);
	if (read && reseal) {
		requireEncodesAgain(*read, manifest);
	} else if (read) {
		require(sameIndex(*read, index));
	}
	(void)tapeloop::decodeTags(manifest);
	(void)tapeloop::nextTagWrite(manifest);

	std::vector<uint8_t> &chunks = own ? manifest : segment;
	damage(input, chunks);
	const ReplayIndex &placed = read && reseal ? *read : index;
	size_t number = 0;
	for (const StoredSource &source : placed.sources) {
		for (const tapeloop::StoredGop &stored : source.gops) {
			const size_t g = number++;
			if (stored.offset > chunks.size() || stored.size > chunks.size() - stored.offset) {
				continue;
			}
			const std::span<uint8_t> chunk = std::span<uint8_t>(chunks).subspan(stored.offset, stored.size);
			const uint32_t headerCrc = reseal ? resealChunk(chunk) : stored.headerCrc;
			const std::shared_ptr<const Gop> gop =
				tapeloop::decodeGopChunk(chunk, headerCrc, source.runs[stored.run]);
			if (gop && !reseal) {
				require(gop->packets().size() == stored.packetCount);
			}
			(void)tapeloop::peekGopKey(chunk);
			(void)tapeloop::gopChunkSizeFromHeader(chunk, headerCrc);

			const uint64_t audioAt = tapeloop::audioOffsetOf(stored);
			if (stored.audioSize == 0 || audioAt > chunks.size() ||
			    stored.audioSize > chunks.size() - audioAt) {
				continue;
			}
			const std::span<uint8_t> audioChunk =
				std::span<uint8_t>(chunks).subspan(audioAt, stored.audioSize);
			const uint32_t audioCrc = reseal ? resealChunk(audioChunk) : stored.audioHeaderCrc;
			const GopKey key = reseal ? tapeloop::peekAudioGopKey(audioChunk).value_or(GopKey{}) : keys[g];
			const AudioBlocks audio = tapeloop::decodeAudioChunk(audioChunk, audioCrc, key);
			requireSound(audio);
			if (!audio.empty() && !reseal) {
				require(sameAudio(sliceAudio(audio, key.firstTime, Nanoseconds::max()), slices[g]));
			}
		}
	}
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	FuzzInput input(data, size);
	const uint8_t kind = input.byte();
	switch (kind % 4) {
	case 0: {
		const std::span<const uint8_t> bytes = input.bytes(size);
		if (const std::optional<ReplayIndex> index = tapeloop::decodeManifest(bytes)) {
			requireEncodesAgain(*index, bytes);
		}
		(void)tapeloop::decodeTags(bytes);
		(void)tapeloop::decodeTagSlot(bytes);
		break;
	}
	case 1: {
		const std::span<const uint8_t> bytes = input.bytes(size);
		(void)tapeloop::decodeSegmentHeader(bytes);
		(void)tapeloop::peekGopKey(bytes);
		StoredRun run;
		run.key = tapeloop::runKeyOf(run.codec, nullptr);
		uint32_t headerCrc = 0;
		for (size_t i = 0; i < 4 && 28 + i < bytes.size(); ++i) {
			headerCrc |= uint32_t{bytes[28 + i]} << (8 * i);
		}
		(void)tapeloop::decodeGopChunk(bytes, headerCrc, run);
		break;
	}
	default:
		writtenThenDamaged(input, (kind & 4) != 0);
		break;
	}
	return 0;
}
