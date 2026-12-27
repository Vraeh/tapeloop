// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioBlock.hpp"
#include "core/AudioSlice.hpp"
#include "core/Clip.hpp"
#include "core/Gop.hpp"
#include "core/MediaTime.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace tapeloop {

// The bytes of stored replays. A broadcast folder holds, per captured source, append-only
// segments `data/<source key>-<sequence>.tpls` of GOP chunks, each followed by one with its
// audio if it has any, and per replay a small manifest `<name>.tplp` that lists the GOPs it
// uses with their frame times, and its tags. An exported replay is self-contained: one
// `.tplp` with the manifest's layout, and between the tag slots and the index its GOP chunks,
// each followed by that of its audio as in a segment.
// Everything is little-endian, chunks start at multiples of kReplayAlignment, and every chunk
// header and payload carries a CRC-32C. These functions only encode and decode bytes;
// ReplayWriter and GopReader read and write the files.

inline constexpr size_t kReplayAlignment = 4096;
inline constexpr uint16_t kReplayFormatMajor = 1;
inline constexpr uint16_t kReplayFormatMinor = 1;
inline constexpr size_t kChunkHeaderSize = 32;
// Where the tag slots and the index chunk of a manifest start.
inline constexpr uint64_t kTagSlotA = 4096;
inline constexpr uint64_t kTagSlotB = 8192;
inline constexpr size_t kTagSlotSize = 4096;
inline constexpr uint64_t kManifestIndexOffset = 12288;
inline constexpr size_t kManifestFooterSize = 64;

using ReplayId = std::array<uint8_t, 16>;

// A GOP's identity, the same for every copy of it: the run it belongs to, its first
// packet, and how many packets it has, since the GOP still being encoded can be captured
// and written before it is complete.
struct GopKey {
	uint32_t runKey = 0;
	int64_t firstPts = 0;
	Nanoseconds firstTime{0};
	uint32_t packetCount = 0;

	bool operator==(const GopKey &) const = default;
};

// CRC-32C of the codec and the configuration bytes, the same for every GOP of a run.
uint32_t runKeyOf(VideoCodec codec, const CodecConfig *config) noexcept;
GopKey gopKeyOf(const Gop &gop) noexcept;

struct SegmentHeader {
	ReplayId broadcast{};
	uint32_t sequence = 0;
	std::string sourceKey;
	std::string sourceName;
};

// One aligned block, kReplayAlignment bytes. Throws std::length_error when the key and
// name do not fit.
std::vector<uint8_t> encodeSegmentHeader(const SegmentHeader &header);
std::optional<SegmentHeader> decodeSegmentHeader(std::span<const uint8_t> bytes);

// Where a chunk landed in the bytes it was appended to: its offset there, its size
// without the padding that follows it, and the CRC of its header, which a manifest keeps
// to check that a read finds the chunk it meant.
struct ChunkPlace {
	uint64_t offset = 0;
	uint64_t size = 0;
	uint32_t headerCrc = 0;
};

// Each appends one chunk, padded to the alignment, to out, which must hold a whole
// number of aligned blocks.
ChunkPlace appendRunChunk(std::vector<uint8_t> &out, uint32_t sequence, const Gop &gop);
ChunkPlace appendGopChunk(std::vector<uint8_t> &out, uint32_t sequence, const Gop &gop);
// How many bytes appendRunChunk and appendGopChunk add to out for this GOP, padding
// included.
uint64_t runChunkSize(const Gop &gop) noexcept;
uint64_t gopChunkSize(const Gop &gop) noexcept;

// The most a chunk of audio takes, header included and padding not. The audio of the longest
// GOP is a few megabytes, but a GOP before a gap in the video takes that of the gap too.
inline constexpr uint64_t kMaxAudioChunkSize = uint64_t{64} << 20;

// Appends the audio of a GOP, which goes right after the chunk of that GOP: its slice from the
// first frame of the GOP on, of packets such as an AudioRing keeps. An empty slice has no
// chunk, and neither has one that would take more than kMaxAudioChunkSize. Then nothing is
// appended and the size of the place is zero.
ChunkPlace appendAudioChunk(std::vector<uint8_t> &out, uint32_t sequence, const GopKey &gop, const AudioSlice &audio);
// How many bytes appendAudioChunk adds to out for this slice, padding included.
uint64_t audioChunkSize(const AudioSlice &audio) noexcept;

// Rebuilds the blocks of a GOP's audio from its chunk, as read from a file. Their slice from
// the first frame of the GOP to any time after the audio ends is, packet by packet, the one
// that was written. Empty when the chunk is not the one meant (another header CRC, or the
// audio of another GOP), fails a CRC, or does not hold audio that this version can read.
//
// A chunk does not say which run a packet was of, so the runs are made out from the packets.
// Pre-roll after a packet that is heard starts another run, and so does a packet that does not
// play from the end of one that is heard. A run starts with its first packet heard, so one
// that had started before the GOP starts later here. When it brings pre-roll, its first block
// has a firstIndex other than zero, which is not how many packets it had before.
std::vector<std::shared_ptr<const AudioBlock>> decodeAudioChunk(std::span<const uint8_t> chunk, uint32_t headerCrc,
								const GopKey &gop);

struct StoredRun {
	VideoCodec codec = VideoCodec::H264;
	Nanoseconds frameDuration{0};
	// Null when the encoder reported none.
	std::shared_ptr<const CodecConfig> config;
	uint32_t key = 0;
};

// Rebuilds a GOP from its chunk, as read from a segment, for the run the manifest names.
// Null when the chunk is not the one meant (another header CRC), fails a CRC, or does
// not describe a valid GOP of that run.
std::shared_ptr<const Gop> decodeGopChunk(std::span<const uint8_t> chunk, uint32_t headerCrc, const StoredRun &run);

// The size of the GOP chunk this header starts, header included, when the header is
// intact, belongs to a GOP chunk and has this CRC. The caller reads kChunkHeaderSize
// bytes.
std::optional<uint64_t> gopChunkSizeFromHeader(std::span<const uint8_t> header, uint32_t headerCrc);
// The same for a chunk of audio. One that says it takes more than kMaxAudioChunkSize has none.
std::optional<uint64_t> audioChunkSizeFromHeader(std::span<const uint8_t> header, uint32_t headerCrc);

// Reads the GOP key of a GOP chunk header and the start of its payload, without checking
// the payload CRC; the caller reads at least kChunkHeaderSize + 32 bytes. Null when the
// header fails its CRC or is not a GOP chunk.
std::optional<GopKey> peekGopKey(std::span<const uint8_t> chunkStart);
// The same for the GOP that a chunk of audio goes with. The caller reads at least
// kChunkHeaderSize + 44 bytes.
std::optional<GopKey> peekAudioGopKey(std::span<const uint8_t> chunkStart);

// The segment of a GOP that a self-contained replay holds in its own file.
inline constexpr uint32_t kOwnFile = 0xFFFFFFFF;

struct StoredGop {
	// The sequence of the segment that holds it, or kOwnFile.
	uint32_t segment = 0;
	uint32_t packetCount = 0;
	uint64_t offset = 0;
	uint64_t size = 0;
	uint32_t headerCrc = 0;
	// Index into the source's runs.
	uint32_t run = 0;
	// The size of the chunk with its audio, without the padding, and the CRC of its header.
	// Both are zero for a GOP without audio.
	uint32_t audioSize = 0;
	uint32_t audioHeaderCrc = 0;
};

// Where the chunk with the audio of a GOP starts, in the file that holds the GOP: right after
// the chunk of the GOP and its padding.
uint64_t audioOffsetOf(const StoredGop &gop) noexcept;

struct StoredSource {
	std::string key;
	std::string name;
	// The first and last frame of the clip; frames of its GOPs outside them only serve
	// decoding.
	Nanoseconds in{0};
	Nanoseconds out{0};
	std::vector<StoredRun> runs;
	std::vector<StoredGop> gops;
	// The time of every packet of every GOP, in order: replays have no B-frames, so decode
	// order is presentation order.
	std::vector<Nanoseconds> frameTimes;
};

// Everything a manifest says about a replay but its tags.
struct ReplayIndex {
	ReplayId id{};
	// Unix time in nanoseconds, and the OBS clock the packets are stamped with.
	int64_t capturedAtUtc = 0;
	Nanoseconds capturedAtClock{0};
	// The range the capture asked for, back from the capture as far as the longest window
	// of the buffers that held anything; what each source gives is its in and out.
	Nanoseconds start{0};
	Nanoseconds end{0};
	std::vector<StoredSource> sources;
};

// The first frame of GOP gop of the source, an index into frameTimes.
size_t firstFrameOf(const StoredSource &source, size_t gop) noexcept;
// As Clip::locate: the frame on screen at t, clamped to [in, out].
FrameLocation locate(const StoredSource &source, Nanoseconds t) noexcept;

// Whether the replay holds its GOPs in its own file rather than in segments.
bool selfContained(const ReplayIndex &index) noexcept;

// The header and both tag slots, kManifestIndexOffset bytes, the slots holding these tags
// at generation 1. Throws std::invalid_argument for a replay whose GOPs are only partly
// in its own file.
std::vector<uint8_t> encodeManifestHead(const ReplayIndex &index, std::span<const std::string> tags);
// The index chunk and the footer, for a file whose index starts at indexOffset: right
// after the head in a manifest, after the chunks in a self-contained replay.
std::vector<uint8_t> encodeManifestTail(const ReplayIndex &index, uint64_t indexOffset);
// A whole manifest. Throws std::invalid_argument for a self-contained replay, which needs
// its chunks between the head and the tail.
std::vector<uint8_t> encodeManifest(const ReplayIndex &index, std::span<const std::string> tags);

// Where the index chunk of a file of this size lies, from the file's last
// kManifestFooterSize bytes. Null when the footer is not intact.
struct IndexPlace {
	uint64_t offset = 0;
	uint64_t size = 0;
};
std::optional<IndexPlace> decodeManifestFooter(std::span<const uint8_t> footer, uint64_t fileSize);
// From the head, the index chunk at the place the footer gives, and the footer, which is
// all a self-contained replay needs read for its index. Null for a file that is not a
// complete and intact manifest or self-contained replay of this major version, or that
// lists a byte of a file in two chunks.
std::optional<ReplayIndex> decodeManifest(std::span<const uint8_t> head, std::span<const uint8_t> indexChunk,
					  std::span<const uint8_t> footer, uint64_t fileSize);
// The same, from the whole file.
std::optional<ReplayIndex> decodeManifest(std::span<const uint8_t> file);

struct TagSlot {
	uint64_t generation = 0;
	std::vector<std::string> tags;
};

// Whether the tags fit one tag slot; encodeTagSlot throws std::length_error for those
// that do not.
bool tagsFit(std::span<const std::string> tags) noexcept;
std::vector<uint8_t> encodeTagSlot(std::span<const std::string> tags, uint64_t generation);
// Null for a slot that is torn or was never written.
std::optional<TagSlot> decodeTagSlot(std::span<const uint8_t> slot);
// The tags of the newer intact slot, from the bytes of a manifest that hold both slots.
std::vector<std::string> decodeTags(std::span<const uint8_t> manifestHead);

// Where the next tag edit goes: a slot that does not decode, whatever generation the
// other holds, or else the one with the older generation, B on a tie, so that a torn
// write leaves the other slot with the previous tags. A newer slot at the last
// generation, which only a crafted file holds, leaves no generation that reads as newer:
// the edit then goes to the older slot and after it to the newer, both at generation 1
// as in a new manifest, so that a torn write leaves the previous tags or the new ones.
struct TagWrite {
	uint64_t offset = 0;
	uint64_t generation = 0;
	// The newer slot, written with the same bytes once the first write is on the disk.
	std::optional<uint64_t> then;
};
TagWrite nextTagWrite(std::span<const uint8_t> manifestHead);

} // namespace tapeloop
