// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioRun.hpp"
#include "core/CapturedAudio.hpp"
#include "core/MediaTime.hpp"

#include <cstdint>
#include <memory>
#include <span>

namespace tapeloop {

// What an AudioEncoder call reports. An encoder sits in front of C libraries, so failures
// are values, never exceptions.
enum class AudioEncodeStatus {
	Ok,
	// This format cannot be encoded here.
	Unsupported,
	OutOfMemory,
	// The encoder failed, no run is open, or the planes are not one for each channel.
	Failed,
};

// Gets the packets of a run in order, during the call that gives them out.
class AudioPacketSink {
public:
	AudioPacketSink() = default;
	virtual ~AudioPacketSink() = default;

	AudioPacketSink(const AudioPacketSink &) = delete;
	AudioPacketSink &operator=(const AudioPacketSink &) = delete;
	AudioPacketSink(AudioPacketSink &&) = delete;
	AudioPacketSink &operator=(AudioPacketSink &&) = delete;

	// The encoder goes on whatever happens to the packet, so a sink that cannot keep one
	// has to remember it.
	virtual void take(const EncodedAudioPacket &packet) noexcept = 0;
};

// Turns the audio of one run at a time into packets, on one thread. The packets of a run
// follow each other without a gap: first the priming, flagged as pre-roll and timed before
// the start of the run, and then every sample that went in.
class AudioEncoder {
public:
	AudioEncoder() = default;
	virtual ~AudioEncoder() = default;

	AudioEncoder(const AudioEncoder &) = delete;
	AudioEncoder &operator=(const AudioEncoder &) = delete;
	AudioEncoder(AudioEncoder &&) = delete;
	AudioEncoder &operator=(AudioEncoder &&) = delete;

	// Starts a run whose first sample plays at this time, in place of the one that was
	// open. What that one held back is lost: finish() it first to have it.
	virtual AudioEncodeStatus start(const AudioFormat &format, Nanoseconds time) noexcept = 0;
	// The run that is open, with its configuration. Null when none is: before start(),
	// after finish(), and after a call that did not answer Ok, which ends the run and
	// loses what it held back.
	virtual std::shared_ptr<const AudioRun> run() const noexcept = 0;
	// The next samples of the run: a plane for each channel, with this many frames, which
	// can be any number. Packets come out when there is enough for them, later than their
	// samples go in.
	virtual AudioEncodeStatus encode(std::span<const float *const> planes, uint32_t frames,
					 AudioPacketSink &sink) noexcept = 0;
	// Ends the run and gives out what it held back. A run that got no samples has no
	// packets.
	virtual AudioEncodeStatus finish(AudioPacketSink &sink) noexcept = 0;
};

} // namespace tapeloop
