// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/ReplayPlayerState.hpp"

namespace tapeloop::obs {

class CaptureManager;
class SequencePlayer;

// On the UI thread. Neither call may fail, as the replay is on air by then.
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
	// Only for the replay just put on air.
	virtual void play() noexcept = 0;
};

// On the UI thread, for the library's current replay.
bool putOnAirWithAudio(const CaptureManager &manager, SequencePlayer &sequence);
bool putOnAirWithAudio(const CaptureManager &manager, SequencePlayer &sequence, AirAudio &audio);

} // namespace tapeloop::obs
