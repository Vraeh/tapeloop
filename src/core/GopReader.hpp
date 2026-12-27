// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/Gop.hpp"
#include "core/GopSource.hpp"
#include "core/ReplayFormat.hpp"
#include "core/ReplayWriter.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <list>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace tapeloop {

inline constexpr size_t kDefaultGopCacheBytes = size_t{64} << 20;

// Reads a GOP from the buffer, while it still holds it, or else from disk. Not
// thread-safe: whoever plays a replay owns one.
class GopReader {
public:
	struct Stats {
		uint64_t live = 0;
		uint64_t cached = 0;
		uint64_t read = 0;
		uint64_t failed = 0;
	};

	// The cache keeps the last GOP read whatever its size.
	explicit GopReader(size_t cacheBytes = kDefaultGopCacheBytes);

	GopRead read(const std::filesystem::path &manifest, const StoredSource &source, size_t gop,
		     const std::weak_ptr<const Gop> &live = {}) noexcept;
	bool cached(const std::filesystem::path &manifest, const StoredSource &source, size_t gop) const noexcept;

	size_t cachedBytes() const noexcept { return bytes_; }
	size_t scratchBytes() const noexcept { return chunk_.capacity(); }
	const Stats &stats() const noexcept { return stats_; }

private:
	struct Entry {
		std::string key;
		std::shared_ptr<const Gop> gop;
	};

	GopRead readStored(const std::filesystem::path &manifest, const StoredSource &source, size_t gop);
	GopRead readSegment(const std::filesystem::path &segment, const StoredGop &stored, const StoredRun &run);
	GopRead failed(GopFailure failure, std::string_view reason) noexcept;
	void remember(std::string key, std::shared_ptr<const Gop> gop);

	size_t limit_;
	size_t bytes_ = 0;
	// Most recent first.
	std::list<Entry> entries_;
	std::unordered_map<std::string, std::list<Entry>::iterator> byKey_;
	// Kept from one read to the next, so that reading does not allocate for it.
	std::vector<uint8_t> chunk_;
	std::string reason_;
	Stats stats_;
};

// Each has a GopReader, and so a cache, of its own.
class StoredGops final : public GopSource {
public:
	// live is by GOP index, and may be shorter than the source's GOPs.
	StoredGops(std::filesystem::path manifest, StoredSource source, std::vector<std::weak_ptr<const Gop>> live,
		   size_t cacheBytes = kDefaultGopCacheBytes);
	// For a replay that may not be stored yet. The store holds the capture's GOPs
	// until it has set the files, so each is in the buffer or in the files, unless
	// the store drops the capture.
	StoredGops(std::shared_ptr<const ReplayFiles> files, StoredSource source,
		   std::vector<std::weak_ptr<const Gop>> live, size_t cacheBytes = kDefaultGopCacheBytes);

	size_t gopCount() const noexcept override { return source_.gops.size(); }
	size_t packetCount(size_t gop) const noexcept override { return source_.gops[gop].packetCount; }
	FrameLocation locate(Nanoseconds t) const noexcept override { return tapeloop::locate(source_, t); }
	std::vector<Nanoseconds> frameTimes() const override;
	GopRead read(size_t gop) noexcept override;
	bool inMemory(size_t gop) const noexcept override;

	const GopReader::Stats &stats() const noexcept { return reader_.stats(); }

private:
	void takeFiles();
	const std::filesystem::path &manifest() const noexcept { return written_ ? written_->manifest : manifest_; }
	const StoredSource &source() const noexcept { return stored_ ? *stored_ : source_; }

	std::filesystem::path manifest_;
	StoredSource source_;
	std::vector<std::weak_ptr<const Gop>> live_;
	GopReader reader_;
	// Null once the files are taken, or when the manifest was known from the start.
	std::shared_ptr<const ReplayFiles> files_;
	std::shared_ptr<const ReplayFiles::Files> written_;
	const StoredSource *stored_ = nullptr;
	// Reads of GOPs that are in neither the buffer nor any file yet. A planner paces them
	// at about four a second, so the last one allowed comes seconds after the library's
	// next poll, which is when files that come late are set.
	static constexpr int kMaxMissesWithoutFiles = 16;
	int missesWithoutFiles_ = 0;
};

// What playing a source may keep in memory besides what the buffer holds: the cache, the
// chunk it reads through, and the GOP it is paused on, which the buffer may drop. It does
// not depend on what was read, so moving through the clip does not change it. A manifest
// may come from anywhere, so a GOP counts for no more than the cache may hold, even a
// real one that is larger.
uint64_t playbackBytes(std::span<const StoredGop> gops, std::span<const std::weak_ptr<const Gop>> live,
		       size_t cacheBytes = kDefaultGopCacheBytes) noexcept;

} // namespace tapeloop
