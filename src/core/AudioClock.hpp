// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/CapturedAudio.hpp"
#include "core/MediaTime.hpp"

#include <cstdint>
#include <optional>

namespace tapeloop {

// Works out where libobs puts the audio of one source in the program, from the packets the
// capture callback gets. It repeats what source_output_audio_data does in libobs, down to
// what looks odd there, because replay audio has to match what the program had.
//
// Three things it cannot see are left out:
// - The delay of libobs's resampler. It has no getter, and is zero for a source already in
//   OBS's format.
// - The correction libobs takes from the video of a source on another clock when it draws a
//   frame. Here it always comes from the audio.
// - A source both unbuffered and decoupled from its video, whose correction libobs works out
//   again on every packet.
//
// It never reads a clock and never allocates.
class AudioClock {
public:
	// Takes the packets in the order they were captured. Empty, with nothing changed, for a
	// packet that is not valid().
	std::optional<TimedAudio> place(const CapturedAudio &packet) noexcept;

private:
	bool started_ = false;

	// These follow libobs's arithmetic, which wraps around: a source can stamp its packets
	// anywhere in 64 bits.
	//
	// What takes the source's timestamps to the OBS clock.
	uint64_t adjust_ = 0;
	// Where the next packet should start, as the source stamps it and on the OBS clock. Zero
	// is nothing expected, also when a source's own timestamps get there.
	uint64_t expectedRaw_ = 0;
	uint64_t expectedPlace_ = 0;
	// The offset of the last packet, applied or not.
	Nanoseconds lastOffset_{0};

	// The contiguous audio so far: its start, its frames, and the offset its place includes.
	Nanoseconds start_{0};
	uint64_t frames_ = 0;
	Nanoseconds placedOffset_{0};
};

} // namespace tapeloop
