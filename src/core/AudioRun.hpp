// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/CapturedAudio.hpp"
#include "core/MediaTime.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace tapeloop {

enum class AudioCodec { AacLc };

// One run of an audio encoder: audio in one format, with one configuration and without a
// gap. A run of an AudioClock can have gaps, so every TimedAudio::discontinuity starts
// another of these. The encoder makes it, and what holds the packets of the run shares it
// between threads, so it never changes.
struct AudioRun {
	AudioCodec codec = AudioCodec::AacLc;
	AudioFormat format;
	// What a decoder needs before the first packet, as the encoder reports it: for AAC, the
	// AudioSpecificConfig.
	std::vector<uint8_t> config;
	// When the first sample that is heard plays, on the OBS clock.
	Nanoseconds start{0};

	// When a sample plays, counted from the first one heard: those of the priming are
	// negative. Worked out from the start of the run and rounded towards it, as an
	// AudioClock does, so that the two do not drift apart. Saturates.
	Nanoseconds timeOf(int64_t sample) const noexcept;
};

// One packet as an audio encoder gives it out. The data is only borrowed for the duration
// of the call that receives it.
struct EncodedAudioPacket {
	std::span<const uint8_t> data;
	// When its first sample plays, on the OBS clock.
	Nanoseconds time{0};
	// How many it plays in each channel. The last packet of a run can have fewer than the
	// others.
	uint32_t samples = 0;
	// Decoded only to prepare the decoder, not heard. A packet decodes right only after the
	// one before it in its run.
	bool preroll = false;
};

} // namespace tapeloop
