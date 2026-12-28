// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/AirAudio.hpp"

#include "obs/CaptureManager.hpp"
#include "obs/SequencePlayer.hpp"

namespace tapeloop::obs {

namespace {

class ReplayAudio final : public AirAudio {
public:
	ReplayAudio(const CaptureManager &manager, SequencePlayer &sequence) : manager_(manager), sequence_(sequence) {}

	AirSilence missing(bool inReplay) const noexcept override
	{
		if constexpr (!kReplayAudioSupported) {
			return AirSilence::Unsupported;
		} else if (!manager_.settings().replayAudio.chosen()) {
			return AirSilence::NoAudioSource;
		} else {
			return inReplay ? AirSilence::None : AirSilence::NotInReplay;
		}
	}

	void play() noexcept override { sequence_.startAudio(manager_.replayLevel()); }

private:
	const CaptureManager &manager_;
	SequencePlayer &sequence_;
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

} // namespace tapeloop::obs
