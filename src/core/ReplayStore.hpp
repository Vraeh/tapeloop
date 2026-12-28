// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioBlock.hpp"
#include "core/AudioRing.hpp"
#include "core/MediaTime.hpp"
#include "core/ReplayWriter.hpp"
#include "core/SourceBuffer.hpp"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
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

// The buffer the clips of a capture's source are cut from, by the source's key.
struct KeyedBuffer {
	std::string_view key;
	const SourceBuffer *buffer = nullptr;
};

// Every replay write and scan, on one thread of its own at low I/O priority, one job at a
// time in the order they were asked for, so a tag edit asked for after a capture lands
// after it. A capture keeps its GOPs alive until it is written or dropped and lets go of
// them before its result is reported: once on disk, a replay holds no picture in memory.
// Before it is written a capture waits for its last sound, as audioTailOver() says, and what
// comes behind it waits too.
// What is read for the UI thread has a second thread, at the usual priority since someone
// waits for it, so that no read waits for a job and no job for a read. They need no lock
// between them: no job replaces or deletes a file that a read may have open. Safe to call
// from any thread.
class ReplayStore {
public:
	// Why a capture dropped while it waited is not saved. Short enough for a string's own
	// buffer, so setting it needs no memory.
	static constexpr std::string_view kDropped = "disk too slow";

	// Captures are written with the audio they come with.
	explicit ReplayStore(ReplayWriterConfig config = {});
	// The audio of the captures is cut from this ring again once their last sound is there.
	// `clock` gives the time their capturedAtClock is on, from any thread and without
	// throwing. Both must outlive the store.
	ReplayStore(ReplayWriterConfig config, const AudioRing &audio, std::function<Nanoseconds()> clock);
	// Waits for the captures and tag edits still asked for, so that none is lost when OBS
	// exits; scans and reads not started yet are dropped, and no capture waits for audio.
	~ReplayStore();

	ReplayStore(const ReplayStore &) = delete;
	ReplayStore &operator=(const ReplayStore &) = delete;
	ReplayStore(ReplayStore &&) = delete;
	ReplayStore &operator=(ReplayStore &&) = delete;

	// Each returns the ticket its result will carry, from 1 up. A capture's files, when
	// given, are set once it is written and before it lets go of its GOPs, so that a
	// replay played meanwhile finds each GOP in the buffer or on disk, unless the capture
	// was dropped.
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
	// Running out of memory leaves them for the next call.
	std::vector<StoreResult> poll();
	// Returns once every job asked for so far has finished. No capture waits for audio
	// meanwhile.
	void waitUntilIdle();
	// Jobs asked for that have not finished.
	size_t pending() const;

	// Gives their last sound to the captures for which it is there or no longer worth waiting
	// for, those behind another job too. Returns where the earliest of the others starts: the
	// ring has to hold on to what plays from there on. To be called every now and then,
	// before the ring lets go of anything; it waits for nothing.
	std::optional<Nanoseconds> settleAudio() noexcept;
	// The same, but none waits any longer: what the ring gets from here on, or loses, is no
	// longer theirs.
	void endAudioWaits() noexcept;
	// Whether the next job is a capture that waits for its last sound, so that nothing is
	// being written.
	bool awaitsAudio() const;

	// Drops captures waiting to be written until dropping the rest of them would free no
	// more than bound. The capture being written, the newest one and those whose ticket is
	// in keep are never dropped. What the others would free is the bytes of the GOPs that
	// neither these nor the buffer of the source hold, and of the blocks of audio that
	// neither these nor the ring hold, each counted once; a source without a buffer among
	// those given has none. So the captures that stay can hold far more than bound, up to
	// all that is in them, and that costs no replay. When dropping one capture is enough, the
	// oldest that is enough goes. Otherwise, from the newest to the oldest, each stays if what
	// it adds to those that stay fits in bound. So none goes that would still fit beside those
	// that stay. A capture dropped lets go of what it holds at once and fails with kDropped,
	// its files never set. Returns how many it dropped. The ring is audio, null only if no
	// capture has audio: without it, blocks that it still holds count as freed. It locks the
	// buffers and the ring while it holds the store's own lock, so nothing holding the lock of
	// either may call the store.
	size_t dropWaiting(size_t bound, std::span<const KeyedBuffer> buffers, const AudioRing *audio,
			   std::span<const uint64_t> keep = {});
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
		// A capture whose last sound may not have come yet.
		bool awaitsAudio = false;
		// Dropped while it waited: its result is out and its GOPs are gone, and the
		// jobs' thread only takes it off the queue.
		bool dropped = false;
	};

	// A GOP or a block of audio as one capture holds it, the other one null: a GOP with the
	// buffer of its source, if it has one, and either with the place of the capture in jobs_,
	// or 0 when the capture may not be dropped.
	struct HeldPart {
		const Gop *gop = nullptr;
		const AudioBlock *block = nullptr;
		const SourceBuffer *buffer = nullptr;
		size_t job = 0;

		const void *address() const noexcept { return gop ? static_cast<const void *>(gop) : block; }
		size_t byteSize() const noexcept { return gop ? gop->byteSize() : block->byteSize(); }
	};

	ReplayStore(ReplayWriterConfig config, const AudioRing *audio, std::function<Nanoseconds()> clock);

	uint64_t enqueue(Job job);
	std::shared_ptr<const StoreRead> ask(StoreRead::Kind kind, std::filesystem::path path);
	// With the lock held: gives the captures whose wait is over, or all of them, what the ring
	// has for them.
	void takeAudio(bool all) noexcept;
	void run() noexcept;
	void runReads() noexcept;
	void stop();
	StoreResult execute(const Job &job, bool stopping) noexcept;
	// The bytes that dropping every capture that may be dropped would free. Leaves those
	// captures in droppable_, and what they would free in counted_.
	size_t countDroppable(std::span<const KeyedBuffer> buffers, std::span<const uint64_t> keep,
			      const AudioRing *audio);
	// The bytes of what is in counted_ that the capture at this place in jobs_ holds and no
	// other capture not dropped does.
	size_t heldAlone(size_t job) const;

	// Null when no capture waits for audio.
	const AudioRing *const audio_ = nullptr;
	const std::function<Nanoseconds()> clock_;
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
	std::vector<HeldPart> counted_;
	uint64_t nextTicket_ = 1;
	bool stopping_ = false;
	// How many threads are in waitUntilIdle().
	size_t waiters_ = 0;
	// 0 until the thread has tried, then 1 when lowered and 2 when not.
	std::atomic<int> lowPriority_{0};
	// Last, so that they start after everything they use. Not std::jthread: macOS's libc++
	// has it without an experimental flag only from LLVM 18 on.
	std::thread worker_;
	std::thread reader_;
};

} // namespace tapeloop
