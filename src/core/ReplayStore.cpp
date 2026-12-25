// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/ReplayStore.hpp"

#include "core/FileIo.hpp"

#include <algorithm>
#include <exception>
#include <functional>
#include <iterator>
#include <memory>
#include <utility>

namespace tapeloop {

// Within a string's own buffer in every standard library.
static_assert(ReplayStore::kDropped.size() <= 15);

ReplayStore::ReplayStore(ReplayWriterConfig config) : writer_(config), worker_([this] { run(); }) {}

ReplayStore::~ReplayStore()
{
	{
		const std::lock_guard lock(mutex_);
		stopping_ = true;
	}
	wake_.notify_all();
	worker_.join();
}

uint64_t ReplayStore::write(ReplayCapture capture, std::shared_ptr<ReplayFiles> files)
{
	Job job;
	job.kind = StoreResult::Kind::Capture;
	job.capture = std::move(capture);
	job.files = std::move(files);
	return enqueue(std::move(job));
}

uint64_t ReplayStore::writeTags(std::filesystem::path manifest, std::vector<std::string> tags)
{
	Job job;
	job.kind = StoreResult::Kind::Tags;
	job.path = std::move(manifest);
	job.tags = std::move(tags);
	return enqueue(std::move(job));
}

uint64_t ReplayStore::scan(std::filesystem::path base)
{
	Job job;
	job.kind = StoreResult::Kind::Scan;
	job.path = std::move(base);
	return enqueue(std::move(job));
}

std::vector<StoreResult> ReplayStore::poll()
{
	std::list<StoreResult> done;
	{
		const std::lock_guard lock(mutex_);
		done.swap(results_);
	}
	return {std::make_move_iterator(done.begin()), std::make_move_iterator(done.end())};
}

void ReplayStore::waitUntilIdle()
{
	std::unique_lock lock(mutex_);
	idle_.wait(lock, [this] { return jobs_.empty(); });
}

size_t ReplayStore::pending() const
{
	const std::lock_guard lock(mutex_);
	return jobs_.size() - dropped_;
}

size_t ReplayStore::dropWaiting(size_t bound, std::span<const KeyedBuffer> buffers, std::span<const uint64_t> keep)
{
	size_t dropped = 0;
	while (true) {
		// Before the lock, so that the GOPs of a capture dropped go once it is released.
		std::vector<CaptureSource> released;
		const std::lock_guard lock(mutex_);
		const Droppable droppable = countDroppable(buffers, keep);
		if (droppable.bytes <= bound) {
			return dropped;
		}
		Job &job = jobs_[droppable.job];
		StoreResult &result = job.slot.front();
		result.ticket = job.ticket;
		result.kind = job.kind;
		result.error = kDropped;
		released.swap(job.capture.sources);
		job.dropped = true;
		++dropped_;
		results_.splice(results_.end(), job.slot);
		++dropped;
	}
}

std::optional<bool> ReplayStore::lowPriority() const noexcept
{
	const int state = lowPriority_.load();
	if (state == 0) {
		return std::nullopt;
	}
	return state == 1;
}

uint64_t ReplayStore::enqueue(Job job)
{
	uint64_t ticket = 0;
	job.slot.emplace_back();
	{
		const std::lock_guard lock(mutex_);
		ticket = nextTicket_++;
		job.ticket = ticket;
		jobs_.push_back(std::move(job));
	}
	wake_.notify_one();
	return ticket;
}

void ReplayStore::run() noexcept
{
	lowPriority_ = lowerThreadIoPriority() ? 1 : 2;
	std::unique_lock lock(mutex_);
	while (true) {
		wake_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
		if (jobs_.empty()) {
			return;
		}
		if (jobs_.front().dropped) {
			jobs_.pop_front();
			--dropped_;
			continue;
		}
		// The job stays at the front while it runs, since moving it out would allocate
		// with some standard libraries; a deque keeps an element in place while others
		// are added behind it.
		Job &job = jobs_.front();
		const bool stopping = stopping_;
		lock.unlock();
		job.slot.front() = execute(job, stopping);
		// The capture's GOPs go after execute() has set its files, and before its result
		// is seen. They leave the job under the lock, where dropWaiting() reads them, and
		// are let go of outside it.
		{
			std::vector<CaptureSource> written;
			lock.lock();
			written.swap(job.capture.sources);
			lock.unlock();
		}
		lock.lock();
		results_.splice(results_.end(), job.slot);
		jobs_.pop_front();
		idle_.notify_all();
	}
}

ReplayStore::Droppable ReplayStore::countDroppable(std::span<const KeyedBuffer> buffers, std::span<const uint64_t> keep)
{
	// The first job is the one running, or the next to.
	size_t newest = 0;
	for (size_t i = 1; i < jobs_.size(); ++i) {
		if (jobs_[i].kind == StoreResult::Kind::Capture && !jobs_[i].dropped) {
			newest = i;
		}
	}
	counted_.clear();
	for (size_t i = 0; i < jobs_.size(); ++i) {
		const Job &job = jobs_[i];
		const bool stays = i == newest || std::find(keep.begin(), keep.end(), job.ticket) != keep.end();
		for (const CaptureSource &source : job.capture.sources) {
			const auto found =
				std::find_if(buffers.begin(), buffers.end(),
					     [&source](const KeyedBuffer &held) { return held.key == source.key; });
			const SourceBuffer *buffer = found != buffers.end() ? found->buffer : nullptr;
			for (const std::shared_ptr<const Gop> &gop : source.clip.gops()) {
				counted_.push_back({gop.get(), buffer, stays ? 0 : i});
			}
		}
	}
	// Captures after one another share most of their GOPs. Those of one GOP end up together,
	// the oldest first, after any that stays.
	std::sort(counted_.begin(), counted_.end(), [](const HeldGop &a, const HeldGop &b) {
		return a.gop != b.gop ? std::less<>()(a.gop, b.gop) : a.job < b.job;
	});
	size_t bytes = 0;
	// The oldest capture that frees something by itself, and the oldest that frees it only
	// with others that may be dropped too.
	size_t alone = jobs_.size();
	size_t shared = jobs_.size();
	for (auto first = counted_.begin(); first != counted_.end();) {
		const auto next = std::find_if(first, counted_.end(),
					       [&first](const HeldGop &held) { return held.gop != first->gop; });
		if (first->job != 0 && (!first->buffer || !first->buffer->holds(*first->gop))) {
			bytes += first->gop->byteSize();
			size_t &oldest = std::prev(next)->job == first->job ? alone : shared;
			oldest = std::min(oldest, first->job);
		}
		first = next;
	}
	return {bytes, alone < jobs_.size() ? alone : shared};
}

StoreResult ReplayStore::execute(const Job &job, bool stopping) noexcept
{
	StoreResult result;
	result.ticket = job.ticket;
	result.kind = job.kind;
	try {
		switch (job.kind) {
		case StoreResult::Kind::Capture:
			result.written = writer_.write(job.capture);
			if (job.files) {
				try {
					job.files->set(result.written->manifest,
						       std::make_shared<const ReplayIndex>(result.written->index));
					// NOLINTNEXTLINE(bugprone-empty-catch): the replay is written all the same, and the library sets its files once it learns so.
				} catch (...) {
				}
			}
			break;
		case StoreResult::Kind::Tags:
			result.manifest = job.path;
			writer_.writeTags(job.path, job.tags);
			break;
		case StoreResult::Kind::Scan:
			if (stopping) {
				result.error = "not scanned, the store is closing";
			} else {
				result.scan = scanReplays(job.path);
			}
			break;
		}
	} catch (const std::exception &e) {
		try {
			result.error = e.what();
		} catch (...) {
			// Short enough for the string's own buffer, so it needs no memory.
			result.error = "out of memory";
		}
		if (result.error.empty()) {
			result.error = "unknown error";
		}
	} catch (...) {
		result.error = "unknown error";
	}
	return result;
}

} // namespace tapeloop
