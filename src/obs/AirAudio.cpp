// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/AirAudio.hpp"

#include "core/BufferSettings.hpp"
#include "obs/CaptureManager.hpp"
#include "obs/SequencePlayer.hpp"

namespace tapeloop::obs {

namespace {

class ReplayAudio final : public AirAudio {
public:
	ReplayAudio(const CaptureManager &manager, SequencePlayer &sequence)
		: manager_(manager),
		  sequence_(sequence),
		  level_(manager.replayLevel())
	{
	}

	AirSilence missing(bool inReplay) const noexcept override
	{
		if constexpr (!kReplayAudioSupported) {
			return AirSilence::Unsupported;
		} else {
			const BufferSettings &settings = manager_.settings();
			// The source chosen is for the next captures, so it only says why a replay has no audio.
			if (!inReplay) {
				return settings.replayAudio.chosen() ? AirSilence::NotInReplay
								     : AirSilence::NoAudioSource;
			}
			const bool off = level_.gain == 0.0f || settings.replayTracks == 0;
			return off ? AirSilence::TurnedOff : AirSilence::None;
		}
	}

	void play() noexcept override { sequence_.startAudio(level_); }

private:
	const CaptureManager &manager_;
	SequencePlayer &sequence_;
	// Read once, as the fader can move from any thread: play() has the level missing() looked at.
	const ReplayLevel level_;
};

} // namespace

bool putOnAirWithAudio(const CaptureManager &manager, SequencePlayer &sequence)
{
	ReplayAudio audio(manager, sequence);
	return putOnAirWithAudio(manager, sequence, audio);
}

bool putOnAirWithAudio(const CaptureManager &manager, SequencePlayer &sequence, AirAudio &audio)
{
	return sequence.putOnAirWithAudio(manager.library().current(), manager.settings().airAudioMode, audio);
}

void toggleAirAudio(const CaptureManager &manager, SequencePlayer &sequence) noexcept
{
	ReplayAudio audio(manager, sequence);
	toggleAirAudio(manager, sequence, audio);
}

void toggleAirAudio(const CaptureManager &manager, SequencePlayer &sequence, AirAudio &audio) noexcept
{
	sequence.toggleAirAudio(manager.settings().airAudioMode, audio);
}

} // namespace tapeloop::obs
