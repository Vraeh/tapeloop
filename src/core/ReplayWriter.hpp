// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/Clip.hpp"
#include "core/FileIo.hpp"
#include "core/MediaTime.hpp"
#include "core/ReplayFormat.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace tapeloop {

ReplayId newReplayId();

// Long enough for any name OBS shows, short enough that the segment header always fits.
inline constexpr size_t kMaxSourceNameBytes = 1024;

// The clip keeps its GOPs alive until they are written.
struct CaptureSource {
	// The OBS source UUID.
	std::string key;
	std::string name;
	Clip clip;
};

struct ReplayCapture {
	ReplayId id{};
	std::filesystem::path folder;
	// Without the extension. " (2)", " (3)" and so on are added when it is taken.
	std::string stem;
	// Unix time in nanoseconds, and the OBS clock the packets are stamped with.
	int64_t capturedAtUtc = 0;
	Nanoseconds capturedAtClock{0};
	Nanoseconds start{0};
	Nanoseconds end{0};
	// Sources with an empty clip are left out.
	std::vector<CaptureSource> sources;
	std::vector<std::string> tags;
};

// Everything but where its GOPs are, which only writing tells.
ReplayIndex indexOf(const ReplayCapture &capture);

struct WrittenReplay {
	std::filesystem::path manifest;
	ReplayIndex index;
	uint64_t bytesAppended = 0;
	size_t gopsAppended = 0;
	size_t gopsShared = 0;
	// Why losing power can still lose the replay: which of its folders could not be
	// flushed, and the error.
	std::string warning;
};

// Set once the replay is written, while other threads may be playing it.
class ReplayFiles {
public:
	struct Files {
		std::filesystem::path manifest;
		std::shared_ptr<const ReplayIndex> index;
	};

	// The index is the manifest's, and not null.
	void set(std::filesystem::path manifest, std::shared_ptr<const ReplayIndex> index);
	// Null until set.
	std::shared_ptr<const Files> get() const;

private:
	mutable std::mutex mutex_;
	std::shared_ptr<const Files> files_;
};

struct ReplayWriterConfig {
	// A segment rolls over before a chunk would take it past this size; a larger chunk
	// gets a segment of its own.
	uint64_t segmentBytes = uint64_t{1} << 30;
	// Chunks are gathered into writes of about this size.
	size_t writeBytes = size_t{8} << 20;
};

// Segments are flushed before the manifest is written under a temporary name and renamed,
// so a crash loses at most the capture being written. A GOP shared by several replays is
// stored once. A writer appends only to segments it created: one from before OBS
// restarted cannot hold a GOP of the buffers, which start empty. Not thread-safe; one
// thread does all the writing.
class ReplayWriter {
public:
	explicit ReplayWriter(ReplayWriterConfig config = {});

	// Throws when the replay is not saved, and never once its manifest has its name.
	// After a failed write, later captures write their GOPs again, into new segments.
	WrittenReplay write(const ReplayCapture &capture);

	// As nextTagWrite says, so that a write cut short leaves the previous tags or the
	// new ones. Throws when it cannot write them.
	void writeTags(const std::filesystem::path &manifest, std::span<const std::string> tags);

#ifdef TAPELOOP_COUNT_LOOKUPS
	size_t knownGops() const noexcept;
#endif

private:
	struct Place {
		uint32_t segment = 0;
		uint64_t offset = 0;
		uint64_t size = 0;
		uint32_t headerCrc = 0;
	};

	struct GopKeyHash {
		size_t operator()(const GopKey &key) const noexcept;
	};

	struct Segment {
		File file;
		uint32_t sequence = 0;
		uint64_t end = 0;
		uint32_t chunks = 0;
		bool unflushed = false;
		// With a RUN chunk in this segment: key and frame duration.
		std::vector<std::pair<uint32_t, Nanoseconds>> runs;
	};

	struct SourceState {
		uint32_t nextSequence = 1;
		std::optional<Segment> open;
		std::unordered_map<GopKey, Place, GopKeyHash> written;
	};

	// Returns WrittenReplay's warning.
	std::string prepareFolder();
	SourceState &stateOf(const std::string &key);
	void writeSource(const CaptureSource &source, StoredSource &stored, WrittenReplay &written);
	Place append(SourceState &state, const CaptureSource &source, const Gop &gop, const GopKey &key);
	void writeBatch(SourceState &state);
	Segment &openSegment(SourceState &state, const CaptureSource &source);
	void retire(SourceState &state);
	void flushSegments();
	void forgetGopsBefore(Nanoseconds time);
	// Adds to the warning when the manifest's name is not durable.
	void publishManifest(const std::string &stem, std::span<const uint8_t> bytes, WrittenReplay &written);

	ReplayWriterConfig config_;
	std::filesystem::path folder_;
	ReplayId broadcast_{};
	// Folders with a new entry and not flushed yet. The next capture tries again.
	std::vector<std::filesystem::path> unflushed_;
	std::map<std::string, SourceState> sources_;
	// Rolled over during the capture being written, still to be flushed.
	std::vector<File> retired_;
	bool newSegments_ = false;
	// Gathered for the next write.
	std::vector<uint8_t> batch_;
	std::vector<std::pair<GopKey, Place>> batchGops_;
	uint64_t appended_ = 0;
};

struct ReplaySource {
	std::string key;
	std::string name;

	bool operator==(const ReplaySource &) const = default;
};

// Without the frame times, which only playing it needs (see readReplayIndex).
struct FoundReplay {
	std::filesystem::path manifest;
	std::string broadcast;
	// False when the manifest is damaged or refers to a segment that is gone; what
	// follows is then empty.
	bool intact = false;
	ReplayId id{};
	// Unix time in nanoseconds.
	int64_t capturedAtUtc = 0;
	std::vector<ReplaySource> sources;
	std::vector<std::string> tags;
};

struct ReplayScan {
	std::vector<FoundReplay> replays;
	// Left half written by a crash, and deleted by the scan.
	std::vector<std::filesystem::path> removed;
	std::vector<std::string> errors;
};

// What cannot be read is reported, never thrown.
ReplayScan scanReplays(const std::filesystem::path &base);

std::optional<ReplayIndex> readReplayIndex(const std::filesystem::path &manifest);

// For kOwnFile, the self-contained replay itself.
std::filesystem::path segmentPath(const std::filesystem::path &manifest, const StoredSource &source, uint32_t segment);

// source is an index into ReplayIndex::sources; segment may be kOwnFile.
struct SegmentFile {
	uint32_t source = 0;
	uint32_t segment = 0;

	bool operator==(const SegmentFile &) const = default;
};

// Each file once, so that a scan makes one lookup for it, however many GOPs it holds.
std::vector<SegmentFile> segmentFilesOf(const ReplayIndex &index);

bool segmentsExist(const std::filesystem::path &manifest, const ReplayIndex &index);

#ifdef TAPELOOP_COUNT_LOOKUPS
size_t segmentLookups() noexcept;
#endif

} // namespace tapeloop
