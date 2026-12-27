// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioIntake.hpp"
#include "core/CapturedAudio.hpp"
#include "core/RawAudioRing.hpp"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace tapeloop::obs {

// Works out the times of the audio that a capture callback leaves in its ring, on a thread of
// its own that makes no call to libobs. Once stopped it does not start again.
class AudioThread {
public:
	// The callback cannot wake the thread, because that can block. The ring holds a hundred
	// of these.
	static constexpr std::chrono::milliseconds kPollPeriod{20};

	// Throws what RawAudioRing does, and std::system_error if the thread cannot be created.
	explicit AudioThread(AudioFormat format);
	~AudioThread();

	AudioThread(const AudioThread &) = delete;
	AudioThread &operator=(const AudioThread &) = delete;
	AudioThread(AudioThread &&) = delete;
	AudioThread &operator=(AudioThread &&) = delete;

	// For the callback, which has to be off its source before this object goes.
	RawAudioRing &ring() noexcept { return intake_.ring(); }

	// Returns when all that was in the ring has been taken. Take the callback off before: what
	// it leaves from here on may stay there. From the thread that owns this object.
	void stop() noexcept;

	// From any thread. After stop() all the numbers agree with each other.
	AudioIntakeStats stats() const noexcept { return intake_.stats(); }

private:
	void drainLoop() noexcept;

	AudioIntake intake_;

	std::mutex mutex_;
	std::condition_variable wake_;
	bool stopping_ = false;

	// Declared last, so that it is the first to go.
	std::thread thread_;
};

} // namespace tapeloop::obs
