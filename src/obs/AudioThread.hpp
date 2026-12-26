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

// Takes the audio that a capture callback leaves in its ring and works out its times, on a
// thread of its own. The ring, the clock and the thread are made together and end together,
// so a capture that starts again makes another of these. It knows nothing of who writes to
// the ring, and makes no call to libobs from the thread.
class AudioThread {
public:
	// How long the thread waits between two looks at the ring, since the callback cannot
	// wake it: that can block. The ring holds two seconds, a hundred of these, so only a
	// thread kept from running for that long loses audio.
	static constexpr std::chrono::milliseconds kPollPeriod{20};

	// Throws what RawAudioRing does, and std::system_error if the thread cannot be created.
	explicit AudioThread(AudioFormat format);
	// Calls stop().
	~AudioThread();

	AudioThread(const AudioThread &) = delete;
	AudioThread &operator=(const AudioThread &) = delete;
	AudioThread(AudioThread &&) = delete;
	AudioThread &operator=(AudioThread &&) = delete;

	// For the callback, which has to be off its source before this object goes.
	RawAudioRing &ring() noexcept { return intake_.ring(); }

	// Ends the thread without waiting for its next look, and returns when it has taken all
	// that was in the ring. Take the callback off before: what it leaves in the ring from
	// here on may stay there. From the thread that owns this object, which also logs whether
	// audio was lost.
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
