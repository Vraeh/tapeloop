// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/ReplayStore.hpp"

#include "core/AudioTail.hpp"
#include "core/FileIo.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <system_error>
#include <utility>

namespace tapeloop {
namespace {

// How often the jobs' thread looks for the sound a capture waits for, which comes from a thread
// that knows nothing of it.
constexpr std::chrono::milliseconds kAudioLook{20};

// Where the last picture of any of its sources ends.
Nanoseconds endOf(const ReplayCapture &capture) noexcept
{
	Nanoseconds end = Nanoseconds::min();
	for (const CaptureSource &source : capture.sources) {
		if (!source.clip.empty()) {
			end = std::max(end, source.clip.endTime());
		}
	}
	return end;
}

} // namespace

void StoreRead::make() noexcept
{
	try {
		if (kind_ == Kind::Exists) {
			std::error_code error;
			found_ = std::filesystem::exists(path_, error);
		} else if (std::optional<ReplayIndex> read = readReplayIndex(path_);
			   read && segmentsExist(path_, *read)) {
			index_ = std::make_shared<const ReplayIndex>(std::move(*read));
		}
		// NOLINTNEXTLINE(bugprone-empty-catch): out of memory, it ends as a file that cannot be read.
	} catch (...) {
	}
	done_.store(true, std::memory_order_release);
}

// Within a string's own buffer in every standard library.
static_assert(ReplayStore::kDropped.size() <= 15);

ReplayStore::ReplayStore(ReplayWriterConfig config) : ReplayStore(config, nullptr, {}) {}

ReplayStore::ReplayStore(ReplayWriterConfig config, const AudioRing &audio, std::function<Nanoseconds()> clock)
	: ReplayStore(config, &audio, std::move(clock))
{
}

ReplayStore::ReplayStore(ReplayWriterConfig config, const AudioRing *audio, std::function<Nanoseconds()> clock)
	: audio_(audio),
	  clock_(std::move(clock)),
	  writer_(config),
	  worker_([this] { run(); })
{
	try {
		reader_ = std::thread([this] { runReads(); });
	} catch (...) {
		// The first thread runs already, and destroying it unjoined would end the process.
		stop();
		throw;
	}
}

ReplayStore::~ReplayStore()
{
	stop();
}

void ReplayStore::stop()
{
	{
		const std::lock_guard lock(mutex_);
		stopping_ = true;
	}
	wake_.notify_all();
	readWake_.notify_all();
	worker_.join();
	if (reader_.joinable()) {
		reader_.join();
	}
}

uint64_t ReplayStore::write(ReplayCapture capture, std::shared_ptr<ReplayFiles> files)
{
	Job job;
	job.kind = StoreResult::Kind::Capture;
	job.capture = std::move(capture);
	job.files = std::move(files);
	job.awaitsAudio = audio_ != nullptr;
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

std::shared_ptr<const StoreRead> ReplayStore::readIndex(std::filesystem::path manifest)
{
	return ask(StoreRead::Kind::Index, std::move(manifest));
}

std::shared_ptr<const StoreRead> ReplayStore::lookFor(std::filesystem::path file)
{
	return ask(StoreRead::Kind::Exists, std::move(file));
}

std::shared_ptr<const StoreRead> ReplayStore::ask(StoreRead::Kind kind, std::filesystem::path path)
{
	auto read = std::make_shared<StoreRead>(kind, std::move(path));
	{
		const std::lock_guard lock(mutex_);
		(kind == StoreRead::Kind::Index ? indexReads_ : looks_).push_back(read);
	}
	readWake_.notify_one();
	return read;
}

std::vector<StoreResult> ReplayStore::poll()
{
	std::vector<StoreResult> done;
	const std::lock_guard lock(mutex_);
	// The only memory it needs, before any result leaves the list.
	done.reserve(results_.size());
	std::move(results_.begin(), results_.end(), std::back_inserter(done));
	results_.clear();
	return done;
}

void ReplayStore::waitUntilIdle()
{
	std::unique_lock lock(mutex_);
	++waiters_;
	wake_.notify_one();
	idle_.wait(lock, [this] { return jobs_.empty(); });
	--waiters_;
}

size_t ReplayStore::pending() const
{
	const std::lock_guard lock(mutex_);
	return jobs_.size() - dropped_;
}

std::optional<Nanoseconds> ReplayStore::settleAudio() noexcept
{
	const std::lock_guard lock(mutex_);
	takeAudio(false);
	std::optional<Nanoseconds> earliest;
	for (const Job &job : jobs_) {
		if (!job.awaitsAudio) {
			continue;
		}
		for (const CaptureSource &source : job.capture.sources) {
			if (!source.clip.empty()) {
				earliest = std::min(earliest.value_or(Nanoseconds::max()), source.clip.startTime());
			}
		}
	}
	return earliest;
}

void ReplayStore::endAudioWaits() noexcept
{
	{
		const std::lock_guard lock(mutex_);
		takeAudio(true);
	}
	wake_.notify_one();
}

bool ReplayStore::awaitsAudio() const
{
	const std::lock_guard lock(mutex_);
	return !jobs_.empty() && jobs_.front().awaitsAudio;
}

void ReplayStore::takeAudio(bool all) noexcept
{
	const bool any = std::any_of(jobs_.begin(), jobs_.end(), [](const Job &job) { return job.awaitsAudio; });
	if (!any) {
		return;
	}
	const AudioReach reach = audio_->reach();
	const Nanoseconds now = clock_();
	for (Job &job : jobs_) {
		if (!job.awaitsAudio ||
		    (!all && !audioTailOver(reach, endOf(job.capture), job.capture.capturedAtClock, now))) {
			continue;
		}
		job.awaitsAudio = false;
		std::vector<std::vector<std::shared_ptr<const AudioBlock>>> audio;
		std::shared_ptr<std::vector<ReplayFiles::SourceAudio>> played;
		try {
			audio.reserve(job.capture.sources.size());
			played = std::make_shared<std::vector<ReplayFiles::SourceAudio>>();
			for (const CaptureSource &source : job.capture.sources) {
				audio.push_back(audio_->clip(source.clip.startTime(), source.clip.endTime()));
				played->push_back({source.key, liveAudioOf(audio.back())});
			}
		} catch (const std::exception &) {
			// With no memory for it the capture keeps the audio it came with.
			audio.clear();
			played.reset();
		}
		if (job.files) {
			job.files->endAudioWait(std::move(played));
		}
		for (size_t i = 0; i < audio.size(); ++i) {
			job.capture.sources[i].clip.setAudio(std::move(audio[i]));
		}
	}
}

size_t ReplayStore::dropWaiting(size_t bound, std::span<const KeyedBuffer> buffers, const AudioRing *audio,
				std::span<const uint64_t> keep)
{
	// Before the lock, so that what the captures dropped hold goes once it is released.
	std::vector<std::vector<CaptureSource>> released;
	const std::lock_guard lock(mutex_);
	const size_t bytes = countDroppable(buffers, keep, audio);
	if (bytes <= bound) {
		return 0;
	}
	// Nothing below may fail: a capture marked as dropped has to be reported.
	released.reserve(droppable_.size());
	// Every capture frees at least its own copy of the GOP being built when it was made, so
	// what counts is how much each one frees: from the oldest on, captures close together
	// would go for nothing before the one that matters.
	const auto enough = std::find_if(droppable_.begin(), droppable_.end(),
					 [&](size_t job) { return heldAlone(job) >= bytes - bound; });
	if (enough != droppable_.end()) {
		jobs_[*enough].dropped = true;
	} else {
		for (const size_t job : droppable_) {
			jobs_[job].dropped = true;
		}
		size_t room = bound;
		for (size_t i = droppable_.size(); i-- > 0;) {
			const size_t added = heldAlone(droppable_[i]);
			if (added <= room) {
				room -= added;
				jobs_[droppable_[i]].dropped = false;
			}
		}
	}
	for (const size_t i : droppable_) {
		Job &job = jobs_[i];
		if (!job.dropped) {
			continue;
		}
		StoreResult &result = job.slot.front();
		result.ticket = job.ticket;
		result.kind = job.kind;
		result.error = kDropped;
		released.push_back(std::move(job.capture.sources));
		if (std::exchange(job.awaitsAudio, false) && job.files) {
			job.files->endAudioWait(nullptr);
		}
		++dropped_;
		results_.splice(results_.end(), job.slot);
	}
	return released.size();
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
		if (const Job &added = jobs_.back(); added.awaitsAudio) {
			if (added.files) {
				added.files->awaitAudio();
			}
			// One with nothing to wait for does not even wait for the jobs before it.
			takeAudio(false);
		}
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
		if (job.awaitsAudio) {
			takeAudio(stopping_ || waiters_ > 0);
		}
		if (job.awaitsAudio) {
			wake_.wait_for(lock, kAudioLook);
			continue;
		}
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

void ReplayStore::runReads() noexcept
{
	std::unique_lock lock(mutex_);
	while (true) {
		readWake_.wait(lock, [this] { return stopping_ || !indexReads_.empty() || !looks_.empty(); });
		if (stopping_) {
			return;
		}
		std::deque<std::weak_ptr<StoreRead>> &next = indexReads_.empty() ? looks_ : indexReads_;
		std::shared_ptr<StoreRead> read = next.front().lock();
		next.pop_front();
		lock.unlock();
		if (read) {
			read->make();
			// What nobody waits for any more goes here, outside the lock.
			read.reset();
			readsDone_.fetch_add(1, std::memory_order_release);
		}
		lock.lock();
	}
}

size_t ReplayStore::countDroppable(std::span<const KeyedBuffer> buffers, std::span<const uint64_t> keep,
				   const AudioRing *audio)
{
	// The first job is the one running, or the next to.
	size_t newest = 0;
	for (size_t i = 1; i < jobs_.size(); ++i) {
		if (jobs_[i].kind == StoreResult::Kind::Capture && !jobs_[i].dropped) {
			newest = i;
		}
	}
	droppable_.clear();
	counted_.clear();
	for (size_t i = 0; i < jobs_.size(); ++i) {
		const Job &job = jobs_[i];
		if (job.kind != StoreResult::Kind::Capture || job.dropped) {
			continue;
		}
		const bool stays = i == 0 || i == newest ||
				   std::find(keep.begin(), keep.end(), job.ticket) != keep.end();
		if (!stays) {
			droppable_.push_back(i);
		}
		for (const CaptureSource &source : job.capture.sources) {
			const auto found =
				std::find_if(buffers.begin(), buffers.end(),
					     [&source](const KeyedBuffer &held) { return held.key == source.key; });
			const SourceBuffer *buffer = found != buffers.end() ? found->buffer : nullptr;
			const size_t place = stays ? 0 : i;
			for (const std::shared_ptr<const Gop> &gop : source.clip.gops()) {
				counted_.push_back({.gop = gop.get(), .buffer = buffer, .job = place});
			}
			for (const std::shared_ptr<const AudioBlock> &block : source.clip.audio()) {
				counted_.push_back({.block = block.get(), .job = place});
			}
		}
	}
	// Captures after one another share most of what they hold, and the sources of a capture
	// their audio. Those of one GOP or block end up together, after any that stays.
	std::sort(counted_.begin(), counted_.end(), [](const HeldPart &a, const HeldPart &b) {
		return a.address() != b.address() ? std::less<>()(a.address(), b.address()) : a.job < b.job;
	});
	size_t bytes = 0;
	size_t kept = 0;
	for (size_t first = 0, next = 0; first < counted_.size(); first = next) {
		const HeldPart held = counted_[first];
		while (next < counted_.size() && counted_[next].address() == held.address()) {
			++next;
		}
		if (held.job == 0 || (held.buffer && held.buffer->holds(*held.gop)) ||
		    (held.block && audio && audio->holds(*held.block))) {
			continue;
		}
		bytes += held.byteSize();
		for (size_t i = first; i < next; ++i) {
			counted_[kept++] = counted_[i];
		}
	}
	counted_.resize(kept);
	return bytes;
}

size_t ReplayStore::heldAlone(size_t job) const
{
	size_t bytes = 0;
	for (size_t i = 0; i < counted_.size();) {
		const HeldPart &part = counted_[i];
		bool holds = false;
		bool shared = false;
		for (; i < counted_.size() && counted_[i].address() == part.address(); ++i) {
			const size_t holder = counted_[i].job;
			holds |= holder == job;
			shared |= holder != job && !jobs_[holder].dropped;
		}
		if (holds && !shared) {
			bytes += part.byteSize();
		}
	}
	return bytes;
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
