// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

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
// segments `data/<source key>-<sequence>.tpls` of GOP chunks, and per replay a small
// manifest `<name>.tplp` that lists the GOPs it uses with their frame times, and its
// tags. An exported replay is self-contained: one `.tplp` with the manifest's layout and
// its GOP chunks between the tag slots and the index. Everything is little-endian,
// chunks start at multiples of kReplayAlignment, and every chunk header and payload
// carries a CRC-32C. These functions only encode and decode bytes; ReplayWriter and
// GopReader read and write the files.

inline constexpr size_t kReplayAlignment = 4096;
inline constexpr uint16_t kReplayFormatMajor = 1;
inline constexpr uint16_t kReplayFormatMinor = 0;
inline constexpr size_t kChunkHeaderSize = 32;
// Offsets and sizes in a manifest.
inline constexpr uint64_t kTagSlotA = 4096;
inline constexpr uint64_t kTagSlotB = 8192;
inline constexpr size_t kTagSlotSize = 4096;
inline constexpr uint64_t kManifestIndexOffset = 12288;
inline constexpr size_t kManifestFooterSize = 64;

using ReplayId = std::array<uint8_t, 16>;

// The same for every copy of a GOP. The packet count is part of it, since the GOP still
// being encoded can be captured before it is complete.
struct GopKey {
	uint32_t runKey = 0;
	int64_t firstPts = 0;
	Nanoseconds firstTime{0};
	uint32_t packetCount = 0;

	bool operator==(const GopKey &) const = default;
};

uint32_t runKeyOf(VideoCodec codec, const CodecConfig *config) noexcept;
GopKey gopKeyOf(const Gop &gop) noexcept;

struct SegmentHeader {
	ReplayId broadcast{};
	uint32_t sequence = 0;
	std::string sourceKey;
	std::string sourceName;
};

// Throws std::length_error when the key and name do not fit.
std::vector<uint8_t> encodeSegmentHeader(const SegmentHeader &header);
std::optional<SegmentHeader> decodeSegmentHeader(std::span<const uint8_t> bytes);

// The size leaves out the padding after the chunk. A manifest keeps the header's CRC to
// check that a read finds the chunk it meant.
struct ChunkPlace {
	uint64_t offset = 0;
	uint64_t size = 0;
	uint32_t headerCrc = 0;
};

// out must hold a whole number of aligned blocks.
ChunkPlace appendRunChunk(std::vector<uint8_t> &out, uint32_t sequence, const Gop &gop);
ChunkPlace appendGopChunk(std::vector<uint8_t> &out, uint32_t sequence, const Gop &gop);
// Padding included.
uint64_t runChunkSize(const Gop &gop) noexcept;
uint64_t gopChunkSize(const Gop &gop) noexcept;

struct StoredRun {
	VideoCodec codec = VideoCodec::H264;
	Nanoseconds frameDuration{0};
	// Null when the encoder reported none.
	std::shared_ptr<const CodecConfig> config;
	uint32_t key = 0;
};

// Null unless the chunk is intact and the one the manifest means.
std::shared_ptr<const Gop> decodeGopChunk(std::span<const uint8_t> chunk, uint32_t headerCrc, const StoredRun &run);

// Header included. Empty unless this is the intact header of the GOP chunk with this CRC.
std::optional<uint64_t> gopChunkSizeFromHeader(std::span<const uint8_t> header, uint32_t headerCrc);

// From at least kChunkHeaderSize + 32 bytes. Does not check the payload's CRC.
std::optional<GopKey> peekGopKey(std::span<const uint8_t> chunkStart);

// StoredGop::segment for a GOP in the replay's own file.
inline constexpr uint32_t kOwnFile = 0xFFFFFFFF;

struct StoredGop {
	// A segment's sequence, or kOwnFile.
	uint32_t segment = 0;
	uint32_t packetCount = 0;
	uint64_t offset = 0;
	uint64_t size = 0;
	uint32_t headerCrc = 0;
	// Index into the source's runs.
	uint32_t run = 0;
};

struct StoredSource {
	std::string key;
	std::string name;
	// Frames of its GOPs outside these only serve decoding.
	Nanoseconds in{0};
	Nanoseconds out{0};
	std::vector<StoredRun> runs;
	std::vector<StoredGop> gops;
	// Of every packet of every GOP: replays have no B-frames, so decode order is
	// presentation order.
	std::vector<Nanoseconds> frameTimes;
};

// A manifest without its tags.
struct ReplayIndex {
	ReplayId id{};
	// Unix time in nanoseconds, and the OBS clock the packets are stamped with.
	int64_t capturedAtUtc = 0;
	Nanoseconds capturedAtClock{0};
	// What the capture asked for; what each source gives is its in and out.
	Nanoseconds start{0};
	Nanoseconds end{0};
	std::vector<StoredSource> sources;
};

// An index into frameTimes.
size_t firstFrameOf(const StoredSource &source, size_t gop) noexcept;
// As Clip::locate.
FrameLocation locate(const StoredSource &source, Nanoseconds t) noexcept;

bool selfContained(const ReplayIndex &index) noexcept;

// kManifestIndexOffset bytes. Throws std::invalid_argument for a replay whose GOPs are
// only partly in its own file.
std::vector<uint8_t> encodeManifestHead(const ReplayIndex &index, std::span<const std::string> tags);
// The index starts right after the head in a manifest, after the GOP chunks in a
// self-contained replay.
std::vector<uint8_t> encodeManifestTail(const ReplayIndex &index, uint64_t indexOffset);
// Throws std::invalid_argument for a self-contained replay, which needs its GOP chunks
// between the head and the tail.
std::vector<uint8_t> encodeManifest(const ReplayIndex &index, std::span<const std::string> tags);

struct IndexPlace {
	uint64_t offset = 0;
	uint64_t size = 0;
};
// footer is the file's last kManifestFooterSize bytes.
std::optional<IndexPlace> decodeManifestFooter(std::span<const uint8_t> footer, uint64_t fileSize);
// Null for a file that is not complete and intact, of this major version, or that lists a
// byte of a file in two GOPs.
std::optional<ReplayIndex> decodeManifest(std::span<const uint8_t> head, std::span<const uint8_t> indexChunk,
					  std::span<const uint8_t> footer, uint64_t fileSize);
std::optional<ReplayIndex> decodeManifest(std::span<const uint8_t> file);

struct TagSlot {
	uint64_t generation = 0;
	std::vector<std::string> tags;
};

// encodeTagSlot throws std::length_error for tags that do not fit.
bool tagsFit(std::span<const std::string> tags) noexcept;
std::vector<uint8_t> encodeTagSlot(std::span<const std::string> tags, uint64_t generation);
// Null for a slot torn or never written.
std::optional<TagSlot> decodeTagSlot(std::span<const uint8_t> slot);
// From the newer intact slot.
std::vector<std::string> decodeTags(std::span<const uint8_t> manifestHead);

// The slot that does not decode, or else the older one, so that a torn write leaves the
// other with the previous tags. When the newer one is at the last generation, which only
// a crafted file holds, both are written, at generation 1.
struct TagWrite {
	uint64_t offset = 0;
	uint64_t generation = 0;
	// The newer slot, written with the same bytes once the first write is on the disk.
	std::optional<uint64_t> then;
};
TagWrite nextTagWrite(std::span<const uint8_t> manifestHead);

} // namespace tapeloop
