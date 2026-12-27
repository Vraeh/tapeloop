// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/GopReader.hpp"

#include "core/FileIo.hpp"
#include "core/ReplayWriter.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <exception>
#include <limits>
#include <new>
#include <span>
#include <string>
#include <string_view>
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

bool lists(const StoredSource &source, size_t gop) noexcept
{
	return gop < source.gops.size() && source.gops[gop].run < source.runs.size();
}

// The header CRC tells apart chunks at one offset of segments that were written again.
std::string cacheKey(const std::filesystem::path &segment, const StoredGop &stored)
{
	std::string key = utf8FromPath(segment);
	key += ':';
	key += std::to_string(stored.offset);
	key += ':';
	key += std::to_string(stored.headerCrc);
	return key;
}

} // namespace

GopReader::GopReader(size_t cacheBytes) : limit_(cacheBytes) {}

GopRead GopReader::read(const std::filesystem::path &manifest, const StoredSource &source, size_t gop,
			const std::weak_ptr<const Gop> &live) noexcept
{
	if (std::shared_ptr<const Gop> held = live.lock()) {
		++stats_.live;
		return {std::move(held)};
	}
	// Without a manifest, the segments' paths would be taken as relative to the working
	// folder.
	if (manifest.empty()) {
		return failed(GopFailure::Damaged, "it has no files yet");
	}
	if (!lists(source, gop)) {
		return failed(GopFailure::Damaged, "its index does not say where they are");
	}
	try {
		return readStored(manifest, source, gop);
	} catch (const std::bad_alloc &) {
		return failed(GopFailure::Unavailable, "out of memory");
	} catch (const std::exception &e) {
		return failed(GopFailure::Unavailable, e.what());
	}
}

bool GopReader::cached(const std::filesystem::path &manifest, const StoredSource &source, size_t gop) const noexcept
{
	if (manifest.empty() || !lists(source, gop)) {
		return false;
	}
	try {
		const StoredGop &stored = source.gops[gop];
		return byKey_.contains(cacheKey(segmentPath(manifest, source, stored.segment), stored));
	} catch (...) {
		return false;
	}
}

GopRead GopReader::readStored(const std::filesystem::path &manifest, const StoredSource &source, size_t gop)
{
	constexpr std::string_view kOtherTimes = "its files hold other times than its index";
	const StoredGop &stored = source.gops[gop];
	const std::filesystem::path segment = segmentPath(manifest, source, stored.segment);
	std::string key = cacheKey(segment, stored);

	if (const auto found = byKey_.find(key); found != byKey_.end()) {
		entries_.splice(entries_.begin(), entries_, found->second);
		// Another replay's index may have listed the same chunk.
		if (!matchesIndex(*found->second->gop, source, gop)) {
			return failed(GopFailure::Damaged, kOtherTimes);
		}
		++stats_.cached;
		return {found->second->gop};
	}
	GopRead read = readSegment(segment, stored, source.runs[stored.run]);
	if (!read) {
		return read;
	}
	if (!matchesIndex(*read.gop, source, gop)) {
		return failed(GopFailure::Damaged, kOtherTimes);
	}
	++stats_.read;
	try {
		remember(std::move(key), read.gop);
	} catch (const std::bad_alloc &) {
		// It plays all the same; only another read of it goes to the disk again.
		return read;
	}
	return read;
}

GopRead GopReader::readSegment(const std::filesystem::path &segment, const StoredGop &stored, const StoredRun &run)
{
	// The name alone: the folders above it can name the user.
	const std::string name = utf8FromPath(segment.filename());
	try {
		File file(segment, File::Mode::ReadOnly);
		const uint64_t fileSize = file.size();
		const auto endsBefore = [&](uint64_t size) {
			return stored.offset > fileSize || size > fileSize - stored.offset;
		};
		// The size comes from the manifest, and the buffer keeps what it grows to, so it
		// is taken only when the chunk's own header, which the manifest's CRC names, has
		// it too, and the chunk lies inside the segment.
		std::array<uint8_t, kChunkHeaderSize> header{};
		if (endsBefore(header.size())) {
			return failed(GopFailure::Damaged, name + " is cut short");
		}
		if (file.readAt(stored.offset, header) != header.size()) {
			return failed(GopFailure::Unavailable, name + " gave less than it holds");
		}
		if (gopChunkSizeFromHeader(header, stored.headerCrc) != stored.size) {
			return failed(GopFailure::Damaged, name + " is damaged");
		}
		if (endsBefore(stored.size)) {
			return failed(GopFailure::Damaged, name + " is cut short");
		}
		const auto chunkSize = static_cast<size_t>(stored.size);
		if (chunkSize > chunk_.capacity()) {
			// Growing by itself it could take twice what the largest chunk needs.
			chunk_.clear();
			chunk_.reserve(chunkSize);
		}
		chunk_.resize(chunkSize);
		if (file.readAt(stored.offset, chunk_) != chunk_.size()) {
			return failed(GopFailure::Unavailable, name + " gave less than it holds");
		}
		std::shared_ptr<const Gop> gop = decodeGopChunk(chunk_, stored.headerCrc, run);
		if (!gop || gop->packets().size() != stored.packetCount) {
			return failed(GopFailure::Damaged, name + " is damaged");
		}
		return {std::move(gop)};
	} catch (const std::system_error &e) {
		return failed(GopFailure::Unavailable, name + ": " + e.code().message());
	}
}

GopRead GopReader::failed(GopFailure failure, std::string_view reason) noexcept
{
	++stats_.failed;
	try {
		reason_ = reason;
	} catch (...) {
		// Short enough for the string's own buffer, so it needs no memory.
		reason_ = "out of memory";
	}
	return {nullptr, failure, reason_.c_str()};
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
		       size_t cacheBytes, std::vector<std::weak_ptr<const AudioBlock>> liveAudio)
	: manifest_(std::move(manifest)),
	  source_(std::move(source)),
	  live_(std::move(live)),
	  liveAudio_(std::move(liveAudio)),
	  reader_(cacheBytes)
{
}

StoredGops::StoredGops(std::shared_ptr<const ReplayFiles> files, StoredSource source,
		       std::vector<std::weak_ptr<const Gop>> live, size_t cacheBytes,
		       std::vector<std::weak_ptr<const AudioBlock>> liveAudio)
	: source_(std::move(source)),
	  live_(std::move(live)),
	  liveAudio_(std::move(liveAudio)),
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

GopRead StoredGops::read(size_t gop) noexcept
{
	const std::weak_ptr<const Gop> live = gop < live_.size() ? live_[gop] : std::weak_ptr<const Gop>();
	// Held until the reader has it, so the GOP cannot go between the look at the files and
	// the read. The store holds the capture's GOPs until it has set the files, so a GOP
	// already gone finds them set, unless the store ran out of memory setting them or
	// dropped the capture.
	const std::shared_ptr<const Gop> held = live.lock();
	if (files_ && !held) {
		takeFiles();
	}
	GopRead read = reader_.read(manifest(), source(), gop, live);
	// The library may still set the files, but a capture that could not be written never
	// gets any.
	if (!read && files_) {
		if (missesWithoutFiles_ < kMaxMissesWithoutFiles) {
			++missesWithoutFiles_;
			read.failure = GopFailure::Unavailable;
		} else {
			read.reason = "it was never saved";
		}
	}
	return read;
}

AudioRead StoredGops::readAudio(Nanoseconds from, Nanoseconds to) noexcept
{
	std::vector<std::shared_ptr<const AudioBlock>> held;
	try {
		held.reserve(liveAudio_.size());
	} catch (const std::bad_alloc &) {
		AudioRead read;
		read.unavailable = true;
		return read;
	}
	for (const std::weak_ptr<const AudioBlock> &live : liveAudio_) {
		if (std::shared_ptr<const AudioBlock> block = live.lock()) {
			held.push_back(std::move(block));
		}
	}
	return tapeloop::readAudio(held, from, to);
}

bool StoredGops::inMemory(size_t gop) const noexcept
{
	return (gop < live_.size() && !live_[gop].expired()) || reader_.cached(manifest(), source(), gop);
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

uint64_t playbackBytes(std::span<const StoredGop> gops, std::span<const std::weak_ptr<const Gop>> live,
		       size_t cacheBytes) noexcept
{
	const auto add = [](uint64_t a, uint64_t b) {
		return a + std::min(b, std::numeric_limits<uint64_t>::max() - a);
	};
	uint64_t cached = 0;
	uint64_t largestRead = 0;
	uint64_t largestLive = 0;
	for (size_t i = 0; i < std::max(gops.size(), live.size()); ++i) {
		if (const std::shared_ptr<const Gop> gop = i < live.size() ? live[i].lock() : nullptr) {
			largestLive = std::max<uint64_t>(largestLive, gop->byteSize());
			continue;
		}
		const uint64_t size = i < gops.size() ? std::min<uint64_t>(gops[i].size, cacheBytes) : 0;
		cached = std::min<uint64_t>(add(cached, size), cacheBytes);
		largestRead = std::max(largestRead, size);
	}
	return add(add(cached, largestRead), largestLive);
}

} // namespace tapeloop
