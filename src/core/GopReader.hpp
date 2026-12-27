// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioBlock.hpp"
#include "core/AudioSlice.hpp"
#include "core/Gop.hpp"
#include "core/GopSource.hpp"
#include "core/MediaTime.hpp"
#include "core/ReplayFormat.hpp"
#include "core/ReplayWriter.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace tapeloop {

inline constexpr size_t kDefaultGopCacheBytes = size_t{64} << 20;
// The audio of a GOP takes far less than its pictures, but the GOP before a gap in the video
// has that of the gap too. In 7.1 and as long as the longest buffer, it still fits.
inline constexpr size_t kDefaultAudioCacheBytes = size_t{24} << 20;

// The audio stored with a GOP, and as with a GOP, why it could not be read.
struct StoredAudio {
	using Blocks = std::vector<std::shared_ptr<const AudioBlock>>;

	// As decodeAudioChunk gives them. Null for a GOP without audio, and when it could not be
	// read.
	std::shared_ptr<const Blocks> blocks;
	// Empty unless it could not be read.
	std::optional<GopFailure> failure = std::nullopt;
	// For the log, in the reader's own memory: valid until its next read. Never null.
	const char *reason = "";
};

// Where the GOPs of a stored replay come from: the buffer, while it still holds the GOP,
// and otherwise the segment on disk, through a small cache of the GOPs read last. Their
// audio is read apart and has a cache of its own, so neither pushes the other out.
// Not thread-safe: whoever plays a replay owns one.
class GopReader {
public:
	struct Stats {
		uint64_t live = 0;
		uint64_t cached = 0;
		uint64_t read = 0;
		uint64_t failed = 0;
		uint64_t audioCached = 0;
		uint64_t audioRead = 0;
		uint64_t audioFailed = 0;
	};

	// The caches hold at most cacheBytes of GOPs, but always the last one read, and at most
	// audioCacheBytes of audio. Audio that takes more than that is not kept, nor is that of a
	// chunk made up of runs of a few bytes, which takes far more in memory than on disk.
	explicit GopReader(size_t cacheBytes = kDefaultGopCacheBytes, size_t audioCacheBytes = kDefaultAudioCacheBytes);

	// The GOP at index gop of the source in the replay whose manifest this is: live when
	// it has not expired, else from the cache or the segment. Damaged when the segment
	// does not hold that GOP intact, Unavailable when it could not be opened or read, or
	// memory ran out.
	GopRead read(const std::filesystem::path &manifest, const StoredSource &source, size_t gop,
		     const std::weak_ptr<const Gop> &live = {}) noexcept;
	// Whether read() would take the GOP from the cache.
	bool cached(const std::filesystem::path &manifest, const StoredSource &source, size_t gop) const noexcept;
	// The audio stored with the GOP at index gop, from the cache or the segment. Its pictures
	// are not looked at, and may be damaged when it is not. Fails as read() does. Damaged
	// audio is not looked for again while the cache remembers it.
	StoredAudio readAudio(const std::filesystem::path &manifest, const StoredSource &source, size_t gop) noexcept;

	size_t cachedBytes() const noexcept { return bytes_; }
	// What the audio in the cache takes in memory, which is more than its chunks.
	size_t cachedAudioBytes() const noexcept { return audioBytes_; }
	// What reading keeps besides the caches: as much as the largest chunk read.
	size_t scratchBytes() const noexcept { return chunk_.capacity(); }
	const Stats &stats() const noexcept { return stats_; }

private:
	struct Entry {
		std::string key;
		std::shared_ptr<const Gop> gop;
	};
	// A chunk of audio, and what the index says of the GOP it lists it for.
	struct AudioPlace {
		uint64_t offset = 0;
		uint32_t size = 0;
		uint32_t headerCrc = 0;
		uint32_t runKey = 0;
		uint32_t packetCount = 0;
		Nanoseconds firstTime{0};
		std::filesystem::path::string_type segment;

		bool operator==(const AudioPlace &) const = default;
	};
	struct AudioEntry {
		AudioPlace place;
		// Null if it is damaged.
		std::shared_ptr<const StoredAudio::Blocks> blocks;
	};
	// gopChunkSizeFromHeader or audioChunkSizeFromHeader.
	using SizeFromHeader = std::optional<uint64_t> (*)(std::span<const uint8_t>, uint32_t);

	GopRead readStored(const std::filesystem::path &manifest, const StoredSource &source, size_t gop);
	GopRead readSegment(const std::filesystem::path &segment, const StoredGop &stored, const StoredRun &run);
	StoredAudio readStoredAudio(const std::filesystem::path &manifest, const StoredSource &source, size_t gop);
	// Reads a chunk into chunk_. Says what failed, and why in reason_.
	std::optional<GopFailure> readChunk(const std::filesystem::path &segment, uint64_t offset, uint64_t size,
					    uint32_t headerCrc, SizeFromHeader sizeFromHeader);
	// Counts a failure and keeps its reason.
	GopRead failed(GopFailure failure, std::string_view reason) noexcept;
	StoredAudio audioFailed(GopFailure failure, std::string_view reason) noexcept;
	void keepReason(std::string_view reason) noexcept;
	void remember(std::string key, std::shared_ptr<const Gop> gop);
	// The blocks of the chunk of audio read last, null if it is not the one meant.
	std::shared_ptr<const StoredAudio::Blocks> decodeAudio(const AudioPlace &place) const;
	void rememberAudio(AudioEntry entry) noexcept;
	static size_t memoryOf(const AudioEntry &entry) noexcept;

	size_t limit_;
	size_t bytes_ = 0;
	// The GOP read last first.
	std::list<Entry> entries_;
	std::unordered_map<std::string, std::list<Entry>::iterator> byKey_;
	size_t audioLimit_;
	size_t audioBytes_ = 0;
	// The audio read last first.
	std::list<AudioEntry> audio_;
	// Kept from one read to the next, so reading does not allocate for it.
	std::vector<uint8_t> chunk_;
	// Why the last read that failed did.
	std::string reason_;
	Stats stats_;
};

// The GOPs of one source of a stored replay, for a decode planner: the buffer's own while
// it holds them, else read through a reader of its own.
class StoredGops final : public GopSource {
public:
	// live holds the buffer's GOPs by index, and may be shorter than the source's GOPs.
	// liveAudio is that of the clip the source was captured in, all of it or none.
	StoredGops(std::filesystem::path manifest, StoredSource source, std::vector<std::weak_ptr<const Gop>> live,
		   size_t cacheBytes = kDefaultGopCacheBytes, std::vector<LiveAudioBlock> liveAudio = {});
	// For a replay that may not be stored yet. The store holds the capture's GOPs until it
	// has set the files, so each is in the buffer or in the files; should it run out of
	// memory setting them, the library sets them at its next poll. A capture the store
	// drops never gets its files, and plays only what the buffers still hold. source may
	// be the capture's, which lists the GOPs the files list. The same goes for its audio, and
	// without any liveAudio it was captured without.
	StoredGops(std::shared_ptr<const ReplayFiles> files, StoredSource source,
		   std::vector<std::weak_ptr<const Gop>> live, size_t cacheBytes = kDefaultGopCacheBytes,
		   std::vector<LiveAudioBlock> liveAudio = {});

	size_t gopCount() const noexcept override { return source_.gops.size(); }
	size_t packetCount(size_t gop) const noexcept override { return source_.gops[gop].packetCount; }
	FrameLocation locate(Nanoseconds t) const noexcept override { return tapeloop::locate(source_, t); }
	std::vector<Nanoseconds> frameTimes() const override;
	GopRead read(size_t gop) noexcept override;
	// What ClipGops gives for the clip it was captured in, but for damage, which is silence
	// until the next GOP. A part of the span is one GOP and the gap after it: it comes from the
	// buffer while that holds all it needs, else from the GOP's chunk. Outside the clip there
	// is none.
	AudioRead readAudio(Nanoseconds from, Nanoseconds to) noexcept override;
	bool inMemory(size_t gop) const noexcept override;

	const GopReader::Stats &stats() const noexcept { return reader_.stats(); }

private:
	// Takes the files of the replay, if they are set by now.
	void takeFiles();
	// As readAudio, but throws std::bad_alloc.
	AudioRead readParts(Nanoseconds from, Nanoseconds to);
	// The audio of a span from the buffer. Empty unless that has every block it needs.
	std::optional<AudioSlice> sliceLive(Nanoseconds from, Nanoseconds to) const;
	const std::filesystem::path &manifest() const noexcept { return written_ ? written_->manifest : manifest_; }
	const StoredSource &source() const noexcept { return stored_ ? *stored_ : source_; }

	std::filesystem::path manifest_;
	StoredSource source_;
	std::vector<std::weak_ptr<const Gop>> live_;
	std::vector<LiveAudioBlock> liveAudio_;
	GopReader reader_;
	// Null once the files are taken, or when the manifest was known from the start.
	std::shared_ptr<const ReplayFiles> files_;
	// Once taken: the files, and the source as their index lists it.
	std::shared_ptr<const ReplayFiles::Files> written_;
	const StoredSource *stored_ = nullptr;
	// Reads of GOPs that are in neither the buffer nor any file yet. A planner paces them
	// at about four a second, so the last one allowed comes seconds after the library's
	// next poll, which is when files that come late are set.
	static constexpr int kMaxMissesWithoutFiles = 16;
	int missesWithoutFiles_ = 0;
	// The same for reads of audio, whose misses use up none of the GOPs'.
	int audioMissesWithoutFiles_ = 0;
};

// The most that playing a source through StoredGops may keep in memory besides what the
// buffer holds: the GOPs no longer in memory, which are read into the cache, the chunk they
// are read through, and one of the others, as the player keeps the GOP it is paused on when
// the buffer drops it. It depends on what the buffer still holds and not on what was read,
// so moving through the clip does not change it. The sizes are those the manifest gives,
// taken without looking at the disk. A manifest may come from anywhere, so a GOP counts for
// no more than the cache may hold, which is too little for a real one larger than that.
// The audio counts for as much as its cache may take of it, whichever GOPs are live: the
// buffer can let go of the audio of a GOP that it still holds. live is that of StoredGops, and
// either may be shorter than the other.
uint64_t playbackBytes(std::span<const StoredGop> gops, std::span<const std::weak_ptr<const Gop>> live,
		       size_t cacheBytes = kDefaultGopCacheBytes) noexcept;

} // namespace tapeloop
