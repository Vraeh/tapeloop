// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/ReplayFormat.hpp"

#include "core/AudioRing.hpp"
#include "core/Crc32c.hpp"
#include "core/ReplayNames.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>

namespace tapeloop {
namespace {

constexpr std::array<uint8_t, 8> kSegmentMagic = {0x54, 0x50, 0x4C, 0x53, 0x0D, 0x0A, 0x1A, 0x0A};
constexpr std::array<uint8_t, 8> kManifestMagic = {0x54, 0x50, 0x4C, 0x50, 0x0D, 0x0A, 0x1A, 0x0A};
constexpr std::array<uint8_t, 8> kFooterMagic = {'T', 'P', 'L', 'P', 'T', 'A', 'I', 'L'};
constexpr size_t kSegmentStringsOffset = 64;
constexpr size_t kManifestHeaderSize = 64;
constexpr size_t kGopHeadSize = 32;
constexpr size_t kPacketEntrySize = 32;
constexpr size_t kAudioHeadSize = 44;
constexpr size_t kAudioEntrySize = 16;
constexpr size_t kRunHeadSize = 24;
constexpr size_t kIndexHeadSize = 40;
constexpr size_t kSourceEntrySize = 48;
constexpr size_t kRunEntrySize = 32;
constexpr size_t kGopEntrySize = 40;
constexpr size_t kTagSlotHeadSize = 32;
constexpr size_t kTagRecordHeadSize = 8;
constexpr uint16_t kTagRecord = 1;
// The manifest refers to segments for its GOPs; an exported replay that holds them
// itself will clear it.
constexpr uint32_t kFlagSegments = 1;
// In the head of the index, for a tool that only wants to know whether there is any audio.
// It is not read: the entries of the GOPs say which have it.
constexpr uint32_t kIndexHasAudio = 1;
// The configuration as the encoder gave it (Annex B for H.264 and HEVC).
constexpr uint32_t kConfigAsGiven = 1;
constexpr uint16_t kPacketKeyframe = 1;
constexpr uint16_t kAudioPreroll = 1;
// What a run of audio takes in memory besides its packets and its configuration, and a packet
// besides its data, roughly.
constexpr uint64_t kAudioRunOverhead = 256;
constexpr uint64_t kAudioPacketOverhead = 48;
constexpr uint32_t kNoSource = 0xFFFFFFFF;
// The longest frame a 32-bit frame rate gives.
constexpr Nanoseconds kMaxFrameDuration = std::chrono::seconds{std::numeric_limits<int32_t>::max()};

constexpr uint32_t fourcc(std::string_view text)
{
	return uint32_t{static_cast<uint8_t>(text[0])} | uint32_t{static_cast<uint8_t>(text[1])} << 8 |
	       uint32_t{static_cast<uint8_t>(text[2])} << 16 | uint32_t{static_cast<uint8_t>(text[3])} << 24;
}

constexpr uint32_t kRunChunk = fourcc("RUN ");
constexpr uint32_t kGopChunk = fourcc("GOP ");
constexpr uint32_t kAudioChunk = fourcc("AUD ");
constexpr uint32_t kIndexChunk = fourcc("INDX");
constexpr uint32_t kTagMagic = fourcc("TPMD");

constexpr uint64_t aligned(uint64_t size)
{
	return (size + kReplayAlignment - 1) / kReplayAlignment * kReplayAlignment;
}

void put16(std::span<uint8_t> bytes, size_t at, uint16_t value)
{
	bytes[at] = static_cast<uint8_t>(value);
	bytes[at + 1] = static_cast<uint8_t>(value >> 8);
}

void put32(std::span<uint8_t> bytes, size_t at, uint32_t value)
{
	for (size_t i = 0; i < 4; ++i) {
		bytes[at + i] = static_cast<uint8_t>(value >> (8 * i));
	}
}

void put64(std::span<uint8_t> bytes, size_t at, uint64_t value)
{
	for (size_t i = 0; i < 8; ++i) {
		bytes[at + i] = static_cast<uint8_t>(value >> (8 * i));
	}
}

void putTime(std::span<uint8_t> bytes, size_t at, Nanoseconds value)
{
	put64(bytes, at, static_cast<uint64_t>(value.count()));
}

void putBytes(std::span<uint8_t> bytes, size_t at, std::span<const uint8_t> value)
{
	std::copy(value.begin(), value.end(), bytes.subspan(at, value.size()).begin());
}

std::vector<uint8_t> bytesOf(const std::string &text)
{
	return {text.begin(), text.end()};
}

uint16_t get16(std::span<const uint8_t> bytes, size_t at)
{
	return static_cast<uint16_t>(bytes[at] | bytes[at + 1] << 8);
}

uint32_t get32(std::span<const uint8_t> bytes, size_t at)
{
	uint32_t value = 0;
	for (size_t i = 0; i < 4; ++i) {
		value |= uint32_t{bytes[at + i]} << (8 * i);
	}
	return value;
}

uint64_t get64(std::span<const uint8_t> bytes, size_t at)
{
	uint64_t value = 0;
	for (size_t i = 0; i < 8; ++i) {
		value |= uint64_t{bytes[at + i]} << (8 * i);
	}
	return value;
}

Nanoseconds getTime(std::span<const uint8_t> bytes, size_t at)
{
	return Nanoseconds{static_cast<int64_t>(get64(bytes, at))};
}

std::string getString(std::span<const uint8_t> bytes, size_t at, size_t size)
{
	const std::span<const uint8_t> part = bytes.subspan(at, size);
	return {part.begin(), part.end()};
}

bool hasMagic(std::span<const uint8_t> bytes, const std::array<uint8_t, 8> &magic)
{
	return bytes.size() >= magic.size() && std::equal(magic.begin(), magic.end(), bytes.begin());
}

uint32_t codecNumber(VideoCodec codec)
{
	return codec == VideoCodec::H264 ? 1 : 2;
}

std::optional<VideoCodec> codecOfNumber(uint32_t number)
{
	switch (number) {
	case 1:
		return VideoCodec::H264;
	case 2:
		return VideoCodec::Hevc;
	default:
		return std::nullopt;
	}
}

// 2 is kept for 16-bit PCM.
uint32_t codecNumber(AudioCodec codec)
{
	switch (codec) {
	case AudioCodec::AacLc:
		return 1;
	}
	return 0;
}

std::optional<AudioCodec> audioCodecOfNumber(uint32_t number)
{
	return number == codecNumber(AudioCodec::AacLc) ? std::optional(AudioCodec::AacLc) : std::nullopt;
}

// Writes the header of the chunk whose payload is already in place at offset + 32, and
// returns where the chunk is.
ChunkPlace sealChunk(std::span<uint8_t> bytes, uint64_t offset, uint32_t type, uint32_t sequence, uint64_t payloadSize)
{
	const std::span<uint8_t> header = bytes.subspan(offset, kChunkHeaderSize);
	put32(header, 0, type);
	put32(header, 4, kChunkHeaderSize);
	put64(header, 8, payloadSize);
	put32(header, 16, kNoSource);
	put32(header, 20, sequence);
	put32(header, 24, crc32c(bytes.subspan(offset + kChunkHeaderSize, payloadSize)));
	const uint32_t headerCrc = crc32c(header.first(28));
	put32(header, 28, headerCrc);
	return {offset, kChunkHeaderSize + payloadSize, headerCrc};
}

// The payload of an intact chunk of this type, or nothing.
std::optional<std::span<const uint8_t>> chunkPayload(std::span<const uint8_t> chunk, uint32_t type)
{
	if (chunk.size() < kChunkHeaderSize || get32(chunk, 0) != type || get32(chunk, 4) != kChunkHeaderSize ||
	    crc32c(chunk.first(28)) != get32(chunk, 28)) {
		return std::nullopt;
	}
	const uint64_t payloadSize = get64(chunk, 8);
	if (payloadSize > chunk.size() - kChunkHeaderSize) {
		return std::nullopt;
	}
	const std::span<const uint8_t> payload = chunk.subspan(kChunkHeaderSize, payloadSize);
	if (crc32c(payload) != get32(chunk, 24)) {
		return std::nullopt;
	}
	return payload;
}

// The size of the chunk that this header starts, if it is intact, of this type and has this CRC.
std::optional<uint64_t> chunkSizeFromHeader(std::span<const uint8_t> header, uint32_t headerCrc, uint32_t type)
{
	if (header.size() < kChunkHeaderSize || get32(header, 0) != type || get32(header, 4) != kChunkHeaderSize ||
	    get32(header, 28) != headerCrc || crc32c(header.first(28)) != headerCrc) {
		return std::nullopt;
	}
	const uint64_t payloadSize = get64(header, 8);
	if (payloadSize > std::numeric_limits<uint64_t>::max() - kChunkHeaderSize) {
		return std::nullopt;
	}
	return kChunkHeaderSize + payloadSize;
}

// The GOP that a chunk of audio says it goes with, from its payload.
GopKey audioGopKeyAt(std::span<const uint8_t> payload)
{
	return {get32(payload, 20), static_cast<int64_t>(get64(payload, 24)), getTime(payload, 32), get32(payload, 40)};
}

// Makes room for one chunk with this payload size at the end of out, padded.
uint64_t growForChunk(std::vector<uint8_t> &out, uint64_t payloadSize)
{
	if (out.size() % kReplayAlignment != 0) {
		throw std::logic_error("chunks start at aligned offsets");
	}
	const uint64_t offset = out.size();
	out.resize(offset + aligned(kChunkHeaderSize + payloadSize));
	return offset;
}

std::span<const uint8_t> gopBytes(const Gop &gop)
{
	const std::span<const PacketRecord> packets = gop.packets();
	const PacketRecord &last = packets.back();
	// Packets lie back to back from the first one's offset.
	const std::span<const uint8_t> first = gop.packetData(0);
	return {first.data(), last.offset + last.size - packets.front().offset};
}

// Where the packet entries of a chunk of audio start in its payload.
constexpr uint64_t audioEntriesAt(uint64_t configSize)
{
	return (kAudioHeadSize + configSize + 7) / 8 * 8;
}

// The payload of the chunk of this audio, or zero if it has none.
uint64_t audioPayloadSize(const AudioSlice &audio) noexcept
{
	if (audio.empty()) {
		return 0;
	}
	const uint64_t size =
		audioEntriesAt(audio.run()->config.size()) + kAudioEntrySize * audio.packets.size() + audio.byteSize;
	return size <= kMaxAudioChunkSize - kChunkHeaderSize ? size : 0;
}

// The packet of this entry, without the place of its data.
AudioPacketRecord audioPacketAt(std::span<const uint8_t> entries, size_t index)
{
	const std::span<const uint8_t> entry = entries.subspan(kAudioEntrySize * index, kAudioEntrySize);
	return {.time = getTime(entry, 0),
		.samples = get16(entry, 12),
		.preroll = (get16(entry, 14) & kAudioPreroll) != 0,
		.size = get32(entry, 8)};
}

// Whether a packet of a slice is of another run than the one before it. Pre-roll is only there
// for the packet after it, whatever their times.
bool startsAudioRun(const AudioPacketRecord &previous, const AudioPacketRecord &packet, const AudioFormat &format)
{
	if (previous.preroll) {
		return false;
	}
	// Lengths are rounded down and times towards the start of the run. So the packet after the
	// one that plays across that start can come 1 ns before the end of it, and any other 1 ns
	// after.
	const Nanoseconds end = endTimeOf(previous, format);
	const bool goesOn = packet.time > previous.time && packet.time >= saturatingSub(end, Nanoseconds{1}) &&
			    packet.time <= saturatingAdd(end, Nanoseconds{1});
	return packet.preroll || !goesOn;
}

// Whether the packets of a chunk can all be read, looked at before any memory is taken for
// them: a chunk of kilobytes can ask for tens of megabytes, only for its last packet to be wrong.
bool validAudioPackets(std::span<const uint8_t> entries, const AudioFormat &format, uint64_t configSize,
		       uint64_t dataSize)
{
	const size_t count = entries.size() / kAudioEntrySize;
	// Each run has a configuration of its own in memory. A chunk that starts one with every
	// packet would take gigabytes.
	uint64_t overhead = kAudioPacketOverhead * count;
	AudioPacketRecord previous;
	for (size_t i = 0; i < count; ++i) {
		const AudioPacketRecord packet = audioPacketAt(entries, i);
		if (packet.samples == 0 || packet.size == 0 || packet.size > dataSize) {
			return false;
		}
		dataSize -= packet.size;
		if (i == 0 || startsAudioRun(previous, packet, format)) {
			overhead += kAudioRunOverhead + configSize;
		} else if (packet.time <= previous.time) {
			return false;
		}
		if (overhead > kMaxAudioChunkSize) {
			return false;
		}
		previous = packet;
	}
	// Pre-roll at the end has no packet that it is for.
	return dataSize == 0 && !previous.preroll;
}

// Whether the chunk with the audio of a GOP ends at this offset of its file or before.
bool audioEndsBy(const StoredGop &gop, uint64_t end)
{
	const uint64_t padding = (kReplayAlignment - gop.size % kReplayAlignment) % kReplayAlignment;
	// Taken away one by one, since adding them up could wrap around.
	uint64_t left = end;
	for (const uint64_t size : {gop.offset, gop.size, padding, uint64_t{gop.audioSize}}) {
		if (size > left) {
			return false;
		}
		left -= size;
	}
	return true;
}

// Whether no byte of a file belongs to two of the chunks the index lists, be they of GOPs or
// of their audio. The writer appends each chunk to its source's segments once and an export
// writes each once, so only a made-up index lists one twice, which an export would copy each
// time. A segment is known by the name ReplayWriter gives its file, since different keys can
// make one name. That keeps the bytes of one named file from being listed twice. It
// counts different names that open one file (letter case, Unicode forms, links) as
// different files.
bool chunksApart(const ReplayIndex &index)
{
	// Sources whose segments have one name get one number.
	std::vector<std::pair<std::string, uint32_t>> names;
	names.reserve(index.sources.size());
	size_t gopCount = 0;
	for (size_t s = 0; s < index.sources.size(); ++s) {
		names.emplace_back(safeFileName(index.sources[s].key), static_cast<uint32_t>(s));
		gopCount += index.sources[s].gops.size();
	}
	std::sort(names.begin(), names.end());
	std::vector<uint32_t> fileOf(names.size());
	uint32_t file = 0;
	for (size_t i = 0; i < names.size(); ++i) {
		if (i > 0 && names[i].first != names[i - 1].first) {
			++file;
		}
		fileOf[names[i].second] = file;
	}

	struct Place {
		uint32_t file = 0;
		uint32_t segment = 0;
		uint64_t offset = 0;
		uint64_t size = 0;
	};
	std::vector<Place> places;
	places.reserve(2 * gopCount);
	for (size_t s = 0; s < index.sources.size(); ++s) {
		for (const StoredGop &gop : index.sources[s].gops) {
			// The GOPs of a self-contained replay are all in its one file.
			const uint32_t gopFile = gop.segment == kOwnFile ? 0 : fileOf[s];
			places.push_back({gopFile, gop.segment, gop.offset, gop.size});
			if (gop.audioSize != 0) {
				places.push_back({gopFile, gop.segment, audioOffsetOf(gop), gop.audioSize});
			}
		}
	}
	std::sort(places.begin(), places.end(), [](const Place &a, const Place &b) {
		return std::tie(a.file, a.segment, a.offset) < std::tie(b.file, b.segment, b.offset);
	});
	// In order of offset, a chunk that overlaps any later one overlaps the next.
	for (size_t i = 1; i < places.size(); ++i) {
		const Place &before = places[i - 1];
		const Place &next = places[i];
		if (next.file == before.file && next.segment == before.segment &&
		    next.offset - before.offset < before.size) {
			return false;
		}
	}
	return true;
}

} // namespace

uint32_t runKeyOf(VideoCodec codec, const CodecConfig *config) noexcept
{
	const std::array<uint8_t, 1> codecByte = {static_cast<uint8_t>(codecNumber(codec))};
	const uint32_t crc = crc32c(codecByte);
	return config ? crc32c(*config, crc) : crc;
}

GopKey gopKeyOf(const Gop &gop) noexcept
{
	return {runKeyOf(gop.codec(), gop.codecConfig()), gop.packets().front().pts, gop.startTime(),
		static_cast<uint32_t>(gop.packets().size())};
}

std::vector<uint8_t> encodeSegmentHeader(const SegmentHeader &header)
{
	if (header.sourceKey.size() > 0xFFFF || header.sourceName.size() > 0xFFFF ||
	    kSegmentStringsOffset + header.sourceKey.size() + header.sourceName.size() > kReplayAlignment) {
		throw std::length_error("segment header strings too long");
	}
	std::vector<uint8_t> bytes(kReplayAlignment, 0);
	putBytes(bytes, 0, kSegmentMagic);
	put16(bytes, 8, kReplayFormatMajor);
	put16(bytes, 10, kReplayFormatMinor);
	put32(bytes, 12, static_cast<uint32_t>(kReplayAlignment));
	put32(bytes, 16, header.sequence);
	put16(bytes, 20, static_cast<uint16_t>(header.sourceKey.size()));
	put16(bytes, 22, static_cast<uint16_t>(header.sourceName.size()));
	putBytes(bytes, 24, header.broadcast);
	putBytes(bytes, kSegmentStringsOffset, bytesOf(header.sourceKey));
	putBytes(bytes, kSegmentStringsOffset + header.sourceKey.size(), bytesOf(header.sourceName));
	const size_t end = kSegmentStringsOffset + header.sourceKey.size() + header.sourceName.size();
	// Every byte up to the end of the strings but the CRC itself.
	const uint32_t crc = crc32c(std::span<const uint8_t>(bytes).subspan(60, end - 60),
				    crc32c(std::span<const uint8_t>(bytes).first(56)));
	put32(bytes, 56, crc);
	return bytes;
}

std::optional<SegmentHeader> decodeSegmentHeader(std::span<const uint8_t> bytes)
{
	if (bytes.size() < kReplayAlignment || !hasMagic(bytes, kSegmentMagic) ||
	    get16(bytes, 8) != kReplayFormatMajor || get32(bytes, 12) != kReplayAlignment) {
		return std::nullopt;
	}
	const size_t keySize = get16(bytes, 20);
	const size_t nameSize = get16(bytes, 22);
	if (kSegmentStringsOffset + keySize + nameSize > kReplayAlignment) {
		return std::nullopt;
	}
	const uint32_t crc =
		crc32c(bytes.subspan(60, kSegmentStringsOffset - 60 + keySize + nameSize), crc32c(bytes.first(56)));
	if (crc != get32(bytes, 56)) {
		return std::nullopt;
	}
	SegmentHeader header;
	std::copy_n(bytes.subspan(24, header.broadcast.size()).begin(), header.broadcast.size(),
		    header.broadcast.begin());
	header.sequence = get32(bytes, 16);
	header.sourceKey = getString(bytes, kSegmentStringsOffset, keySize);
	header.sourceName = getString(bytes, kSegmentStringsOffset + keySize, nameSize);
	return header;
}

ChunkPlace appendRunChunk(std::vector<uint8_t> &out, uint32_t sequence, const Gop &gop)
{
	const CodecConfig *config = gop.codecConfig();
	const size_t configSize = config ? config->size() : 0;
	const uint64_t offset = growForChunk(out, kRunHeadSize + configSize);
	const std::span<uint8_t> payload =
		std::span<uint8_t>(out).subspan(offset + kChunkHeaderSize, kRunHeadSize + configSize);
	put32(payload, 0, codecNumber(gop.codec()));
	put32(payload, 4, kConfigAsGiven);
	putTime(payload, 8, gop.frameDuration());
	put32(payload, 16, runKeyOf(gop.codec(), config));
	put32(payload, 20, static_cast<uint32_t>(configSize));
	if (config) {
		putBytes(payload, kRunHeadSize, *config);
	}
	return sealChunk(out, offset, kRunChunk, sequence, payload.size());
}

ChunkPlace appendGopChunk(std::vector<uint8_t> &out, uint32_t sequence, const Gop &gop)
{
	const std::span<const PacketRecord> packets = gop.packets();
	const std::span<const uint8_t> data = gopBytes(gop);
	const uint64_t payloadSize = kGopHeadSize + kPacketEntrySize * packets.size() + data.size();
	const uint64_t offset = growForChunk(out, payloadSize);
	const std::span<uint8_t> payload = std::span<uint8_t>(out).subspan(offset + kChunkHeaderSize, payloadSize);
	const GopKey key = gopKeyOf(gop);
	put32(payload, 0, key.packetCount);
	put32(payload, 4, key.runKey);
	put64(payload, 8, data.size());
	put64(payload, 16, static_cast<uint64_t>(key.firstPts));
	putTime(payload, 24, key.firstTime);
	for (size_t i = 0; i < packets.size(); ++i) {
		const size_t at = kGopHeadSize + kPacketEntrySize * i;
		put64(payload, at, static_cast<uint64_t>(packets[i].pts));
		put64(payload, at + 8, static_cast<uint64_t>(packets[i].dts));
		putTime(payload, at + 16, packets[i].time);
		put32(payload, at + 24, static_cast<uint32_t>(packets[i].size));
		put32(payload, at + 28, packets[i].keyframe ? kPacketKeyframe : 0);
	}
	putBytes(payload, kGopHeadSize + kPacketEntrySize * packets.size(), data);
	return sealChunk(out, offset, kGopChunk, sequence, payloadSize);
}

ChunkPlace appendAudioChunk(std::vector<uint8_t> &out, uint32_t sequence, const GopKey &gop, const AudioSlice &audio)
{
	const uint64_t payloadSize = audioPayloadSize(audio);
	if (payloadSize == 0) {
		return {out.size(), 0, 0};
	}
	const uint64_t offset = growForChunk(out, payloadSize);
	const std::span<uint8_t> payload = std::span<uint8_t>(out).subspan(offset + kChunkHeaderSize, payloadSize);
	const AudioRun &run = *audio.run();
	put32(payload, 0, codecNumber(run.codec));
	put32(payload, 4, run.format.sampleRate);
	put16(payload, 8, static_cast<uint16_t>(run.format.channels));
	put16(payload, 10, static_cast<uint16_t>(run.format.layout));
	put32(payload, 12, static_cast<uint32_t>(audio.packets.size()));
	put32(payload, 16, static_cast<uint32_t>(run.config.size()));
	put32(payload, 20, gop.runKey);
	put64(payload, 24, static_cast<uint64_t>(gop.firstPts));
	putTime(payload, 32, gop.firstTime);
	put32(payload, 40, gop.packetCount);
	putBytes(payload, kAudioHeadSize, run.config);
	uint64_t entryAt = audioEntriesAt(run.config.size());
	uint64_t dataAt = entryAt + kAudioEntrySize * audio.packets.size();
	static_assert(kMaxAudioPacketSamples <= std::numeric_limits<uint16_t>::max());
	for (const EncodedAudioPacket &packet : audio.packets) {
		putTime(payload, entryAt, packet.time);
		put32(payload, entryAt + 8, static_cast<uint32_t>(packet.data.size()));
		put16(payload, entryAt + 12, static_cast<uint16_t>(packet.samples));
		put16(payload, entryAt + 14, packet.preroll ? kAudioPreroll : 0);
		entryAt += kAudioEntrySize;
		putBytes(payload, dataAt, packet.data);
		dataAt += packet.data.size();
	}
	return sealChunk(out, offset, kAudioChunk, sequence, payloadSize);
}

uint64_t audioChunkSize(const AudioSlice &audio) noexcept
{
	const uint64_t payloadSize = audioPayloadSize(audio);
	return payloadSize == 0 ? 0 : aligned(kChunkHeaderSize + payloadSize);
}

uint64_t runChunkSize(const Gop &gop) noexcept
{
	const CodecConfig *config = gop.codecConfig();
	return aligned(kChunkHeaderSize + kRunHeadSize + (config ? config->size() : 0));
}

uint64_t gopChunkSize(const Gop &gop) noexcept
{
	return aligned(kChunkHeaderSize + kGopHeadSize + kPacketEntrySize * gop.packets().size() +
		       gopBytes(gop).size());
}

std::shared_ptr<const Gop> decodeGopChunk(std::span<const uint8_t> chunk, uint32_t headerCrc, const StoredRun &run)
{
	if (chunk.size() < kChunkHeaderSize || get32(chunk, 28) != headerCrc) {
		return nullptr;
	}
	const std::optional<std::span<const uint8_t>> payload = chunkPayload(chunk, kGopChunk);
	if (!payload || payload->size() < kGopHeadSize) {
		return nullptr;
	}
	const std::span<const uint8_t> bytes = *payload;
	const uint64_t count = get32(bytes, 0);
	const uint64_t dataSize = get64(bytes, 8);
	if (count == 0 || get32(bytes, 4) != run.key || count > (bytes.size() - kGopHeadSize) / kPacketEntrySize ||
	    dataSize != bytes.size() - kGopHeadSize - kPacketEntrySize * count) {
		return nullptr;
	}
	const std::span<const uint8_t> data = bytes.subspan(kGopHeadSize + kPacketEntrySize * count);
	GopBuilder builder(run.frameDuration);
	builder.setCodecConfig(run.codec, run.config);
	uint64_t offset = 0;
	Nanoseconds previous{0};
	for (uint64_t i = 0; i < count; ++i) {
		const size_t at = kGopHeadSize + kPacketEntrySize * i;
		EncodedPacket packet;
		packet.pts = static_cast<int64_t>(get64(bytes, at));
		packet.dts = static_cast<int64_t>(get64(bytes, at + 8));
		packet.time = getTime(bytes, at + 16);
		const uint64_t size = get32(bytes, at + 24);
		packet.keyframe = (get32(bytes, at + 28) & kPacketKeyframe) != 0;
		if ((i == 0 && !packet.keyframe) || (i > 0 && packet.time <= previous) ||
		    !validPacketTiming(packet.pts, packet.dts) || size > data.size() - offset) {
			return nullptr;
		}
		packet.data = data.subspan(offset, size);
		builder.append(packet);
		offset += size;
		previous = packet.time;
	}
	if (offset != data.size()) {
		return nullptr;
	}
	return builder.seal();
}

std::vector<std::shared_ptr<const AudioBlock>> decodeAudioChunk(std::span<const uint8_t> chunk, uint32_t headerCrc,
								const GopKey &gop)
{
	if (chunk.size() < kChunkHeaderSize || get32(chunk, 28) != headerCrc ||
	    get64(chunk, 8) > kMaxAudioChunkSize - kChunkHeaderSize) {
		return {};
	}
	const std::optional<std::span<const uint8_t>> payload = chunkPayload(chunk, kAudioChunk);
	if (!payload || payload->size() < kAudioHeadSize) {
		return {};
	}
	const std::span<const uint8_t> bytes = *payload;
	const std::optional<AudioCodec> codec = audioCodecOfNumber(get32(bytes, 0));
	const AudioFormat format{get32(bytes, 4), get16(bytes, 8), get16(bytes, 10)};
	const uint64_t count = get32(bytes, 12);
	const uint64_t configSize = get32(bytes, 16);
	const uint64_t entriesAt = audioEntriesAt(configSize);
	if (!codec || !format.valid() || audioGopKeyAt(bytes) != gop || count == 0 || entriesAt > bytes.size() ||
	    count > (bytes.size() - entriesAt) / kAudioEntrySize) {
		return {};
	}
	const std::span<const uint8_t> config = bytes.subspan(kAudioHeadSize, configSize);
	const std::span<const uint8_t> entries = bytes.subspan(entriesAt, kAudioEntrySize * count);
	std::span<const uint8_t> data = bytes.subspan(entriesAt + entries.size());

	std::vector<std::shared_ptr<const AudioBlock>> blocks;
	if (!validAudioPackets(entries, format, configSize, data.size())) {
		return blocks;
	}
	AudioBlockBuilder builder;
	const auto seal = [&] {
		blocks.push_back(builder.snapshot());
		builder.clear();
	};
	AudioPacketRecord previous;
	for (size_t i = 0; i < count; ++i) {
		const AudioPacketRecord packet = audioPacketAt(entries, i);
		if (i == 0 || startsAudioRun(previous, packet, format)) {
			if (i > 0) {
				seal();
			}
			size_t heard = i;
			while (audioPacketAt(entries, heard).preroll) {
				++heard;
			}
			Nanoseconds start = audioPacketAt(entries, heard).time;
			// A slice has more than one packet of pre-roll only for a run that starts in it.
			if (heard - i > 1) {
				start = std::max(start, gop.firstTime);
			}
			const bool before = packet.preroll && start < gop.firstTime;
			builder.setRun(std::make_shared<const AudioRun>(
					       AudioRun{*codec, format, {config.begin(), config.end()}, start}),
				       before ? 1 : 0);
		} else if (builder.full()) {
			seal();
		}
		builder.append({data.first(packet.size), packet.time, packet.samples, packet.preroll});
		data = data.subspan(packet.size);
		previous = packet;
	}
	seal();
	return blocks;
}

std::optional<uint64_t> gopChunkSizeFromHeader(std::span<const uint8_t> header, uint32_t headerCrc)
{
	return chunkSizeFromHeader(header, headerCrc, kGopChunk);
}

std::optional<uint64_t> audioChunkSizeFromHeader(std::span<const uint8_t> header, uint32_t headerCrc)
{
	const std::optional<uint64_t> size = chunkSizeFromHeader(header, headerCrc, kAudioChunk);
	return size && *size <= kMaxAudioChunkSize ? size : std::nullopt;
}

std::optional<GopKey> peekGopKey(std::span<const uint8_t> chunkStart)
{
	if (chunkStart.size() < kChunkHeaderSize + kGopHeadSize || get32(chunkStart, 0) != kGopChunk ||
	    crc32c(chunkStart.first(28)) != get32(chunkStart, 28) || get64(chunkStart, 8) < kGopHeadSize) {
		return std::nullopt;
	}
	const std::span<const uint8_t> head = chunkStart.subspan(kChunkHeaderSize, kGopHeadSize);
	return GopKey{get32(head, 4), static_cast<int64_t>(get64(head, 16)), getTime(head, 24), get32(head, 0)};
}

std::optional<GopKey> peekAudioGopKey(std::span<const uint8_t> chunkStart)
{
	if (chunkStart.size() < kChunkHeaderSize + kAudioHeadSize || get32(chunkStart, 0) != kAudioChunk ||
	    crc32c(chunkStart.first(28)) != get32(chunkStart, 28) || get64(chunkStart, 8) < kAudioHeadSize) {
		return std::nullopt;
	}
	return audioGopKeyAt(chunkStart.subspan(kChunkHeaderSize, kAudioHeadSize));
}

uint64_t audioOffsetOf(const StoredGop &gop) noexcept
{
	return gop.offset + aligned(gop.size);
}

size_t firstFrameOf(const StoredSource &source, size_t gop) noexcept
{
	size_t frame = 0;
	for (size_t i = 0; i < gop && i < source.gops.size(); ++i) {
		frame += source.gops[i].packetCount;
	}
	return frame;
}

Nanoseconds endOf(const StoredSource &source) noexcept
{
	const auto next = std::upper_bound(source.frameTimes.begin(), source.frameTimes.end(), source.out);
	if (next != source.frameTimes.end()) {
		return *next;
	}
	const uint32_t run = source.gops.back().run;
	return saturatingAdd(source.frameTimes.back(),
			     run < source.runs.size() ? source.runs[run].frameDuration : Nanoseconds{0});
}

FrameLocation locate(const StoredSource &source, Nanoseconds t) noexcept
{
	if (source.frameTimes.empty()) {
		return {};
	}
	t = std::clamp(t, source.in, source.out);
	const auto after = std::upper_bound(source.frameTimes.begin(), source.frameTimes.end(), t);
	size_t frame = after == source.frameTimes.begin() ? 0
							  : static_cast<size_t>(after - source.frameTimes.begin()) - 1;
	for (size_t gop = 0; gop < source.gops.size(); ++gop) {
		if (frame < source.gops[gop].packetCount) {
			return {gop, frame};
		}
		frame -= source.gops[gop].packetCount;
	}
	return {};
}

bool tagsFit(std::span<const std::string> tags) noexcept
{
	size_t size = kTagSlotHeadSize;
	for (const std::string &tag : tags) {
		if (tag.size() > kTagSlotSize || size + kTagRecordHeadSize + tag.size() > kTagSlotSize) {
			return false;
		}
		size += kTagRecordHeadSize + tag.size();
	}
	return true;
}

std::vector<uint8_t> encodeTagSlot(std::span<const std::string> tags, uint64_t generation)
{
	if (!tagsFit(tags)) {
		throw std::length_error("tags do not fit their slot");
	}
	std::vector<uint8_t> slot(kTagSlotSize, 0);
	size_t at = kTagSlotHeadSize;
	for (const std::string &tag : tags) {
		put16(slot, at, kTagRecord);
		put32(slot, at + 4, static_cast<uint32_t>(tag.size()));
		putBytes(slot, at + kTagRecordHeadSize, bytesOf(tag));
		at += kTagRecordHeadSize + tag.size();
	}
	const size_t payloadSize = at - kTagSlotHeadSize;
	put32(slot, 0, kTagMagic);
	put32(slot, 4, static_cast<uint32_t>(payloadSize));
	put64(slot, 8, generation);
	put32(slot, 16, crc32c(std::span<const uint8_t>(slot).subspan(kTagSlotHeadSize, payloadSize)));
	put32(slot, 28, crc32c(std::span<const uint8_t>(slot).first(28)));
	return slot;
}

std::optional<TagSlot> decodeTagSlot(std::span<const uint8_t> slot)
{
	if (slot.size() < kTagSlotSize || get32(slot, 0) != kTagMagic || crc32c(slot.first(28)) != get32(slot, 28)) {
		return std::nullopt;
	}
	const size_t payloadSize = get32(slot, 4);
	if (payloadSize > kTagSlotSize - kTagSlotHeadSize ||
	    crc32c(slot.subspan(kTagSlotHeadSize, payloadSize)) != get32(slot, 16)) {
		return std::nullopt;
	}
	TagSlot result;
	result.generation = get64(slot, 8);
	const size_t end = kTagSlotHeadSize + payloadSize;
	size_t at = kTagSlotHeadSize;
	while (at < end) {
		if (end - at < kTagRecordHeadSize) {
			return std::nullopt;
		}
		const uint16_t type = get16(slot, at);
		const size_t length = get32(slot, at + 4);
		if (length > end - at - kTagRecordHeadSize) {
			return std::nullopt;
		}
		// Records of other types come from a newer minor version; this one has none to
		// keep, so they are skipped.
		if (type == kTagRecord) {
			result.tags.push_back(getString(slot, at + kTagRecordHeadSize, length));
		}
		at += kTagRecordHeadSize + length;
	}
	return result;
}

std::vector<std::string> decodeTags(std::span<const uint8_t> manifestHead)
{
	if (manifestHead.size() < kManifestIndexOffset) {
		return {};
	}
	std::optional<TagSlot> a = decodeTagSlot(manifestHead.subspan(kTagSlotA, kTagSlotSize));
	std::optional<TagSlot> b = decodeTagSlot(manifestHead.subspan(kTagSlotB, kTagSlotSize));
	if (a && (!b || a->generation >= b->generation)) {
		return std::move(a->tags);
	}
	if (b) {
		return std::move(b->tags);
	}
	return {};
}

TagWrite nextTagWrite(std::span<const uint8_t> manifestHead)
{
	const auto generationAt = [&](uint64_t offset) -> std::optional<uint64_t> {
		if (manifestHead.size() < offset + kTagSlotSize) {
			return std::nullopt;
		}
		const std::optional<TagSlot> slot = decodeTagSlot(manifestHead.subspan(offset, kTagSlotSize));
		if (!slot) {
			return std::nullopt;
		}
		return slot->generation;
	};
	const std::optional<uint64_t> a = generationAt(kTagSlotA);
	const std::optional<uint64_t> b = generationAt(kTagSlotB);
	// Not generation 0 for a slot that does not decode: an intact slot at 0 would tie with
	// it and, as B, take the edit, which a torn write would then leave with no tags.
	const uint64_t older = b && (!a || *a < *b) ? kTagSlotA : kTagSlotB;
	const uint64_t newer = older == kTagSlotA ? kTagSlotB : kTagSlotA;
	const uint64_t newest = std::max(a.value_or(0), b.value_or(0));
	if (newest == std::numeric_limits<uint64_t>::max()) {
		return {older, 1, newer};
	}
	return {older, newest + 1, std::nullopt};
}

bool selfContained(const ReplayIndex &index) noexcept
{
	return !index.sources.empty() && !index.sources.front().gops.empty() &&
	       index.sources.front().gops.front().segment == kOwnFile;
}

std::vector<uint8_t> encodeManifestHead(const ReplayIndex &index, std::span<const std::string> tags)
{
	const bool own = selfContained(index);
	for (const StoredSource &source : index.sources) {
		for (const StoredGop &gop : source.gops) {
			if ((gop.segment == kOwnFile) != own) {
				throw std::invalid_argument(
					"a replay holds its GOPs either in segments or in its own file");
			}
		}
	}
	std::vector<uint8_t> head(kManifestIndexOffset, 0);
	const std::span<uint8_t> bytes(head);
	putBytes(bytes, 0, kManifestMagic);
	put16(bytes, 8, kReplayFormatMajor);
	put16(bytes, 10, kReplayFormatMinor);
	put32(bytes, 12, kManifestHeaderSize);
	put32(bytes, 16, own ? 0 : kFlagSegments);
	put32(bytes, 20, static_cast<uint32_t>(kReplayAlignment));
	putBytes(bytes, 24, index.id);
	put64(bytes, 40, static_cast<uint64_t>(index.capturedAtUtc));
	putTime(bytes, 48, index.capturedAtClock);
	put32(bytes, 56, static_cast<uint32_t>(kTagSlotSize));
	put32(bytes, 60, crc32c(bytes.first(60)));

	const std::vector<uint8_t> slot = encodeTagSlot(tags, 1);
	putBytes(bytes, kTagSlotA, slot);
	putBytes(bytes, kTagSlotB, slot);
	return head;
}

std::vector<uint8_t> encodeManifestTail(const ReplayIndex &index, uint64_t indexOffset)
{
	if (indexOffset < kManifestIndexOffset || indexOffset % kReplayAlignment != 0) {
		throw std::invalid_argument("the index starts at an aligned offset past the tag slots");
	}
	uint64_t runCount = 0;
	uint64_t gopCount = 0;
	uint64_t frameCount = 0;
	uint64_t blobSize = 0;
	bool hasAudio = false;
	for (const StoredSource &source : index.sources) {
		if (source.key.size() > 0xFFFF || source.name.size() > 0xFFFF) {
			throw std::length_error("source key or name too long");
		}
		runCount += source.runs.size();
		gopCount += source.gops.size();
		frameCount += source.frameTimes.size();
		blobSize += source.key.size() + source.name.size();
		for (const StoredRun &run : source.runs) {
			blobSize += run.config ? run.config->size() : 0;
		}
		hasAudio = hasAudio || std::any_of(source.gops.begin(), source.gops.end(),
						   [](const StoredGop &gop) { return gop.audioSize != 0; });
	}
	constexpr uint64_t kCountLimit = std::numeric_limits<uint32_t>::max();
	if (index.sources.size() > kCountLimit || runCount > kCountLimit || gopCount > kCountLimit ||
	    frameCount > kCountLimit || blobSize > kCountLimit) {
		throw std::length_error("replay index too large");
	}
	const uint64_t sourcesAt = kIndexHeadSize;
	const uint64_t runsAt = sourcesAt + kSourceEntrySize * index.sources.size();
	const uint64_t gopsAt = runsAt + kRunEntrySize * runCount;
	const uint64_t framesAt = gopsAt + kGopEntrySize * gopCount;
	const uint64_t blobAt = framesAt + 8 * frameCount;
	const uint64_t payloadSize = blobAt + blobSize;
	const uint64_t tailSize = kChunkHeaderSize + payloadSize + kManifestFooterSize;

	std::vector<uint8_t> tail(tailSize, 0);
	const std::span<uint8_t> bytes(tail);
	const std::span<uint8_t> payload = bytes.subspan(kChunkHeaderSize, payloadSize);
	put32(payload, 0, static_cast<uint32_t>(index.sources.size()));
	put32(payload, 4, static_cast<uint32_t>(runCount));
	put32(payload, 8, static_cast<uint32_t>(gopCount));
	put32(payload, 12, static_cast<uint32_t>(frameCount));
	put32(payload, 16, static_cast<uint32_t>(blobSize));
	put32(payload, 20, hasAudio ? kIndexHasAudio : 0);
	putTime(payload, 24, index.start);
	putTime(payload, 32, index.end);
	uint64_t run = 0;
	uint64_t gop = 0;
	uint64_t frame = 0;
	uint64_t blob = 0;
	const auto addToBlob = [&](std::span<const uint8_t> value) {
		const uint64_t at = blob;
		putBytes(payload, blobAt + blob, value);
		blob += value.size();
		return static_cast<uint32_t>(at);
	};
	for (size_t s = 0; s < index.sources.size(); ++s) {
		const StoredSource &source = index.sources[s];
		const uint64_t entry = sourcesAt + kSourceEntrySize * s;
		put32(payload, entry, static_cast<uint32_t>(run));
		put32(payload, entry + 4, static_cast<uint32_t>(source.runs.size()));
		put32(payload, entry + 8, static_cast<uint32_t>(gop));
		put32(payload, entry + 12, static_cast<uint32_t>(source.gops.size()));
		putTime(payload, entry + 16, source.in);
		putTime(payload, entry + 24, source.out);
		put32(payload, entry + 32, addToBlob(bytesOf(source.key)));
		put16(payload, entry + 36, static_cast<uint16_t>(source.key.size()));
		put16(payload, entry + 38, static_cast<uint16_t>(source.name.size()));
		addToBlob(bytesOf(source.name));
		put32(payload, entry + 40, static_cast<uint32_t>(frame));
		put32(payload, entry + 44, static_cast<uint32_t>(source.frameTimes.size()));
		for (const StoredRun &stored : source.runs) {
			const uint64_t at = runsAt + kRunEntrySize * run++;
			put32(payload, at, codecNumber(stored.codec));
			put32(payload, at + 4, kConfigAsGiven);
			putTime(payload, at + 8, stored.frameDuration);
			put32(payload, at + 16, stored.key);
			const std::span<const uint8_t> config = stored.config ? std::span<const uint8_t>(*stored.config)
									      : std::span<const uint8_t>();
			put32(payload, at + 20, addToBlob(config));
			put32(payload, at + 24, static_cast<uint32_t>(config.size()));
		}
		for (const StoredGop &stored : source.gops) {
			const uint64_t at = gopsAt + kGopEntrySize * gop++;
			put32(payload, at, stored.segment);
			put32(payload, at + 4, stored.packetCount);
			put64(payload, at + 8, stored.offset);
			put64(payload, at + 16, stored.size);
			put32(payload, at + 24, stored.headerCrc);
			put32(payload, at + 28, stored.run);
			put32(payload, at + 32, stored.audioSize);
			put32(payload, at + 36, stored.audioHeaderCrc);
		}
		for (const Nanoseconds time : source.frameTimes) {
			putTime(payload, framesAt + 8 * frame++, time);
		}
	}
	sealChunk(bytes, 0, kIndexChunk, 0, payloadSize);

	const std::span<uint8_t> footer = bytes.last(kManifestFooterSize);
	putBytes(footer, 0, kFooterMagic);
	put16(footer, 8, kReplayFormatMajor);
	put16(footer, 10, kReplayFormatMinor);
	put64(footer, 16, indexOffset);
	put64(footer, 24, kChunkHeaderSize + payloadSize);
	putBytes(footer, 32, index.id);
	put64(footer, 48, indexOffset + tailSize);
	put32(footer, 60, crc32c(footer.first(60)));
	return tail;
}

std::vector<uint8_t> encodeManifest(const ReplayIndex &index, std::span<const std::string> tags)
{
	if (selfContained(index)) {
		throw std::invalid_argument("a self-contained replay holds its GOP chunks before its index");
	}
	std::vector<uint8_t> file = encodeManifestHead(index, tags);
	const std::vector<uint8_t> tail = encodeManifestTail(index, kManifestIndexOffset);
	file.insert(file.end(), tail.begin(), tail.end());
	return file;
}

std::optional<IndexPlace> decodeManifestFooter(std::span<const uint8_t> footer, uint64_t fileSize)
{
	if (footer.size() != kManifestFooterSize || !hasMagic(footer, kFooterMagic) ||
	    get16(footer, 8) != kReplayFormatMajor || crc32c(footer.first(60)) != get32(footer, 60) ||
	    get64(footer, 48) != fileSize || fileSize < kManifestIndexOffset + kManifestFooterSize) {
		return std::nullopt;
	}
	const IndexPlace place{get64(footer, 16), get64(footer, 24)};
	// The index chunk ends where the footer starts.
	if (place.offset < kManifestIndexOffset || place.offset % kReplayAlignment != 0 ||
	    place.offset > fileSize - kManifestFooterSize ||
	    place.size != fileSize - kManifestFooterSize - place.offset) {
		return std::nullopt;
	}
	return place;
}

std::optional<ReplayIndex> decodeManifest(std::span<const uint8_t> file)
{
	if (file.size() < kManifestIndexOffset + kManifestFooterSize) {
		return std::nullopt;
	}
	const std::span<const uint8_t> footer = file.last(kManifestFooterSize);
	const std::optional<IndexPlace> place = decodeManifestFooter(footer, file.size());
	if (!place) {
		return std::nullopt;
	}
	return decodeManifest(file.first(kManifestIndexOffset), file.subspan(place->offset, place->size), footer,
			      file.size());
}

std::optional<ReplayIndex> decodeManifest(std::span<const uint8_t> head, std::span<const uint8_t> indexChunk,
					  std::span<const uint8_t> footer, uint64_t fileSize)
{
	// A flag this version does not know could change where the GOPs are, as the segments
	// flag does, so such a file is not read at all.
	if (head.size() != kManifestIndexOffset || !hasMagic(head, kManifestMagic) ||
	    get16(head, 8) != kReplayFormatMajor || get32(head, 12) != kManifestHeaderSize ||
	    (get32(head, 16) & ~kFlagSegments) != 0 || get32(head, 20) != kReplayAlignment ||
	    get32(head, 56) != kTagSlotSize || crc32c(head.first(60)) != get32(head, 60)) {
		return std::nullopt;
	}
	const std::optional<IndexPlace> place = decodeManifestFooter(footer, fileSize);
	// A manifest has its index right after the tag slots; a self-contained replay has its
	// GOP chunks there.
	const bool own = (get32(head, 16) & kFlagSegments) == 0;
	if (!place || indexChunk.size() != place->size || (!own && place->offset != kManifestIndexOffset) ||
	    !std::equal(footer.begin() + 32, footer.begin() + 48, head.begin() + 24)) {
		return std::nullopt;
	}
	const std::optional<std::span<const uint8_t>> found = chunkPayload(indexChunk, kIndexChunk);
	if (!found || found->size() < kIndexHeadSize || found->size() != place->size - kChunkHeaderSize) {
		return std::nullopt;
	}
	const std::span<const uint8_t> payload = *found;
	const uint64_t sourceCount = get32(payload, 0);
	const uint64_t runCount = get32(payload, 4);
	const uint64_t gopCount = get32(payload, 8);
	const uint64_t frameCount = get32(payload, 12);
	const uint64_t blobSize = get32(payload, 16);
	const uint64_t runsAt = kIndexHeadSize + kSourceEntrySize * sourceCount;
	const uint64_t gopsAt = runsAt + kRunEntrySize * runCount;
	const uint64_t framesAt = gopsAt + kGopEntrySize * gopCount;
	const uint64_t blobAt = framesAt + 8 * frameCount;
	if (blobAt + blobSize != payload.size()) {
		return std::nullopt;
	}
	const std::span<const uint8_t> blob = payload.subspan(blobAt, blobSize);
	// The blob holds each source's key and name, then the configs of its runs, in the
	// order of the tables. Read in that order, with every part right after the one before
	// and nothing left over, no byte of it is decoded twice: references that overlap would
	// let a small file decode into gigabytes.
	uint64_t blobRead = 0;
	const auto takeFromBlob = [&](uint64_t at, uint64_t size) {
		if (at != blobRead || size > blob.size() - at) {
			return false;
		}
		blobRead += size;
		return true;
	};

	ReplayIndex index;
	std::copy_n(head.subspan(24, index.id.size()).begin(), index.id.size(), index.id.begin());
	index.capturedAtUtc = static_cast<int64_t>(get64(head, 40));
	index.capturedAtClock = getTime(head, 48);
	index.start = getTime(payload, 24);
	index.end = getTime(payload, 32);
	uint64_t run = 0;
	uint64_t gop = 0;
	uint64_t frame = 0;
	for (uint64_t s = 0; s < sourceCount; ++s) {
		const uint64_t entry = kIndexHeadSize + kSourceEntrySize * s;
		const uint64_t sourceRuns = get32(payload, entry + 4);
		const uint64_t sourceGops = get32(payload, entry + 12);
		const uint64_t keyAt = get32(payload, entry + 32);
		const uint64_t keySize = get16(payload, entry + 36);
		const uint64_t nameSize = get16(payload, entry + 38);
		const uint64_t sourceFrames = get32(payload, entry + 44);
		// Sources follow each other in every table, with nothing left over.
		if (get32(payload, entry) != run || get32(payload, entry + 8) != gop ||
		    get32(payload, entry + 40) != frame || sourceRuns == 0 || sourceGops == 0 ||
		    sourceRuns > runCount - run || sourceGops > gopCount - gop || sourceFrames > frameCount - frame ||
		    !takeFromBlob(keyAt, keySize + nameSize)) {
			return std::nullopt;
		}
		StoredSource source;
		source.key = getString(blob, keyAt, keySize);
		source.name = getString(blob, keyAt + keySize, nameSize);
		source.in = getTime(payload, entry + 16);
		source.out = getTime(payload, entry + 24);
		for (uint64_t r = 0; r < sourceRuns; ++r, ++run) {
			const uint64_t at = runsAt + kRunEntrySize * run;
			const std::optional<VideoCodec> codec = codecOfNumber(get32(payload, at));
			const uint64_t configAt = get32(payload, at + 20);
			const uint64_t configSize = get32(payload, at + 24);
			const Nanoseconds frameDuration = getTime(payload, at + 8);
			if (!codec || get32(payload, at + 4) != kConfigAsGiven || !takeFromBlob(configAt, configSize) ||
			    frameDuration <= Nanoseconds{0} || frameDuration > kMaxFrameDuration) {
				return std::nullopt;
			}
			StoredRun stored;
			stored.codec = *codec;
			stored.frameDuration = frameDuration;
			stored.key = get32(payload, at + 16);
			if (configSize > 0) {
				const std::span<const uint8_t> config = blob.subspan(configAt, configSize);
				stored.config = std::make_shared<const CodecConfig>(config.begin(), config.end());
			}
			if (stored.key != runKeyOf(stored.codec, stored.config.get())) {
				return std::nullopt;
			}
			source.runs.push_back(std::move(stored));
		}
		uint64_t packets = 0;
		for (uint64_t g = 0; g < sourceGops; ++g, ++gop) {
			const uint64_t at = gopsAt + kGopEntrySize * gop;
			StoredGop stored;
			stored.segment = get32(payload, at);
			stored.packetCount = get32(payload, at + 4);
			stored.offset = get64(payload, at + 8);
			stored.size = get64(payload, at + 16);
			stored.headerCrc = get32(payload, at + 24);
			stored.run = get32(payload, at + 28);
			if (stored.packetCount == 0 || stored.run >= source.runs.size() ||
			    stored.size < kChunkHeaderSize || stored.offset % kReplayAlignment != 0 ||
			    (stored.segment == kOwnFile) != own) {
				return std::nullopt;
			}
			// Its own GOPs lie between the tag slots and the index.
			if (own && (stored.offset < kManifestIndexOffset || stored.offset > place->offset ||
				    stored.size > place->offset - stored.offset)) {
				return std::nullopt;
			}
			stored.audioSize = get32(payload, at + 32);
			if (stored.audioSize != 0) {
				stored.audioHeaderCrc = get32(payload, at + 36);
				const uint64_t end = own ? place->offset : std::numeric_limits<uint64_t>::max();
				if (stored.audioSize < kChunkHeaderSize || !audioEndsBy(stored, end)) {
					return std::nullopt;
				}
			}
			packets += stored.packetCount;
			source.gops.push_back(stored);
		}
		if (packets != sourceFrames) {
			return std::nullopt;
		}
		source.frameTimes.reserve(sourceFrames);
		for (uint64_t f = 0; f < sourceFrames; ++f, ++frame) {
			const Nanoseconds time = getTime(payload, framesAt + 8 * frame);
			if (!source.frameTimes.empty() && time <= source.frameTimes.back()) {
				return std::nullopt;
			}
			source.frameTimes.push_back(time);
		}
		// Times of a source are measured from one another, so the span of its frames
		// must fit.
		const uint64_t span = static_cast<uint64_t>(source.frameTimes.back().count()) -
				      static_cast<uint64_t>(source.frameTimes.front().count());
		if (source.in > source.out || source.in < source.frameTimes.front() ||
		    source.out > source.frameTimes.back() || span > uint64_t{std::numeric_limits<int64_t>::max()}) {
			return std::nullopt;
		}
		index.sources.push_back(std::move(source));
	}
	if (run != runCount || gop != gopCount || frame != frameCount || blobRead != blob.size() ||
	    !chunksApart(index)) {
		return std::nullopt;
	}
	return index;
}

} // namespace tapeloop
