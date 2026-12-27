// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/AirAudio.hpp"

#include "obs/CaptureManager.hpp"
#include "obs/SequencePlayer.hpp"

namespace tapeloop::obs {

namespace {

class ReplayAudio final : public AirAudio {
public:
	explicit ReplayAudio(const CaptureManager &manager) : manager_(manager) {}

	AirSilence missing(const ReplayIndex & /*replay*/) const noexcept override
	{
		if constexpr (!kReplayAudioSupported) {
			return AirSilence::Unsupported;
		} else if (!manager_.settings().replayAudio.chosen()) {
			return AirSilence::NoAudioSource;
		} else {
			// The audio is captured, but no replay is written with it.
			return AirSilence::NotInReplay;
		}
	}

	// Never asked for while missing() has a reason for every replay. Once it has not, this
	// has to play the audio, since the program may be muted for it.
	void play() noexcept override {}

private:
	const CaptureManager &manager_;
};

} // namespace

bool putOnAirWithAudio(const CaptureManager &manager, SequencePlayer &sequence)
{
	ReplayAudio audio(manager);
	return putOnAirWithAudio(manager, sequence, audio);
}

bool putOnAirWithAudio(const CaptureManager &manager, SequencePlayer &sequence, AirAudio &audio)
{
	return sequence.putOnAirWithAudio(manager.library().current(), manager.settings().airAudioMode, audio);
}

} // namespace tapeloop::obs
