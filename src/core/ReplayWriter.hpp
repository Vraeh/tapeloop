// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioSlice.hpp"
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

// A random id for a replay or a broadcast.
ReplayId newReplayId();

// What a replay keeps of a source's name: long enough for any name OBS shows, short enough
// that the segment header always fits.
inline constexpr size_t kMaxSourceNameBytes = 1024;

// One source of a capture. The clip keeps its GOPs alive until they are written.
struct CaptureSource {
	// Tells the sources of a broadcast apart from one capture to the next: the OBS source
	// UUID.
	std::string key;
	// As the source was named at the capture, for showing.
	std::string name;
	Clip clip;
};

struct ReplayCapture {
	ReplayId id{};
	// The broadcast folder, created if it does not exist.
	std::filesystem::path folder;
	// The manifest's file name without its extension. When a replay of the folder has it
	// already, " (2)", " (3)" and so on are added.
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

// The index of a capture before it is written: everything but where its GOPs and their audio
// are, which only writing tells. Sources with an empty clip are left out.
ReplayIndex indexOf(const ReplayCapture &capture);

struct WrittenReplay {
	std::filesystem::path manifest;
	ReplayIndex index;
	// What the capture appended to segments, and how many of its GOPs were there already. One
	// appended again for its audio counts as appended.
	uint64_t bytesAppended = 0;
	size_t gopsAppended = 0;
	size_t gopsShared = 0;
	// Why losing power can still lose the replay, though it is there like any other: which
	// of its folders could not be flushed, and the error. A folder is named with every
	// replay in it until it is flushed or forgotten: a capture into another recording
	// folder forgets it, and so does closing OBS. Empty when there is none to name.
	std::string warning;
};

// Where the files of a replay are, for one played while they are being written: set once
// they are written, and read on the threads that play it. Before that, whether its last sound
// may still come, and the audio it was cut with once it had.
class ReplayFiles {
public:
	struct Files {
		std::filesystem::path manifest;
		std::shared_ptr<const ReplayIndex> index;
	};
	struct SourceAudio {
		std::string key;
		std::vector<LiveAudioBlock> blocks;
	};
	struct Audio {
		bool awaited = false;
		// Null while the replay has no other audio than what it was captured with.
		std::shared_ptr<const std::vector<SourceAudio>> sources;
	};

	// The index is the manifest's, and not null.
	void set(std::filesystem::path manifest, std::shared_ptr<const ReplayIndex> index);
	// Null until set.
	std::shared_ptr<const Files> get() const;

	// Whoever calls this has to end the wait whatever happens: until then what is missing at
	// the end of the replay counts as audio that cannot be read just now.
	void awaitAudio() noexcept;
	// sources is all the audio of the replay, null if it keeps what it was captured with. It
	// has to be given before that goes.
	void endAudioWait(std::shared_ptr<const std::vector<SourceAudio>> sources) noexcept;
	Audio audio() const noexcept;

private:
	mutable std::mutex mutex_;
	std::shared_ptr<const Files> files_;
	Audio audio_;
};

struct ReplayWriterConfig {
	// A segment rolls over before a GOP and its audio would take it past this size; larger
	// ones get a segment of their own.
	uint64_t segmentBytes = uint64_t{1} << 30;
	// Chunks are gathered into writes of about this size.
	size_t writeBytes = size_t{8} << 20;
};

// Writes captured replays into their broadcast folder: per source, the GOPs no segment of
// the folder holds yet are appended to the source's open segment, each with the audio its
// clip has for it, every segment written to is flushed, and only then is the manifest
// written as `<stem>.tplp.part`, flushed and renamed. A crash loses at most the capture being
// written. GOPs are known by their key, so one shared by several replays is stored once,
// unless a later capture has audio for it that goes on for longer: then it is appended again
// with that, and later captures share the new copy. One too old for any buffer to hold is
// forgotten. A writer appends only to segments it created: one from before OBS restarted
// cannot hold a GOP of the buffers, which start empty. Not thread-safe; one thread does all
// the writing.
class ReplayWriter {
public:
	explicit ReplayWriter(ReplayWriterConfig config = {});

	// Throws std::invalid_argument for a capture with no frames and std::length_error for
	// tags that do not fit, both before anything is written. Throws std::system_error,
	// std::length_error or std::runtime_error when it cannot be written; the later
	// captures of its sources then write their GOPs again, into new segments. Either way
	// the replay is not saved; once its manifest has its name, nothing throws.
	WrittenReplay write(const ReplayCapture &capture);

	// Writes the tags into the manifest's older tag slot and, when the newer one holds the
	// last generation, into that one after it (see nextTagWrite), so that a write cut
	// short leaves the previous tags or the new ones. Throws std::system_error when the
	// manifest cannot be written, std::invalid_argument when it is not an intact one, and
	// std::length_error when the tags do not fit their slot.
	void writeTags(const std::filesystem::path &manifest, std::span<const std::string> tags);

#ifdef TAPELOOP_COUNT_LOOKUPS
	// How many GOPs it knows the place of, so that a test can bound them.
	size_t knownGops() const noexcept;
#endif

private:
	struct Place {
		uint32_t segment = 0;
		uint64_t offset = 0;
		uint64_t size = 0;
		uint32_t headerCrc = 0;
		// As in StoredGop.
		uint32_t audioSize = 0;
		uint32_t audioHeaderCrc = 0;
		// AudioSlice::endTime of that audio, empty if there is none.
		std::optional<Nanoseconds> audioEnd;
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
		// The runs with a RUN chunk in this segment: their key and frame duration.
		std::vector<std::pair<uint32_t, Nanoseconds>> runs;
	};

	struct SourceState {
		uint32_t nextSequence = 1;
		std::optional<Segment> open;
		std::unordered_map<GopKey, Place, GopKeyHash> written;
	};

	// Makes the folders and flushes the ones that gained an entry. Returns the warning of
	// WrittenReplay.
	std::string prepareFolder();
	SourceState &stateOf(const std::string &key);
	// Fills in where the GOPs of the source and their audio landed.
	void writeSource(const CaptureSource &source, StoredSource &stored, WrittenReplay &written);
	Place append(SourceState &state, const CaptureSource &source, const Gop &gop, const GopKey &key,
		     const AudioSlice &audio);
	void writeBatch(SourceState &state);
	Segment &openSegment(SourceState &state, const CaptureSource &source);
	void retire(SourceState &state);
	void flushSegments();
	void forgetGopsBefore(Nanoseconds time);
	// Fills in the manifest's path, and adds to the warning when its name is not durable.
	void publishManifest(const std::string &stem, std::span<const uint8_t> bytes, WrittenReplay &written);

	ReplayWriterConfig config_;
	std::filesystem::path folder_;
	ReplayId broadcast_{};
	// The folders that gained one of the replay's folders and were not flushed since. A
	// capture that fails, or that cannot flush one, leaves them to the next.
	std::vector<std::filesystem::path> unflushed_;
	std::map<std::string, SourceState> sources_;
	// Segments rolled over during the capture being written, still to be flushed.
	std::vector<File> retired_;
	bool newSegments_ = false;
	// The chunks gathered for the next write, and the GOPs they hold.
	std::vector<uint8_t> batch_;
	std::vector<std::pair<GopKey, Place>> batchGops_;
	uint64_t appended_ = 0;
};

struct ReplaySource {
	std::string key;
	std::string name;

	bool operator==(const ReplaySource &) const = default;
};

// A replay found in a broadcast folder: what a list of replays shows, without the frame
// times, which only playing it needs (see readReplayIndex).
struct FoundReplay {
	std::filesystem::path manifest;
	// The folder's name.
	std::string broadcast;
	// False for a manifest that is damaged or refers to a segment that is gone; what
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
	// Manifests and exports a crash left half written, which the scan deleted.
	std::vector<std::filesystem::path> removed;
	// What could not be read or deleted.
	std::vector<std::string> errors;
};

// Reads every broadcast folder under base, in name order; reports what it cannot read
// instead of throwing. Nothing for a base that does not exist.
ReplayScan scanReplays(const std::filesystem::path &base);

// The index of the replay whose manifest or self-contained file this is, read without the
// GOPs. Nothing when it cannot be read or is not intact.
std::optional<ReplayIndex> readReplayIndex(const std::filesystem::path &manifest);

// Where the segment of a source that a manifest refers to lives: for kOwnFile, the
// self-contained replay itself.
std::filesystem::path segmentPath(const std::filesystem::path &manifest, const StoredSource &source, uint32_t segment);

// A file that holds GOPs of a replay, as segmentPath finds it: the index of a source
// whose key names it, and its sequence or kOwnFile.
struct SegmentFile {
	uint32_t source = 0;
	uint32_t segment = 0;

	bool operator==(const SegmentFile &) const = default;
};

// Lists each file that holds GOPs of the replay once, ordered by source and sequence.
// Sources whose keys give one file name share their files, listed under the first of
// them. A scan looks up only these, so it makes one lookup per distinct file name and
// sequence the replay uses, however many GOPs refer to each. Where file names are not
// case sensitive, names that differ only in case are still looked up apart, so the
// lookups can be more than the files that exist.
std::vector<SegmentFile> segmentFilesOf(const ReplayIndex &index);

// Whether every file that holds GOPs of the replay is there.
bool segmentsExist(const std::filesystem::path &manifest, const ReplayIndex &index);

#ifdef TAPELOOP_COUNT_LOOKUPS
// The segment files scans have looked up so far, so that a test can bound what a scan
// costs without timing it. Only the core tests and fuzzers build it.
size_t segmentLookups() noexcept;
#endif

} // namespace tapeloop
