// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/GopReader.hpp"

#include "core/FileIo.hpp"
#include "core/ReplayWriter.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <exception>
#include <span>
#include <system_error>
#include <utility>

namespace tapeloop {
namespace {

// The index times and cuts the replay by its frame times, so a GOP whose own times differ
// is not the one it lists, whatever its CRCs say.
bool matchesIndex(const Gop &gop, const StoredSource &source, size_t index) noexcept
{
	const std::span<const PacketRecord> packets = gop.packets();
	const size_t first = firstFrameOf(source, index);
	if (packets.size() != source.gops[index].packetCount || first > source.frameTimes.size() ||
	    packets.size() > source.frameTimes.size() - first) {
		return false;
	}
	for (size_t i = 0; i < packets.size(); ++i) {
		if (packets[i].time != source.frameTimes[first + i]) {
			return false;
		}
	}
	return true;
}

bool liesInside(const StoredGop &gop, uint64_t fileSize) noexcept
{
	return gop.offset <= fileSize && gop.size <= fileSize - gop.offset;
}

} // namespace

GopReader::GopReader(size_t cacheBytes) : limit_(cacheBytes) {}

std::shared_ptr<const Gop> GopReader::read(const std::filesystem::path &manifest, const StoredSource &source,
					   size_t gop, const std::weak_ptr<const Gop> &live)
{
	if (std::shared_ptr<const Gop> held = live.lock()) {
		++stats_.live;
		return held;
	}
	// Without a manifest, the segments' paths would be taken as relative to the working
	// folder.
	if (manifest.empty() || gop >= source.gops.size() || source.gops[gop].run >= source.runs.size()) {
		++stats_.failed;
		return nullptr;
	}
	const StoredGop &stored = source.gops[gop];
	const std::filesystem::path segment = segmentPath(manifest, source, stored.segment);
	// The header CRC tells apart chunks at one offset of segments that were written again.
	std::string key = utf8FromPath(segment);
	key += ':';
	key += std::to_string(stored.offset);
	key += ':';
	key += std::to_string(stored.headerCrc);

	if (const auto found = byKey_.find(key); found != byKey_.end()) {
		entries_.splice(entries_.begin(), entries_, found->second);
		// Another replay's index may have listed the same chunk.
		if (!matchesIndex(*found->second->gop, source, gop)) {
			++stats_.failed;
			return nullptr;
		}
		++stats_.cached;
		return found->second->gop;
	}
	std::shared_ptr<const Gop> read = readSegment(segment, stored, source.runs[stored.run]);
	if (!read || !matchesIndex(*read, source, gop)) {
		++stats_.failed;
		return nullptr;
	}
	++stats_.read;
	remember(std::move(key), read);
	return read;
}

std::shared_ptr<const Gop> GopReader::readSegment(const std::filesystem::path &segment, const StoredGop &stored,
						  const StoredRun &run)
{
	try {
		File file(segment, File::Mode::ReadOnly);
		// The size comes from the manifest, and the buffer keeps what it grows to, so it
		// is taken only when the chunk's own header, which the manifest's CRC names, has
		// it too, and the chunk lies inside the segment.
		std::array<uint8_t, kChunkHeaderSize> header{};
		if (file.readAt(stored.offset, header) != header.size() ||
		    gopChunkSizeFromHeader(header, stored.headerCrc) != stored.size) {
			return nullptr;
		}
		if (!liesInside(stored, file.size())) {
			return nullptr;
		}
		const auto chunkSize = static_cast<size_t>(stored.size);
		if (chunkSize > chunk_.capacity()) {
			// Growing by itself it could take twice what the largest chunk needs.
			chunk_.clear();
			chunk_.reserve(chunkSize);
		}
		chunk_.resize(chunkSize);
		if (file.readAt(stored.offset, chunk_) != chunk_.size()) {
			return nullptr;
		}
		std::shared_ptr<const Gop> gop = decodeGopChunk(chunk_, stored.headerCrc, run);
		if (!gop || gop->packets().size() != stored.packetCount) {
			return nullptr;
		}
		return gop;
	} catch (const std::exception &) {
		// A segment that is gone or cannot be read holds no GOP to play.
		return nullptr;
	}
}

void GopReader::remember(std::string key, std::shared_ptr<const Gop> gop)
{
	const size_t size = gop->byteSize();
	entries_.push_front({key, std::move(gop)});
	try {
		byKey_.emplace(std::move(key), entries_.begin());
	} catch (...) {
		entries_.pop_front();
		throw;
	}
	bytes_ += size;
	while (bytes_ > limit_ && entries_.size() > 1) {
		const Entry &oldest = entries_.back();
		bytes_ -= oldest.gop->byteSize();
		byKey_.erase(oldest.key);
		entries_.pop_back();
	}
}

StoredGops::StoredGops(std::filesystem::path manifest, StoredSource source, std::vector<std::weak_ptr<const Gop>> live,
		       size_t cacheBytes)
	: manifest_(std::move(manifest)),
	  source_(std::move(source)),
	  live_(std::move(live)),
	  reader_(cacheBytes)
{
}

StoredGops::StoredGops(std::shared_ptr<const ReplayFiles> files, StoredSource source,
		       std::vector<std::weak_ptr<const Gop>> live, size_t cacheBytes)
	: source_(std::move(source)),
	  live_(std::move(live)),
	  reader_(cacheBytes),
	  files_(std::move(files))
{
}

std::vector<Nanoseconds> StoredGops::frameTimes() const
{
	std::vector<Nanoseconds> times;
	for (const Nanoseconds time : source_.frameTimes) {
		if (time >= source_.in && time <= source_.out) {
			times.push_back(time);
		}
	}
	return times;
}

std::shared_ptr<const Gop> StoredGops::read(size_t gop)
{
	const std::weak_ptr<const Gop> live = gop < live_.size() ? live_[gop] : std::weak_ptr<const Gop>();
	// Held until the reader has it, so the GOP cannot go between the look at the files and
	// the read. The store holds the capture's GOPs until it has set the files, so a GOP
	// already gone finds them set, unless the store ran out of memory setting them.
	const std::shared_ptr<const Gop> held = live.lock();
	if (files_ && !held) {
		takeFiles();
	}
	return reader_.read(written_ ? written_->manifest : manifest_, stored_ ? *stored_ : source_, gop, live);
}

void StoredGops::takeFiles()
{
	std::shared_ptr<const ReplayFiles::Files> files = files_->get();
	if (!files) {
		return;
	}
	files_.reset();
	for (const StoredSource &source : files->index->sources) {
		if (source.key == source_.key) {
			stored_ = &source;
			written_ = std::move(files);
			return;
		}
	}
}

std::vector<uint64_t> readableSizes(const std::filesystem::path &manifest, const StoredSource &source)
{
	std::unordered_map<uint32_t, uint64_t> segments;
	std::vector<uint64_t> sizes;
	sizes.reserve(source.gops.size());
	for (const StoredGop &gop : source.gops) {
		const auto [segment, added] = segments.try_emplace(gop.segment, 0);
		if (added) {
			std::error_code error;
			const uint64_t size =
				std::filesystem::file_size(segmentPath(manifest, source, gop.segment), error);
			segment->second = error ? 0 : size;
		}
		sizes.push_back(liesInside(gop, segment->second) ? gop.size : 0);
	}
	return sizes;
}

uint64_t playbackBytes(std::span<const uint64_t> sizes, std::span<const std::weak_ptr<const Gop>> live,
		       size_t cacheBytes) noexcept
{
	uint64_t cached = 0;
	uint64_t largestRead = 0;
	uint64_t largestLive = 0;
	for (size_t i = 0; i < std::max(sizes.size(), live.size()); ++i) {
		if (const std::shared_ptr<const Gop> gop = i < live.size() ? live[i].lock() : nullptr) {
			largestLive = std::max<uint64_t>(largestLive, gop->byteSize());
			continue;
		}
		const uint64_t size = i < sizes.size() ? sizes[i] : 0;
		cached += std::min<uint64_t>(size, cacheBytes - cached);
		largestRead = std::max(largestRead, size);
	}
	// The cache keeps the GOP read last even when it alone is over the limit, and the chunk
	// of the largest one stays.
	return std::max(cached, largestRead) + largestRead + largestLive;
}

} // namespace tapeloop
