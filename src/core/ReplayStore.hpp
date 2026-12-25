// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/ReplayWriter.hpp"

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
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace tapeloop {

// What one job of the store came to.
struct StoreResult {
	enum class Kind { Capture, Tags, Scan };

	uint64_t ticket = 0;
	Kind kind = Kind::Capture;
	// Why the job failed; empty when it did not.
	std::string error;
	// A capture that was written.
	std::optional<WrittenReplay> written;
	// The manifest a tag edit was for.
	std::filesystem::path manifest;
	// A scan that ran.
	std::optional<ReplayScan> scan;
};

// Something the store reads on a thread of its own for whoever asked, who looks in now and
// then rather than wait. Once nobody holds it, it is not read, or what it read goes.
class StoreRead {
public:
	enum class Kind { Index, Exists };

	StoreRead(Kind kind, std::filesystem::path path) : kind_(kind), path_(std::move(path)) {}

	// The rest says nothing until this is true.
	bool done() const noexcept { return done_.load(std::memory_order_acquire); }
	// Null when the manifest could not be read or a file with its GOPs is gone.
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

// Every replay write and scan, on one thread of its own at low I/O priority, one job at a
// time in the order they were asked for, so a tag edit asked for after a capture lands
// after it. A capture keeps its GOPs alive until it is written and lets go of them
// before its result is reported: once on disk, a replay holds no picture in memory. What
// is read for the UI thread has a second thread, at the usual priority since someone
// waits for it, so that no read waits for a job and no job for a read. They need no lock
// between them: no job replaces or deletes a file that a read may have open. Safe to call
// from any thread.
class ReplayStore {
public:
	explicit ReplayStore(ReplayWriterConfig config = {});
	// Waits for the captures and tag edits still asked for, so that none is lost when OBS
	// exits; scans and reads not started yet are dropped.
	~ReplayStore();

	ReplayStore(const ReplayStore &) = delete;
	ReplayStore &operator=(const ReplayStore &) = delete;
	ReplayStore(ReplayStore &&) = delete;
	ReplayStore &operator=(ReplayStore &&) = delete;

	// Each returns the ticket its result will carry, from 1 up. A capture's files, when
	// given, are set once it is written and before it lets go of its GOPs, so that a
	// replay played meanwhile finds each GOP in the buffer or on disk.
	uint64_t write(ReplayCapture capture, std::shared_ptr<ReplayFiles> files = nullptr);
	uint64_t writeTags(std::filesystem::path manifest, std::vector<std::string> tags);
	uint64_t scan(std::filesystem::path base);

	// Reads a replay's index, or looks whether there is a file at the path. Neither is a
	// job: they have no result to poll, and pending() and waitUntilIdle() leave them out.
	// One at a time, the indexes first, so that a replay waits for at most one look at a
	// folder that does not answer.
	std::shared_ptr<const StoreRead> readIndex(std::filesystem::path manifest);
	std::shared_ptr<const StoreRead> lookFor(std::filesystem::path file);
	// How many reads are done, to notice cheaply that one of them is.
	uint64_t readsDone() const noexcept { return readsDone_.load(std::memory_order_acquire); }

	// The results of the jobs finished since the last call, in the order they finished.
	std::vector<StoreResult> poll();
	// Returns once every job asked for so far has finished.
	void waitUntilIdle();
	// Jobs asked for that have not finished.
	size_t pending() const;
	// Whether the jobs' thread could lower its I/O priority; nothing until it has tried.
	std::optional<bool> lowPriority() const noexcept;

private:
	struct Job {
		uint64_t ticket = 0;
		StoreResult::Kind kind = StoreResult::Kind::Capture;
		ReplayCapture capture;
		std::shared_ptr<ReplayFiles> files;
		std::filesystem::path path;
		std::vector<std::string> tags;
		// Its result, made by the thread that asks, so that finishing it never allocates.
		std::list<StoreResult> slot;
	};

	uint64_t enqueue(Job job);
	std::shared_ptr<const StoreRead> ask(StoreRead::Kind kind, std::filesystem::path path);
	void run() noexcept;
	void runReads() noexcept;
	void stop();
	StoreResult execute(const Job &job, bool stopping) noexcept;

	// Touched only by the jobs' thread.
	ReplayWriter writer_;
	mutable std::mutex mutex_;
	std::condition_variable wake_;
	std::condition_variable readWake_;
	std::condition_variable idle_;
	// The job running is the first, until it has finished.
	std::deque<Job> jobs_;
	std::deque<std::weak_ptr<StoreRead>> indexReads_;
	std::deque<std::weak_ptr<StoreRead>> looks_;
	std::atomic<uint64_t> readsDone_{0};
	std::list<StoreResult> results_;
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
