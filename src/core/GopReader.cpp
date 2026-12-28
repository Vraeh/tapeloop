// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/GopReader.hpp"

#include "core/FileIo.hpp"
#include "core/ReplayWriter.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <exception>
#include <limits>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>

namespace tapeloop {
namespace {

constexpr const char *kNoFiles = "it has no files yet";
constexpr const char *kSoundToCome = "its last sound has not come yet";
constexpr const char *kNotListed = "its index does not say where they are";
constexpr const char *kNoMemory = "out of memory";
constexpr const char *kNeverSaved = "it was never saved";
constexpr const char *kTooMuchAudio = "its files hold more audio than a replay can have";

#ifdef TAPELOOP_COUNT_COMPARISONS
std::atomic<size_t> &lookCount() noexcept
{
	static std::atomic<size_t> count{0};
	return count;
}

void countLooks(size_t looks) noexcept
{
	lookCount().fetch_add(looks, std::memory_order_relaxed);
}
#else
void countLooks(size_t) noexcept {}
#endif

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

// The most that the audio of a chunk of this size may take in the cache. With packets of a
// byte it takes nearly three times its chunk. A packet takes 24 bytes more there than in its
// chunk, and 216 more in readBytesOf, which is at most kMaxAudioReadBytes for what is kept, so
// a large chunk takes little more than its size. The rest is for its runs, which are few but in
// a chunk made up to have one for each packet.
uint64_t mostKeptOf(uint64_t chunkSize) noexcept
{
	static_assert(kMaxAudioChunkSize <= kMaxAudioReadBytes);
	return chunkSize + std::min(2 * chunkSize, (kMaxAudioReadBytes - chunkSize) / 9) + 4096;
}

// Somewhat more than the blocks take, whatever their chunk was, with these bytes for each packet
// besides its data.
size_t memoryOfBlocks(const StoredAudio::Blocks &blocks, size_t packetBytes) noexcept
{
	// Itself and a block that may not be full.
	constexpr size_t kRunBytes = 256;
	size_t bytes = 0;
	const AudioRun *run = nullptr;
	for (const std::shared_ptr<const AudioBlock> &block : blocks) {
		bytes += block->byteSize() + packetBytes * block->packets().size();
		if (run != &block->run()) {
			run = &block->run();
			bytes += kRunBytes + run->config.size();
		}
	}
	return bytes;
}

// What the audio of a GOP counts for in a read. A packet has its record and its share of a block,
// and its places in the lists that slicing and joining make.
size_t readBytesOf(const StoredAudio::Blocks &blocks) noexcept
{
	return memoryOfBlocks(blocks, sizeof(AudioPacketRecord) + 200);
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

GopReader::GopReader(size_t cacheBytes, size_t audioCacheBytes) : limit_(cacheBytes), audioLimit_(audioCacheBytes) {}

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
		return failed(GopFailure::Damaged, kNoFiles);
	}
	if (!lists(source, gop)) {
		return failed(GopFailure::Damaged, kNotListed);
	}
	try {
		return readStored(manifest, source, gop);
	} catch (const std::bad_alloc &) {
		return failed(GopFailure::Unavailable, kNoMemory);
	} catch (const std::exception &e) {
		return failed(GopFailure::Unavailable, e.what());
	}
}

StoredAudio GopReader::readAudio(const std::filesystem::path &manifest, const StoredSource &source, size_t gop) noexcept
{
	const size_t first = firstFrameOf(source, gop);
	countLooks(gop);
	if (first >= source.frameTimes.size()) {
		return audioFailed(GopFailure::Damaged, kNotListed);
	}
	return readAudio(manifest, source, gop, source.frameTimes[first]);
}

StoredAudio GopReader::readAudio(const std::filesystem::path &manifest, const StoredSource &source, size_t gop,
				 Nanoseconds firstTime) noexcept
{
	if (manifest.empty()) {
		return audioFailed(GopFailure::Damaged, kNoFiles);
	}
	if (!lists(source, gop)) {
		return audioFailed(GopFailure::Damaged, kNotListed);
	}
	if (source.gops[gop].audioSize == 0) {
		return {};
	}
	try {
		return readStoredAudio(manifest, source, gop, firstTime);
	} catch (const std::bad_alloc &) {
		return audioFailed(GopFailure::Unavailable, kNoMemory);
	} catch (const std::exception &e) {
		return audioFailed(GopFailure::Unavailable, e.what());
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
	if (const std::optional<GopFailure> failure =
		    readChunk(segment, stored.offset, stored.size, stored.headerCrc, gopChunkSizeFromHeader)) {
		++stats_.failed;
		return {nullptr, *failure, reason_.c_str()};
	}
	std::shared_ptr<const Gop> gop = decodeGopChunk(chunk_, stored.headerCrc, run);
	if (!gop || gop->packets().size() != stored.packetCount) {
		return failed(GopFailure::Damaged, utf8FromPath(segment.filename()) + " is damaged");
	}
	return {std::move(gop)};
}

StoredAudio GopReader::readStoredAudio(const std::filesystem::path &manifest, const StoredSource &source, size_t gop,
				       Nanoseconds firstTime)
{
	const StoredGop &stored = source.gops[gop];
	const std::filesystem::path segment = segmentPath(manifest, source, stored.segment);
	const auto damaged = [&] {
		return audioFailed(GopFailure::Damaged,
				   "the audio in " + utf8FromPath(segment.filename()) + " is damaged");
	};
	AudioEntry entry;
	entry.place = {.offset = audioOffsetOf(stored),
		       .size = stored.audioSize,
		       .headerCrc = stored.audioHeaderCrc,
		       .runKey = source.runs[stored.run].key,
		       .packetCount = stored.packetCount,
		       .firstTime = firstTime,
		       .segment = segment.native()};

	if (const auto found = audioByPlace_.find(&entry.place); found != audioByPlace_.end()) {
		audio_.splice(audio_.begin(), audio_, found->second);
		const std::shared_ptr<const StoredAudio::Blocks> &blocks = found->second->blocks;
		if (!blocks) {
			return damaged();
		}
		++stats_.audioCached;
		return {blocks};
	}

	const std::optional<GopFailure> failure = readChunk(segment, entry.place.offset, entry.place.size,
							    entry.place.headerCrc, audioChunkSizeFromHeader);
	if (failure == GopFailure::Unavailable) {
		++stats_.audioFailed;
		return {nullptr, failure, reason_.c_str()};
	}
	if (!failure) {
		entry.blocks = decodeAudio(entry.place);
		// No read could have it. Only that it is damaged is kept, since the last one read stays
		// in the cache whatever it takes, and this can take several times what a read may.
		if (entry.blocks && readBytesOf(*entry.blocks) > kMaxAudioReadBytes) {
			entry.blocks = nullptr;
		}
	}
	StoredAudio read{entry.blocks};
	if (read.blocks) {
		++stats_.audioRead;
	} else {
		read = damaged();
	}
	rememberAudio(std::move(entry));
	return read;
}

std::shared_ptr<const StoredAudio::Blocks> GopReader::decodeAudio(const AudioPlace &place) const
{
	// The index does not list the pts of a GOP, so that is taken as the chunk has it.
	const std::optional<GopKey> key = peekAudioGopKey(chunk_);
	if (!key || key->runKey != place.runKey || key->packetCount != place.packetCount ||
	    key->firstTime != place.firstTime) {
		return nullptr;
	}
	StoredAudio::Blocks blocks = decodeAudioChunk(chunk_, place.headerCrc, *key);
	return blocks.empty() ? nullptr : std::make_shared<const StoredAudio::Blocks>(std::move(blocks));
}

std::optional<GopFailure> GopReader::readChunk(const std::filesystem::path &segment, uint64_t offset, uint64_t size,
					       uint32_t headerCrc, SizeFromHeader sizeFromHeader)
{
	// The name alone: the folders above it can name the user.
	const std::string name = utf8FromPath(segment.filename());
	const auto fails = [&](GopFailure failure, const std::string &reason) {
		keepReason(reason);
		return failure;
	};
	try {
		File file(segment, File::Mode::ReadOnly);
		const uint64_t fileSize = file.size();
		const auto endsBefore = [&](uint64_t bytes) {
			return offset > fileSize || bytes > fileSize - offset;
		};
		// The size comes from the manifest, and the buffer keeps what it grows to, so it
		// is taken only when the chunk's own header, which the manifest's CRC names, has
		// it too, and the chunk lies inside the segment.
		std::array<uint8_t, kChunkHeaderSize> header{};
		if (endsBefore(header.size())) {
			return fails(GopFailure::Damaged, name + " is cut short");
		}
		if (file.readAt(offset, header) != header.size()) {
			return fails(GopFailure::Unavailable, name + " gave less than it holds");
		}
		if (sizeFromHeader(header, headerCrc) != size) {
			return fails(GopFailure::Damaged, name + " is damaged");
		}
		if (endsBefore(size)) {
			return fails(GopFailure::Damaged, name + " is cut short");
		}
		const auto chunkSize = static_cast<size_t>(size);
		if (chunkSize > chunk_.capacity()) {
			// Growing by itself it could take twice what the largest chunk needs.
			chunk_.clear();
			chunk_.reserve(chunkSize);
		}
		chunk_.resize(chunkSize);
		if (file.readAt(offset, chunk_) != chunk_.size()) {
			return fails(GopFailure::Unavailable, name + " gave less than it holds");
		}
		return std::nullopt;
	} catch (const std::system_error &e) {
		return fails(GopFailure::Unavailable, name + ": " + e.code().message());
	}
}

GopRead GopReader::failed(GopFailure failure, std::string_view reason) noexcept
{
	++stats_.failed;
	keepReason(reason);
	return {nullptr, failure, reason_.c_str()};
}

StoredAudio GopReader::audioFailed(GopFailure failure, std::string_view reason) noexcept
{
	++stats_.audioFailed;
	keepReason(reason);
	return {nullptr, failure, reason_.c_str()};
}

void GopReader::keepReason(std::string_view reason) noexcept
{
	try {
		reason_ = reason;
	} catch (...) {
		// Short enough for the string's own buffer, so it needs no memory.
		reason_ = kNoMemory;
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

void GopReader::rememberAudio(AudioEntry entry) noexcept
{
	const size_t size = memoryOf(entry);
	try {
		// First on its own, so that running out of memory halfway leaves the cache as it was.
		std::list<AudioEntry> added;
		added.push_front(std::move(entry));
		audioByPlace_.emplace(&added.front().place, added.begin());
		audio_.splice(audio_.begin(), added);
	} catch (const std::bad_alloc &) {
		// Another read of it goes to the disk again, and that is all.
		return;
	}
	audioBytes_ += size;
	while (audioBytes_ > audioLimit_ && audio_.size() > 1) {
		audioBytes_ -= memoryOf(audio_.back());
		audioByPlace_.erase(&audio_.back().place);
		audio_.pop_back();
	}
}

bool GopReader::PlaceBefore::operator()(const AudioPlace *a, const AudioPlace *b) const noexcept
{
	countLooks(1);
	const auto fields = [](const AudioPlace &place) {
		return std::tie(place.offset, place.headerCrc, place.size, place.runKey, place.packetCount,
				place.firstTime, place.segment);
	};
	return fields(*a) < fields(*b);
}

size_t GopReader::memoryOf(const AudioEntry &entry) noexcept
{
	// A packet has its record and its share of a block. The entry has its place in the list and
	// in the index of it.
	constexpr size_t kPacketBytes = sizeof(AudioPacketRecord) + 8;
	constexpr size_t kEntryBytes = sizeof(AudioEntry) + 192;
	return kEntryBytes + entry.place.segment.size() * sizeof(std::filesystem::path::value_type) +
	       (entry.blocks ? memoryOfBlocks(*entry.blocks, kPacketBytes) : 0);
}

StoredGops::StoredGops(std::filesystem::path manifest, StoredSource source, std::vector<std::weak_ptr<const Gop>> live,
		       size_t cacheBytes, std::vector<LiveAudioBlock> liveAudio)
	: manifest_(std::move(manifest)),
	  source_(std::move(source)),
	  live_(std::move(live)),
	  liveAudio_(std::move(liveAudio)),
	  reader_(cacheBytes)
{
}

StoredGops::StoredGops(std::shared_ptr<const ReplayFiles> files, StoredSource source,
		       std::vector<std::weak_ptr<const Gop>> live, size_t cacheBytes,
		       std::vector<LiveAudioBlock> liveAudio)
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
			read.reason = kNeverSaved;
		}
	}
	return read;
}

AudioRead StoredGops::readAudio(Nanoseconds from, Nanoseconds to) noexcept
{
	try {
		return readParts(from, to);
	} catch (const std::bad_alloc &) {
		return {.slice = {}, .unavailable = true, .reason = kNoMemory};
	}
}

AudioRead StoredGops::readParts(Nanoseconds from, Nanoseconds to)
{
	const std::vector<Nanoseconds> &times = source_.frameTimes;
	if (source_.gops.empty() || times.empty()) {
		return {};
	}
	from = std::max(from, times.front());
	to = std::min(to, endOf(source_));
	if (files_) {
		takeLastSound();
	}
	// It ends by itself, so it uses up none of the tries of what may never come.
	if (soundUntil_ && from < to && to > *soundUntil_) {
		return {.slice = {}, .unavailable = true, .reason = kSoundToCome};
	}
	if (std::optional<AudioSlice> live = sliceLive(from, to)) {
		return {.slice = std::move(*live)};
	}

	AudioRead read;
	std::vector<AudioSlice> parts;
	size_t held = 0;
	size_t damaged = 0;
	size_t frame = 0;
	for (size_t gop = 0; gop < source_.gops.size() && frame < times.size() && times[frame] < to; ++gop) {
		const Nanoseconds firstTime = times[frame];
		const Nanoseconds start = std::max(from, firstTime);
		frame += source_.gops[gop].packetCount;
		const Nanoseconds end = frame < times.size() ? std::min(to, times[frame]) : to;
		if (start >= end) {
			continue;
		}
		// The blocks are looked at before the files: the store holds them until it has set
		// those, as it does the GOPs.
		std::optional<AudioSlice> part = sliceLive(start, end);
		if (!part && files_) {
			takeFiles();
		}
		if (!part && files_) {
			if (liveAudio().empty()) {
				return {};
			}
			if (audioMissesWithoutFiles_ < kMaxMissesWithoutFiles) {
				++audioMissesWithoutFiles_;
				return {.slice = {}, .unavailable = true, .reason = kNoFiles};
			}
			read.damaged = true;
			read.reason = kNeverSaved;
			continue;
		}
		if (!part) {
			const StoredAudio stored = reader_.readAudio(manifest(), source(), gop, firstTime);
			if (stored.failure == GopFailure::Unavailable) {
				return {.slice = {}, .unavailable = true, .reason = stored.reason};
			}
			if (stored.failure) {
				read.damaged = true;
				read.reason = stored.reason;
				if (++damaged == kMaxDamagedAudio) {
					break;
				}
				continue;
			}
			if (!stored.blocks) {
				continue;
			}
			held += readBytesOf(*stored.blocks);
			if (held > kMaxAudioReadBytes) {
				read.damaged = true;
				read.reason = kTooMuchAudio;
				break;
			}
			part = sliceAudio(*stored.blocks, start, end);
		}
		parts.push_back(std::move(*part));
	}
	read.slice = joinSlices(parts);
	return read;
}

std::optional<AudioSlice> StoredGops::sliceLive(Nanoseconds from, Nanoseconds to) const
{
	if (liveAudio().empty()) {
		return std::nullopt;
	}
	std::vector<std::shared_ptr<const AudioBlock>> held;
	for (const LiveAudioBlock &live : liveAudio()) {
		if (!live.neededBy(from, to)) {
			continue;
		}
		held.push_back(live.block.lock());
		if (!held.back()) {
			return std::nullopt;
		}
	}
	return sliceAudio(held, from, to);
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
	// The wait for it ends before the files are set.
	takeLastSound();
	files_.reset();
	for (const StoredSource &source : files->index->sources) {
		if (source.key == source_.key) {
			stored_ = &source;
			written_ = std::move(files);
			return;
		}
	}
}

void StoredGops::takeLastSound() noexcept
{
	ReplayFiles::Audio audio = files_->audio();
	soundUntil_.reset();
	if (audio.awaited) {
		soundUntil_ = Nanoseconds::min();
		for (const LiveAudioBlock &live : liveAudio_) {
			soundUntil_ = std::max(*soundUntil_, live.until);
		}
		return;
	}
	if (!audio.sources || audio.sources == lastSound_) {
		return;
	}
	for (const ReplayFiles::SourceAudio &source : *audio.sources) {
		if (source.key == source_.key) {
			liveWithLastSound_ = &source.blocks;
			lastSound_ = std::move(audio.sources);
			return;
		}
	}
}

#ifdef TAPELOOP_COUNT_COMPARISONS
size_t audioPlacesLookedAt() noexcept
{
	return lookCount().load(std::memory_order_relaxed);
}
#endif

uint64_t playbackBytes(std::span<const StoredGop> gops, std::span<const std::weak_ptr<const Gop>> live,
		       size_t cacheBytes) noexcept
{
	const auto add = [](uint64_t a, uint64_t b) {
		return a + std::min(b, std::numeric_limits<uint64_t>::max() - a);
	};
	uint64_t cached = 0;
	uint64_t cachedAudio = 0;
	uint64_t largestAudio = 0;
	uint64_t largestRead = 0;
	uint64_t largestLive = 0;
	for (size_t i = 0; i < std::max(gops.size(), live.size()); ++i) {
		// A larger one is not read.
		if (i < gops.size() && gops[i].audioSize != 0 && gops[i].audioSize <= kMaxAudioChunkSize) {
			const uint64_t kept = mostKeptOf(gops[i].audioSize);
			cachedAudio = std::min<uint64_t>(cachedAudio + kept, kDefaultAudioCacheBytes);
			largestAudio = std::max(largestAudio, kept);
			largestRead = std::max<uint64_t>(largestRead, gops[i].audioSize);
		}
		if (const std::shared_ptr<const Gop> gop = i < live.size() ? live[i].lock() : nullptr) {
			largestLive = std::max<uint64_t>(largestLive, gop->byteSize());
			continue;
		}
		const uint64_t size = i < gops.size() ? std::min<uint64_t>(gops[i].size, cacheBytes) : 0;
		cached = std::min<uint64_t>(add(cached, size), cacheBytes);
		largestRead = std::max(largestRead, size);
	}
	// The last one read is kept even when it is over the size of the cache.
	return add(add(add(cached, std::max(cachedAudio, largestAudio)), largestRead), largestLive);
}

} // namespace tapeloop
