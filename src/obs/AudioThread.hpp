// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioEncoder.hpp"
#include "core/AudioFeed.hpp"
#include "core/AudioIntake.hpp"
#include "core/AudioRing.hpp"
#include "core/CapturedAudio.hpp"
#include "core/MediaTime.hpp"
#include "core/RawAudioRing.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>

namespace tapeloop::obs {

// Works out the times of the audio that a capture callback leaves in its ring, and encodes it
// while switched on, on a thread of its own that calls nothing of libobs but its clock. It
// holds no lock while it encodes, so only stop() waits for the encoder. Once stopped it does
// not start again.
class AudioThread {
public:
	// The callback cannot wake the thread, because that can block. The ring holds a hundred
	// of these.
	static constexpr std::chrono::milliseconds kPollPeriod{20};

	// Made switched off. The encoder cannot be null. `kept` must outlive this, and nothing
	// else may start runs in it. Throws what RawAudioRing does, and std::system_error if the
	// thread cannot be created.
	AudioThread(AudioFormat format, std::unique_ptr<AudioEncoder> encoder, AudioRing &kept);
	~AudioThread();

	AudioThread(const AudioThread &) = delete;
	AudioThread &operator=(const AudioThread &) = delete;
	AudioThread(AudioThread &&) = delete;
	AudioThread &operator=(AudioThread &&) = delete;

	// For the callback, which has to be off its source before this object goes.
	RawAudioRing &captured() noexcept { return feed_.captured(); }

	// `now` is on the OBS clock. From one thread at a time.
	void setOn(bool on, Nanoseconds now) noexcept;
	// Whether the thread has been through the last setOn(). Once it has been through one that
	// switches off, `kept` has all of the run and feedStats() counts all of it.
	bool settled() const noexcept;

	// Returns when all that was in the ring has been encoded, and `kept` gets nothing after
	// that. Take the callback off before: what it leaves from here on may stay there. From the
	// thread that owns this object.
	void stop() noexcept;

	// From any thread. After stop() all the numbers agree with each other.
	AudioIntakeStats stats() const noexcept { return feed_.intakeStats(); }
	AudioFeedStats feedStats() const noexcept { return feed_.stats(); }

private:
	void drainLoop() noexcept;

	// Before the feed, which uses it to the end.
	std::unique_ptr<AudioEncoder> encoder_;
	AudioFeed feed_;
	std::atomic<uint32_t> changes_{0};
	std::atomic<uint32_t> changesSeen_{0};

	std::mutex mutex_;
	std::condition_variable wake_;
	bool stopping_ = false;

	// Declared last, so that it is the first to go.
	std::thread thread_;
};

} // namespace tapeloop::obs
