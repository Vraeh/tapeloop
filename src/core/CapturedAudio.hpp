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
	// The number of OBS's speaker_layout.
	uint32_t layout = 0;

	bool operator==(const AudioFormat &) const = default;

	// A layout OBS knows with as many channels as it has, and a rate whose timebase a
	// Rational can hold.
	bool valid() const noexcept;
};

// One packet as the capture callback gets it, without its samples. Plain data, so that
// the callback can copy it without allocating.
struct CapturedAudio {
	AudioFormat format;
	// Can be zero: a source can send no frames, and OBS's resampler can hold back all it got.
	uint32_t frames = 0;
	// As the source stamped it. Not every source uses the OBS clock, so any value is
	// possible.
	uint64_t rawTime = 0;
	// The OBS clock when the packet arrived.
	Nanoseconds arrival{0};
	// The source's sync offset when the packet arrived.
	Nanoseconds syncOffset{0};
	// Where OBS's buffer of the source starts on the OBS clock once the packet is in it:
	// what obs_source_get_audio_timestamp gives in the callback. Zero or less if unknown.
	Nanoseconds bufferStart{0};
	// Another number for another source, and for the same one if its callback was off in
	// between. Packets lost after the callback are no reason for one.
	uint64_t source = 0;

	bool valid() const noexcept;
};

// Where the samples of a captured packet belong on the OBS clock.
struct TimedAudio {
	// When the first frame plays in the program, sync offset included.
	Nanoseconds time{0};
	uint32_t frames = 0;
	// The packet's own, unchanged.
	uint64_t rawTime = 0;
	// The offset `time` includes, which can differ from the packet's: OBS appends audio
	// that continues what it has without looking at the offset.
	Nanoseconds syncOffset{0};
	// Within a run the format and the source stay the same and no time moves back.
	uint64_t run = 0;
	// The packet does not continue the one before it to the sample. Always set on the
	// first of a run.
	bool discontinuity = false;
};

// The channels of an OBS speaker_layout, zero for a number that is none.
uint32_t layoutChannels(uint32_t layout) noexcept;

// How long the frames last, rounded down to a nanosecond as libobs does. For the time
// inside contiguous audio, convert all the frames since its start: the lengths of single
// packets, each rounded, drift away from it. Saturates, and is zero for a rate of zero.
Nanoseconds framesToTime(uint64_t frames, uint32_t sampleRate) noexcept;

} // namespace tapeloop
