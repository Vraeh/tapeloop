// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/AudioThread.hpp"

#include <util/base.h>

namespace tapeloop::obs {

AudioThread::AudioThread(AudioFormat format) : intake_(format)
{
	thread_ = std::thread([this] { drainLoop(); });
}

AudioThread::~AudioThread()
{
	stop();
}

void AudioThread::stop() noexcept
{
	if (!thread_.joinable()) {
		return;
	}
	{
		const std::lock_guard lock(mutex_);
		stopping_ = true;
	}
	wake_.notify_all();
	thread_.join();

	const RawAudioLosses losses = intake_.stats().losses;
	if (const uint64_t packets = losses.samples + losses.packets; packets != 0) {
		blog(LOG_WARNING, "[tapeloop] The replay audio has gaps: %llu packets of it were dropped",
		     static_cast<unsigned long long>(packets));
	}
}

void AudioThread::drainLoop() noexcept
{
	bool stopping = false;
	while (!stopping) {
		{
			std::unique_lock lock(mutex_);
			stopping = wake_.wait_for(lock, kPollPeriod, [this] { return stopping_; });
		}
		// Also after the last wait, so that nothing is left in the ring.
		intake_.drain();
	}
}

} // namespace tapeloop::obs
