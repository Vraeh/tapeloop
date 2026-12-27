// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "AudioFeed.hpp"

#include <obs.hpp>

#include <atomic>
#include <memory>
#include <thread>

namespace tapeloop::test {

// An audio source that sends from a thread of its own, as a capture card's does, but one
// packet after another without a pause. Like there, the thread ends only when libobs
// destroys the source, so it goes on sending after the last reference is gone. Its stamps
// soon run far ahead of the clock: overlapping ones would make libobs log without a pause.
inline constexpr const char *kBusyAudioId = "tapeloop_test_busy_audio";

class BusyAudio {
public:
	explicit BusyAudio(obs_source_t *source)
		: thread_([this, source] {
			  AudioFeed feed(source);
			  while (!done_) {
				  feed.push();
			  }
		  })
	{
	}
	~BusyAudio()
	{
		done_ = true;
		thread_.join();
	}

	BusyAudio(const BusyAudio &) = delete;
	BusyAudio &operator=(const BusyAudio &) = delete;

private:
	std::atomic<bool> done_{false};
	std::thread thread_;
};

// For the libobs of one test case, once it runs.
inline void registerBusyAudio()
{
	obs_source_info info = {};
	info.id = kBusyAudioId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_AUDIO;
	info.get_name = [](void *) {
		return "Tapeloop test busy audio";
	};
	info.create = [](obs_data_t *, obs_source_t *source) -> void * {
		return std::make_unique<BusyAudio>(source).release();
	};
	info.destroy = [](void *data) {
		const std::unique_ptr<BusyAudio> busy(static_cast<BusyAudio *>(data));
	};
	obs_register_source(&info);
}

inline OBSSourceAutoRelease createBusyAudio(const char *name)
{
	return obs_source_create(kBusyAudioId, name, nullptr, nullptr);
}

} // namespace tapeloop::test
