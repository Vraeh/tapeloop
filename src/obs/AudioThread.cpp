// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/AudioThread.hpp"

#include <util/platform.h>

#include <cstdint>
#include <utility>

namespace tapeloop::obs {

AudioThread::AudioThread(AudioFormat format, std::unique_ptr<AudioEncoder> encoder, AudioRing &kept)
	: encoder_(std::move(encoder)),
	  feed_(format, *encoder_, kept)
{
	thread_ = std::thread([this] { drainLoop(); });
}

AudioThread::~AudioThread()
{
	stop();
}

void AudioThread::setOn(bool on, Nanoseconds now) noexcept
{
	feed_.setOn(on, now);
	changes_.fetch_add(1, std::memory_order_release);
}

bool AudioThread::settled() const noexcept
{
	return changesSeen_.load(std::memory_order_acquire) == changes_.load(std::memory_order_relaxed);
}

void AudioThread::stop() noexcept
{
	if (!thread_.joinable()) {
		return;
	}
	// The encoder holds back the last of the audio until its run ends, which the last drain
	// does once this is off.
	feed_.setOn(false, Nanoseconds(static_cast<int64_t>(os_gettime_ns())));
	{
		const std::lock_guard lock(mutex_);
		stopping_ = true;
	}
	wake_.notify_all();
	thread_.join();
}

void AudioThread::drainLoop() noexcept
{
	bool stopping = false;
	while (!stopping) {
		{
			std::unique_lock lock(mutex_);
			stopping = wake_.wait_for(lock, kPollPeriod, [this] { return stopping_; });
		}
		// Before the drain, which may miss a change that comes during it.
		const uint32_t changes = changes_.load(std::memory_order_acquire);
		// Also after the last wait, so that nothing is left in the callback's ring or in the
		// encoder.
		feed_.drain(Nanoseconds(static_cast<int64_t>(os_gettime_ns())));
		changesSeen_.store(changes, std::memory_order_release);
	}
}

} // namespace tapeloop::obs
