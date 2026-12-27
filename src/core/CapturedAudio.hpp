// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/MediaTime.hpp"

#include <cstdint>

namespace tapeloop {

// The format OBS mixes in, which it converts every source to before the capture callback.
// The samples are always planar floats.
struct AudioFormat {
	uint32_t sampleRate = 0;
	uint32_t channels = 0;
	// A speaker_layout of libobs.
	uint32_t layout = 0;

	bool operator==(const AudioFormat &) const = default;

	// The layout has as many channels, and the timebase of the rate fits in a Rational.
	bool valid() const noexcept;
};

// A packet of the capture callback, without its samples. Plain data, so that the callback
// can copy it without allocating.
struct CapturedAudio {
	AudioFormat format;
	// Can be zero: OBS's resampler can hold back all it got.
	uint32_t frames = 0;
	// As the source stamped it. Not every source uses the OBS clock, so any value is
	// possible.
	uint64_t rawTime = 0;
	// On the OBS clock.
	Nanoseconds arrival{0};
	Nanoseconds syncOffset{0};
	// Where OBS's buffer of the source starts with the packet in it, on the same clock: what
	// obs_source_get_audio_timestamp gives in the callback. Zero or less if unknown.
	Nanoseconds bufferStart{0};
	// Another number for another source, and for the same one if its callback was off in
	// between or a packet of it was lost whole.
	uint64_t source = 0;

	bool valid() const noexcept;
};

struct TimedAudio {
	// When the first frame plays in the program, on the OBS clock, sync offset included.
	Nanoseconds time{0};
	uint32_t frames = 0;
	uint64_t rawTime = 0;
	// The offset `time` includes, which can differ from the packet's: OBS appends audio
	// that continues what it has without looking at the offset.
	Nanoseconds syncOffset{0};
	// Within a run the format and the source stay the same and no time moves back.
	uint64_t run = 0;
	// Always set on the first packet of a run.
	bool discontinuity = false;
};

// Zero for a number that is no speaker_layout.
uint32_t layoutChannels(uint32_t layout) noexcept;

// Rounded down to a nanosecond as libobs does. Inside contiguous audio, convert all the
// frames since its start: the rounded lengths of single packets add up to a drift. Saturates,
// and is zero for a rate of zero.
Nanoseconds framesToTime(uint64_t frames, uint32_t sampleRate) noexcept;

} // namespace tapeloop
