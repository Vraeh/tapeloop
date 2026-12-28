// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioEncoder.hpp"
#include "core/AudioFeed.hpp"
#include "core/AudioIntake.hpp"
#include "core/AudioRing.hpp"
#include "core/CapturedAudio.hpp"

#include "obs/AudioThread.hpp"

#include <obs.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace tapeloop::obs {

// Not valid() while OBS has no audio.
AudioFormat mixFormat() noexcept;

// The capture callback, whose param is a RawAudioRing. libobs runs it on the source's own
// thread, inside three of its mutexes: it takes no lock, never allocates, waits or logs, and
// calls libobs only to read a value.
void captureAudio(void *ring, obs_source_t *source, const audio_data *audio, bool muted) noexcept;

// Of all the sources of a capture since its last stop(). None of them falls until then.
struct AudioCounts {
	uint64_t kept = 0;
	// Before the encoder had it, also while the buffers are stopped.
	uint64_t dropped = 0;
	// Only of what came while the buffers ran, though it can be counted a moment after.
	uint64_t leftOut = 0;
};

// Captures the audio of one source at a time for the replays, whether the buffers run or not:
// only a clock that has had all the audio of a source knows where the program has it. It
// keeps no source alive: OBS lets go of a global audio device that is switched off without
// the remove signal, and held here the device would stay open.
//
// Every call runs on the UI thread, and none from inside a libobs callback, except the signal
// that a source was created: it comes without a lock of any source.
class AudioCapture {
public:
	using EncoderFactory = std::function<std::unique_ptr<AudioEncoder>()>;

	// `kept` must outlive this, and nothing else may start runs in it. The factory never
	// returns null; without one no source can be captured.
	AudioCapture(AudioRing &kept, EncoderFactory encoders) : kept_(kept), encoders_(std::move(encoders)) {}
	~AudioCapture() { stop(); }

	AudioCapture(const AudioCapture &) = delete;
	AudioCapture &operator=(const AudioCapture &) = delete;
	AudioCapture(AudioCapture &&) = delete;
	AudioCapture &operator=(AudioCapture &&) = delete;

	// Null, or a source already removed, is none for now. With the source it is on already
	// nothing changes, and what could not start is tried again.
	void follow(obs_source_t *source) noexcept;
	// Audio is kept only while they run. `kept` has the last of a run a moment after its end,
	// and the first follow() after that logs what was lost. If they run again before, it is
	// logged with what is lost then.
	void setBuffersRunning(bool running) noexcept;
	// The callback never runs again once this returns, and `kept` gets nothing more: the
	// thread is waited for until it has encoded what was captured. A source on its way out is
	// not waited for. Returns the last counts(), which start over.
	AudioCounts stop() noexcept;

	// Of all the sources since the last stop(). Empty while there has been none.
	std::optional<AudioIntakeStats> stats() const noexcept;
	std::optional<AudioFeedStats> feedStats() const noexcept;
	AudioCounts counts() const noexcept;

private:
	// Shared with the source's destroy signal, which can come long after the capture left the
	// source, or is gone itself.
	struct Attachment {
		std::mutex mutex;
		// Null once destroyed.
		obs_source_t *source = nullptr;
		// Keeps this for the signal, until it comes or is disconnected.
		std::shared_ptr<Attachment> self;
	};

	bool isOn(const obs_source_t *source) const noexcept;
	bool attach(obs_source_t *source) noexcept;
	void leave() noexcept;
	uint64_t lostPackets() const noexcept;
	void logLosses() noexcept;
	static void handleDestroy(void *data, calldata_t *) noexcept;

	AudioRing &kept_;
	EncoderFactory encoders_;
	std::unique_ptr<AudioThread> thread_;
	// Of the source the callback is on, both null if none.
	std::shared_ptr<Attachment> attachment_;
	OBSWeakSourceAutoRelease source_;
	bool buffersRunning_ = false;
	// Of this run of the buffers, the first of them also of the source it is on.
	bool sourceLogged_ = false;
	bool failureLogged_ = false;
	uint64_t lostBefore_ = 0;
	// Packets dropped in the runs that have ended, until their losses are logged.
	std::optional<uint64_t> lostInRun_;
	// What the feed had counted by then. Goes with the thread.
	AudioFeedStats logged_;
};

} // namespace tapeloop::obs
