// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioIntake.hpp"
#include "core/CapturedAudio.hpp"

#include "obs/AudioThread.hpp"

#include <obs.hpp>

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>

namespace tapeloop::obs {

// The format of OBS's mix, which every packet comes in. Not valid() while OBS has no audio.
AudioFormat mixFormat() noexcept;

// The capture callback libobs runs with each packet of a source, whose param is the
// RawAudioRing it goes into. It runs on the source's own thread, inside three of its
// mutexes: it takes no lock, never allocates, waits or logs, and makes only the libobs calls
// that read a value of the source or the clock.
void captureAudio(void *ring, obs_source_t *source, const audio_data *audio, bool muted) noexcept;

// Captures the audio of one source at a time for the replays: the callback on the source, and
// the ring and the thread it hands the audio to, which go on over a change of source.
//
// It is on the source whether the buffers run or not. Only a clock that has had all the audio
// of a source knows where the program has it: one with a clock of its own drifts from OBS's,
// and one that starts to listen later cannot tell by how much.
//
// It keeps no source alive. OBS lets go of a global audio device that is switched off, and of
// a source deleted from its scenes, without the remove signal: held here, the device would
// stay open, and undoing the deletion would bring the source back under another name and UUID.
//
// Every call runs on the UI thread, and none from inside a libobs callback, except the signal
// that a source was created: it comes without a lock of any source.
class AudioCapture {
public:
	AudioCapture() = default;
	~AudioCapture() { stop(); }

	AudioCapture(const AudioCapture &) = delete;
	AudioCapture &operator=(const AudioCapture &) = delete;
	AudioCapture(AudioCapture &&) = delete;
	AudioCapture &operator=(AudioCapture &&) = delete;

	// Captures this source from here on, and no longer the one before; null, or a source
	// already removed, is none for now. The callback stays as it is if it is on the source
	// already, so this can be called again and again. What cannot start is tried again by the
	// next call.
	void follow(obs_source_t *source) noexcept;
	// Only for the log, which has nothing of this while the buffers are stopped: the next
	// follow() says which source it is on, or once what cannot start, and the end of the run
	// how much audio was lost in it. A run of theirs ends with stop() too.
	void setBuffersRunning(bool running) noexcept;
	// Takes the callback off, ends the thread and forgets the source, in that order. The
	// callback never runs again once this returns, and a source on its way out is not waited
	// for.
	void stop() noexcept;

	// Of all the sources since the last stop(). Empty while nothing has been captured.
	std::optional<AudioIntakeStats> stats() const noexcept;

private:
	// What the source's destroy signal touches. libobs destroys sources one after another on a
	// thread of its own, so the signal can come long after the capture left the source, or is
	// gone itself.
	struct Attachment {
		std::mutex mutex;
		// Null once the source is destroyed.
		obs_source_t *source = nullptr;
		// Keeps this for the signal, until it comes or is disconnected.
		std::shared_ptr<Attachment> self;
	};

	bool isOn(const obs_source_t *source) const noexcept;
	bool attach(obs_source_t *source) noexcept;
	void leave() noexcept;
	uint64_t lostPackets() const noexcept;
	static void handleDestroy(void *data, calldata_t *) noexcept;

	std::unique_ptr<AudioThread> thread_;
	// The source the callback is on, both null if none.
	std::shared_ptr<Attachment> attachment_;
	OBSWeakSourceAutoRelease source_;
	bool buffersRunning_ = false;
	// Of this run of the buffers, the first of them also of the source it is on.
	bool sourceLogged_ = false;
	bool failureLogged_ = false;
	uint64_t lostBefore_ = 0;
};

} // namespace tapeloop::obs
