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
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace tapeloop {

inline constexpr size_t kDefaultGopCacheBytes = size_t{64} << 20;
// The GOP before a gap in the video has the audio of the gap too. This fits one as long as the
// longest buffer, in 7.1.
inline constexpr size_t kDefaultAudioCacheBytes = size_t{24} << 20;
// What one read of audio may hold in memory, besides the chunk that it is reading. The longest
// buffer in 7.1 takes a third of it, and only files made for it take more.
inline constexpr size_t kMaxAudioReadBytes = size_t{64} << 20;
// GOPs with damaged audio that one read looks at, more than the longest buffer has.
inline constexpr size_t kMaxDamagedAudio = 1024;

struct StoredAudio {
	using Blocks = std::vector<std::shared_ptr<const AudioBlock>>;

	// Null both for a GOP without audio and after a failure.
	std::shared_ptr<const Blocks> blocks;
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

	// The cache holds at most cacheBytes of GOPs, but always the last one read. That of audio
	// holds at most audioCacheBytes, but always the last one read too, which is at most about
	// kMaxAudioReadBytes.
	explicit GopReader(size_t cacheBytes = kDefaultGopCacheBytes, size_t audioCacheBytes = kDefaultAudioCacheBytes);

	// The GOP at index gop of the source in the replay whose manifest this is: live when
	// it has not expired, else from the cache or the segment. Damaged when the segment
	// does not hold that GOP intact, Unavailable when it could not be opened or read, or
	// memory ran out.
	GopRead read(const std::filesystem::path &manifest, const StoredSource &source, size_t gop,
		     const std::weak_ptr<const Gop> &live = {}) noexcept;
	// Whether read() would take the GOP from the cache.
	bool cached(const std::filesystem::path &manifest, const StoredSource &source, size_t gop) const noexcept;
	// Fails as read() does, but does not look at the pictures: either can be damaged alone.
	StoredAudio readAudio(const std::filesystem::path &manifest, const StoredSource &source, size_t gop) noexcept;
	// The same for a caller that goes through the GOPs and so knows the time of the first frame
	// of this one, which the other finds by walking those before it.
	StoredAudio readAudio(const std::filesystem::path &manifest, const StoredSource &source, size_t gop,
			      Nanoseconds firstTime) noexcept;

	size_t cachedBytes() const noexcept { return bytes_; }
	// In memory, which is more than the size of the chunks.
	size_t cachedAudioBytes() const noexcept { return audioBytes_; }
	// What reading keeps besides the caches: as much as the largest chunk read.
	size_t scratchBytes() const noexcept { return chunk_.capacity(); }
	const Stats &stats() const noexcept { return stats_; }

private:
	struct Entry {
		std::string key;
		std::shared_ptr<const Gop> gop;
	};
	struct AudioPlace {
		uint64_t offset = 0;
		uint32_t size = 0;
		uint32_t headerCrc = 0;
		uint32_t runKey = 0;
		uint32_t packetCount = 0;
		Nanoseconds firstTime{0};
		std::filesystem::path::string_type segment;
	};
	// Any order does.
	struct PlaceBefore {
		bool operator()(const AudioPlace *a, const AudioPlace *b) const noexcept;
	};
	struct AudioEntry {
		AudioPlace place;
		// Null if it is damaged, so as not to read it again.
		std::shared_ptr<const StoredAudio::Blocks> blocks;
	};
	using SizeFromHeader = std::optional<uint64_t> (*)(std::span<const uint8_t>, uint32_t);

	GopRead readStored(const std::filesystem::path &manifest, const StoredSource &source, size_t gop);
	GopRead readSegment(const std::filesystem::path &segment, const StoredGop &stored, const StoredRun &run);
	StoredAudio readStoredAudio(const std::filesystem::path &manifest, const StoredSource &source, size_t gop,
				    Nanoseconds firstTime);
	// Leaves the chunk in chunk_, or why it failed in reason_.
	std::optional<GopFailure> readChunk(const std::filesystem::path &segment, uint64_t offset, uint64_t size,
					    uint32_t headerCrc, SizeFromHeader sizeFromHeader);
	// Counts a failure and keeps its reason.
	GopRead failed(GopFailure failure, std::string_view reason) noexcept;
	StoredAudio audioFailed(GopFailure failure, std::string_view reason) noexcept;
	void keepReason(std::string_view reason) noexcept;
	void remember(std::string key, std::shared_ptr<const Gop> gop);
	// From chunk_. Null if it is damaged or not the one meant.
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
	std::list<AudioEntry> audio_;
	// By the place in each entry. A map and not a hash table, which would keep its buckets
	// after the entries go, past the limit.
	std::map<const AudioPlace *, std::list<AudioEntry>::iterator, PlaceBefore> audioByPlace_;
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
	// be the capture's, which lists the GOPs the files list. The same goes for its audio. While
	// its last sound may still come, what liveAudio does not reach is unavailable; after that an
	// empty one means it was captured without, so it is silent until the files are set.
	StoredGops(std::shared_ptr<const ReplayFiles> files, StoredSource source,
		   std::vector<std::weak_ptr<const Gop>> live, size_t cacheBytes = kDefaultGopCacheBytes,
		   std::vector<LiveAudioBlock> liveAudio = {});

	size_t gopCount() const noexcept override { return source_.gops.size(); }
	size_t packetCount(size_t gop) const noexcept override { return source_.gops[gop].packetCount; }
	FrameLocation locate(Nanoseconds t) const noexcept override { return tapeloop::locate(source_, t); }
	std::vector<Nanoseconds> frameTimes() const override;
	GopRead read(size_t gop) noexcept override;
	// None outside the clip. Damage is silence until the next GOP, but a read ends at the first
	// GOP that takes it past kMaxAudioReadBytes, and after kMaxDamagedAudio damaged ones.
	AudioRead readAudio(Nanoseconds from, Nanoseconds to) noexcept override;
	bool inMemory(size_t gop) const noexcept override;

	const GopReader::Stats &stats() const noexcept { return reader_.stats(); }

private:
	// Takes the files of the replay, if they are set by now.
	void takeFiles();
	// Takes the audio of the replay with its last sound, if that has come by now, and looks up
	// to where there is any if it has not.
	void takeLastSound() noexcept;
	// Throws std::bad_alloc.
	AudioRead readParts(Nanoseconds from, Nanoseconds to);
	// Null if any block it needs is gone.
	std::optional<AudioSlice> sliceLive(Nanoseconds from, Nanoseconds to) const;
	const std::filesystem::path &manifest() const noexcept { return written_ ? written_->manifest : manifest_; }
	const StoredSource &source() const noexcept { return stored_ ? *stored_ : source_; }
	const std::vector<LiveAudioBlock> &liveAudio() const noexcept
	{
		return liveWithLastSound_ ? *liveWithLastSound_ : liveAudio_;
	}

	std::filesystem::path manifest_;
	StoredSource source_;
	std::vector<std::weak_ptr<const Gop>> live_;
	std::vector<LiveAudioBlock> liveAudio_;
	// Up to where a replay that waits for its last sound has any. None for one that does not.
	std::optional<Nanoseconds> soundUntil_;
	// Once the last sound is taken: the audio of all the sources, and this one's in it.
	std::shared_ptr<const std::vector<ReplayFiles::SourceAudio>> lastSound_;
	const std::vector<LiveAudioBlock> *liveWithLastSound_ = nullptr;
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
	// Apart, so that audio does not use up the tries of the GOPs.
	int audioMissesWithoutFiles_ = 0;
};

// The most that playing a source through StoredGops may keep in memory besides what the
// buffer holds: the GOPs no longer in memory, which are read into the cache, the chunk they
// are read through, and one of the others, as the player keeps the GOP it is paused on when
// the buffer drops it. It depends on what the buffer still holds and not on what was read,
// so moving through the clip does not change it. The sizes are those the manifest gives,
// taken without looking at the disk. A manifest may come from anywhere, so a GOP counts for
// no more than the cache may hold, which is too little for a real one larger than that.
// The audio counts for as much as its cache may take, whichever GOPs are live: the buffer can
// let go of a GOP's audio before the GOP. The cache keeps the last one read even when it is
// over its size, so the largest counts whole. The manifest does not tell a chunk of tiny runs,
// which counts for too little: once read it can take up to kMaxAudioReadBytes. What a read of
// audio hands out is not counted. live is that of StoredGops, and either may be shorter than
// the other.
uint64_t playbackBytes(std::span<const StoredGop> gops, std::span<const std::weak_ptr<const Gop>> live,
		       size_t cacheBytes = kDefaultGopCacheBytes) noexcept;

#ifdef TAPELOOP_COUNT_COMPARISONS
// The GOPs and the entries of the caches that readers looked at to find audio. Only the test
// project builds it.
size_t audioPlacesLookedAt() noexcept;
#endif

} // namespace tapeloop
