// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/Gop.hpp"
#include "core/ReplayFormat.hpp"
#include "core/ReplayState.hpp"
#include "core/ReplayWriter.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tapeloop {

// Tags come from files anyone can hand over, so they have limits. The length counts
// Unicode code points, which mean the same in every script where bytes do not.
inline constexpr size_t kMaxTagsPerReplay = 32;
inline constexpr size_t kMaxTags = 2000;
inline constexpr size_t kMaxTagLength = 64;

struct Replay {
	uint64_t id = 0;
	// The random id its files carry.
	ReplayId uuid{};
	std::chrono::system_clock::time_point capturedAt;
	std::string broadcast;
	ReplayState state = ReplayState::Writing;
	// Empty until stored.
	std::filesystem::path manifest;
	std::vector<ReplaySource> sources;
	// Null for a replay found on disk, which the store reads to play it, and once the
	// buffers let go of a captured one.
	std::shared_ptr<const ReplayIndex> index;
	// Per source of the index and per GOP.
	std::vector<std::vector<std::weak_ptr<const Gop>>> live;
	// Null when index is. Set by the store as soon as the files are written, for the
	// sources playing the replay to switch to before the buffers let go of its GOPs.
	std::shared_ptr<ReplayFiles> files;
	// Sorted.
	std::vector<std::string> tags;
	// Tags the library left out, past a limit or not valid, for the file to keep
	// them.
	std::vector<std::string> fileOnlyTags;
	std::string error;
};

std::vector<std::string> tagsToWrite(const Replay &replay);

// Tags of replays found on disk that were past a limit.
struct LeftOutTags {
	size_t pastReplayLimit = 0;
	size_t pastLibraryLimit = 0;
	// Valid but for their length.
	size_t tooLong = 0;
};

// The pictures of a replay live in the buffers and on disk, never here. Tags exist on
// their own, so that one can be made before any replay carries it, and are told apart
// regardless of ASCII case, the first spelling staying. A valid one is UTF-8 of up to
// kMaxTagLength without control or layout characters; blanks around it are trimmed. Not
// thread-safe: the caller owns the synchronization.
class ReplayLibrary {
public:
	// Becomes the current one, dropping any pick: the replay just captured is the one
	// to show next. Zero for a capture without frames. Nothing changes when it
	// throws.
	uint64_t addCaptured(const ReplayCapture &capture, std::string broadcast);
	// Zero when the library has it already, as when a scan comes upon a replay
	// captured since OBS started. Nothing changes when it throws. The tags left out
	// for being past a limit are added to the counts in leftOut.
	uint64_t addFound(const FoundReplay &found);
	uint64_t addFound(const FoundReplay &found, LeftOutTags &leftOut);
	// False for a replay that is not being written.
	bool stored(uint64_t id, std::filesystem::path manifest, ReplayIndex index);
	bool notSaved(uint64_t id, std::string error);
	bool remove(uint64_t id);
	void clear();
	// Lets go of the index, live and files of each replay whose GOPs are all gone
	// from the buffers, unless it is still being written. Returns how many. A stored
	// one has its index in the manifest.
	size_t releaseExpired();

	// Newest first.
	std::vector<uint64_t> list(std::string_view tag = {}) const;
	// Listed on the replay or only in its file, left out past a limit.
	std::vector<uint64_t> heldBy(std::string_view tag) const;
	// Null when absent. The pointer is valid until the library next changes.
	const Replay *find(uint64_t id) const;
	size_t size() const noexcept { return replays_.size(); }

	// Sorted.
	std::span<const std::string> tags() const noexcept { return tags_; }
	// False for a name that is not valid or exists already, or past kMaxTags.
	bool createTag(std::string_view tag);
	// Takes it off every replay too.
	bool deleteTag(std::string_view tag);
	// Creates the tag if it is new. False when it cannot be added, as when the file
	// has no room for it.
	bool addTag(uint64_t id, std::string_view tag);
	bool removeTag(uint64_t id, std::string_view tag);
	// Sorted; empty for an unknown replay.
	std::span<const std::string> tagsOf(uint64_t id) const;

	// What "Play replay" puts on air: the one picked, or else the one captured last,
	// or else the newest that is not damaged. Zero when there is none.
	uint64_t current() const noexcept;
	// False for a damaged replay too.
	bool pick(uint64_t id);
	uint64_t lastCaptured() const noexcept { return lastCaptured_; }
	void unpick() noexcept { picked_ = 0; }
	bool picked() const noexcept { return picked_ != 0; }

#ifdef TAPELOOP_COUNT_COMPARISONS
	size_t tagComparisons() const noexcept { return tagComparisons_; }
	static size_t keyComparisons() noexcept;
#endif

private:
	// Ordered rather than hashed: whoever fills the recording folder picks the ids and the
	// paths, and could pick them to share a hash.
	struct KeyLess {
		bool operator()(const ReplayId &a, const ReplayId &b) const noexcept;
		bool operator()(const std::filesystem::path &a, const std::filesystem::path &b) const noexcept;
	};
	// Two replays may share a key, and it stays until both are gone.
	template<typename Key> using KeyCounts = std::map<Key, size_t, KeyLess>;

	uint64_t add(Replay replay);
	// Where name is, or would go, in names ordered ignoring ASCII case.
	size_t indexIgnoringCase(const std::vector<std::string> &names, std::string_view name) const noexcept;
	const std::string *spellingOf(std::string_view name) const noexcept;
	std::string canonical(std::string_view tag) const;
	void insertTag(std::string name);
#ifdef TAPELOOP_COUNT_COMPARISONS
	void countComparison() const noexcept { ++tagComparisons_; }
#else
	void countComparison() const noexcept {}
#endif

	std::map<uint64_t, Replay> replays_;
	// For addFound: the ids of the replays not damaged, and the manifests of all.
	KeyCounts<ReplayId> uuids_;
	KeyCounts<std::filesystem::path> manifests_;
	std::vector<std::string> tags_;
	// tags_ ordered ignoring ASCII case, to find a name's spelling.
	std::vector<std::string> tagIndex_;
	uint64_t nextId_ = 1;
	uint64_t picked_ = 0;
	uint64_t lastCaptured_ = 0;
#ifdef TAPELOOP_COUNT_COMPARISONS
	mutable size_t tagComparisons_ = 0;
#endif
};

} // namespace tapeloop
