// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/ReplayFormat.hpp"
#include "core/ReplayPlayerState.hpp"

namespace tapeloop::obs {

class CaptureManager;
class SequencePlayer;

// The audio of the replays, for the one that goes on air. On the UI thread. Neither call may
// fail, as the replay is on air by then.
class AirAudio {
public:
	AirAudio() = default;
	virtual ~AirAudio() = default;

	AirAudio(const AirAudio &) = delete;
	AirAudio &operator=(const AirAudio &) = delete;
	AirAudio(AirAudio &&) = delete;
	AirAudio &operator=(AirAudio &&) = delete;

	// None if there is audio to play. Reads nothing from disk.
	virtual AirSilence missing(const ReplayIndex &replay) const noexcept = 0;
	// Until the replay just put on air leaves it. The next one is silent unless asked again.
	virtual void play() noexcept = 0;
};

// Puts the library's current replay on air with its audio, on the UI thread, as
// SequencePlayer::putOnAirWithAudio() says and as the manager's settings have it.
bool putOnAirWithAudio(const CaptureManager &manager, SequencePlayer &sequence);
bool putOnAirWithAudio(const CaptureManager &manager, SequencePlayer &sequence, AirAudio &audio);

} // namespace tapeloop::obs
