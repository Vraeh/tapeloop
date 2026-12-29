// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/ReplayPlayerState.hpp"

namespace tapeloop::obs {

class CaptureManager;
class SequencePlayer;

// On the UI thread, for the replay on air. Neither call may fail.
class AirAudio {
public:
	AirAudio() = default;
	virtual ~AirAudio() = default;

	AirAudio(const AirAudio &) = delete;
	AirAudio &operator=(const AirAudio &) = delete;
	AirAudio(AirAudio &&) = delete;
	AirAudio &operator=(AirAudio &&) = delete;

	// inReplay is as far as memory tells: what is on disk is only read as it plays.
	virtual AirSilence missing(bool inReplay) const noexcept = 0;
	virtual void play() noexcept = 0;
};

// On the UI thread, for the library's current replay.
bool putOnAirWithAudio(const CaptureManager &manager, SequencePlayer &sequence);
bool putOnAirWithAudio(const CaptureManager &manager, SequencePlayer &sequence, AirAudio &audio);

// On the UI thread, for the replay on air.
void toggleAirAudio(const CaptureManager &manager, SequencePlayer &sequence) noexcept;
void toggleAirAudio(const CaptureManager &manager, SequencePlayer &sequence, AirAudio &audio) noexcept;

} // namespace tapeloop::obs
