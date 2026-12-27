// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/ReplayWriter.hpp"
#include "core/SourceBuffer.hpp"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace tapeloop {

struct StoreResult {
	enum class Kind { Capture, Tags, Scan };

	uint64_t ticket = 0;
	Kind kind = Kind::Capture;
	std::string error;
	std::optional<WrittenReplay> written;
	// Only for a tag edit. A capture's is in written.
	std::filesystem::path manifest;
	std::optional<ReplayScan> scan;
};

// To be polled. Skipped if nobody holds it any more when its turn comes.
class StoreRead {
public:
	enum class Kind { Index, Exists };

	StoreRead(Kind kind, std::filesystem::path path) : kind_(kind), path_(std::move(path)) {}

	// The rest says nothing until this is true.
	bool done() const noexcept { return done_.load(std::memory_order_acquire); }
	// Null too when a file with its GOPs is gone.
	std::shared_ptr<const ReplayIndex> index() const noexcept { return done() ? index_ : nullptr; }
	bool found() const noexcept { return done() && found_; }

private:
	friend class ReplayStore;

	void make() noexcept;

	const Kind kind_;
	const std::filesystem::path path_;
	// Written by the store's reader before done_, and never after.
	std::shared_ptr<const ReplayIndex> index_;
	bool found_ = false;
	std::atomic<bool> done_{false};
};

struct KeyedBuffer {
	std::string_view key;
	const SourceBuffer *buffer = nullptr;
};

// Writes and scans run on one thread at low I/O priority, in the order they were asked
// for, so a tag edit asked for after a capture lands after it. A capture lets go of its
// GOPs before its result is reported: once on disk, a replay holds no picture in memory.
// Reads for the UI thread have a thread of their own at the usual priority, since someone
// waits for them, and need no lock with the other, as no job replaces or deletes a file
// that a read may have open. Safe to call from any thread.
class ReplayStore {
public:
	// Short enough for a string's own buffer, so setting it needs no memory.
	static constexpr std::string_view kDropped = "disk too slow";

	explicit ReplayStore(ReplayWriterConfig config = {});
	// Waits for the captures and tag edits still asked for, so that none is lost when
	// OBS exits; scans and reads not started yet are dropped.
	~ReplayStore();

	ReplayStore(const ReplayStore &) = delete;
	ReplayStore &operator=(const ReplayStore &) = delete;
	ReplayStore(ReplayStore &&) = delete;
	ReplayStore &operator=(ReplayStore &&) = delete;

	// Each returns the ticket its result will carry. files are set before the capture
	// lets go of its GOPs, so that a replay played meanwhile finds each in the buffer
	// or on disk.
	uint64_t write(ReplayCapture capture, std::shared_ptr<ReplayFiles> files = nullptr);
	uint64_t writeTags(std::filesystem::path manifest, std::vector<std::string> tags);
	uint64_t scan(std::filesystem::path base);

	// Not jobs: pending() and waitUntilIdle() leave them out. The indexes go first,
	// so that a replay waits for at most one look at a folder that does not answer.
	std::shared_ptr<const StoreRead> readIndex(std::filesystem::path manifest);
	std::shared_ptr<const StoreRead> lookFor(std::filesystem::path file);
	// To notice cheaply that a read is done.
	uint64_t readsDone() const noexcept { return readsDone_.load(std::memory_order_acquire); }

	// Running out of memory leaves the results for the next call.
	std::vector<StoreResult> poll();
	void waitUntilIdle();
	size_t pending() const;

	// Drops captures waiting to be written until dropping the rest would free no more
	// than bound, and returns how many. Never the newest one or those in keep. GOPs
	// that these buffers or a capture that stays hold do not count, as dropping would
	// not free them. A capture dropped still gives a result, failed with kDropped,
	// and its files are never set. Locks the buffers under the store's own lock, so
	// nothing holding a buffer's lock may call the store.
	size_t dropWaiting(size_t bound, std::span<const KeyedBuffer> buffers, std::span<const uint64_t> keep = {});
	// Nothing until the thread has tried.
	std::optional<bool> lowPriority() const noexcept;

private:
	struct Job {
		uint64_t ticket = 0;
		StoreResult::Kind kind = StoreResult::Kind::Capture;
		ReplayCapture capture;
		std::shared_ptr<ReplayFiles> files;
		std::filesystem::path path;
		std::vector<std::string> tags;
		// Made by the thread that asks, so that finishing it never allocates.
		std::list<StoreResult> slot;
		// Its result is out and its GOPs are gone; only the jobs' thread takes it
		// off the queue.
		bool dropped = false;
	};

	// job is a place in jobs_, or 0 when the capture may not be dropped.
	struct HeldGop {
		const Gop *gop = nullptr;
		const SourceBuffer *buffer = nullptr;
		size_t job = 0;
	};

	uint64_t enqueue(Job job);
	std::shared_ptr<const StoreRead> ask(StoreRead::Kind kind, std::filesystem::path path);
	void run() noexcept;
	void runReads() noexcept;
	void stop();
	StoreResult execute(const Job &job, bool stopping) noexcept;
	// Leaves the captures that may be dropped in droppable_, and the GOPs they would
	// free in counted_.
	size_t countDroppable(std::span<const KeyedBuffer> buffers, std::span<const uint64_t> keep);
	size_t heldAlone(size_t job) const;

	// Touched only by the jobs' thread.
	ReplayWriter writer_;
	mutable std::mutex mutex_;
	std::condition_variable wake_;
	std::condition_variable readWake_;
	std::condition_variable idle_;
	// The job running is the first, until it has finished. Jobs dropped stay in place,
	// since taking one out of the middle would move the one running.
	std::deque<Job> jobs_;
	size_t dropped_ = 0;
	std::deque<std::weak_ptr<StoreRead>> indexReads_;
	std::deque<std::weak_ptr<StoreRead>> looks_;
	std::atomic<uint64_t> readsDone_{0};
	std::list<StoreResult> results_;
	// Kept from one count to the next for their memory.
	std::vector<size_t> droppable_;
	std::vector<HeldGop> counted_;
	uint64_t nextTicket_ = 1;
	bool stopping_ = false;
	// 0 until the thread has tried, then 1 when lowered and 2 when not.
	std::atomic<int> lowPriority_{0};
	// Last, so that they start after everything they use. Not std::jthread: macOS's libc++
	// has it without an experimental flag only from LLVM 18 on.
	std::thread worker_;
	std::thread reader_;
};

} // namespace tapeloop
