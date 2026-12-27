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
// what looks odd there, because replay audio has to match what the program had. What it
// cannot see, and how far off that leaves the audio, is in docs/architecture.md, under the
// replay audio source's thread.
//
// It needs every packet of the source that reaches the callback, in order: also one without
// frames, and one whose samples are lost later. It belongs to one thread at a time, never
// reads a clock and never allocates.
class AudioClock {
public:
	// Empty for a packet that is not valid(), with nothing changed, and for one without
	// frames, which still counts for where the audio after it goes.
	//
	// Another source number is timed afresh, in a new run, so a source keeps its number while
	// its callback stays on, also when samples are lost. Only a packet lost whole gives it
	// another, at the cost docs/architecture.md tells.
	//
	// A run can start before the end of the last one: if the source is the same, libobs
	// dropped what it had not played yet from that point on.
	std::optional<TimedAudio> place(const CapturedAudio &packet) noexcept;

private:
	struct Placement {
		// Before the sync offset.
		uint64_t position = 0;
		// After what the source has, wherever that ends.
		bool append = false;
		// The buffer was emptied and starts at the arrival, without the offset.
		bool restarted = false;
	};
	Placement followTimestamps(const CapturedAudio &packet, bool first) noexcept;
	void followBuffer(const CapturedAudio &packet, bool first, Placement &placement) noexcept;
	bool keepsCorrection(const CapturedAudio &packet, uint64_t position) const noexcept;
	bool startsBuffer(const CapturedAudio &packet, Nanoseconds place) const noexcept;
	void followUnderruns(const CapturedAudio &packet) noexcept;
	Nanoseconds audioEnd() const noexcept;

	bool started_ = false;
	uint64_t source_ = 0;
	uint64_t runs_ = 0;

	// These follow libobs's arithmetic, which wraps around: a source can stamp its packets
	// anywhere in 64 bits.
	//
	// From the source's timestamps to the OBS clock.
	uint64_t adjust_ = 0;
	// Of the next packet, as the source stamps it and on the OBS clock. Zero is nothing
	// expected, also when a source's own timestamps get there.
	uint64_t expectedRaw_ = 0;
	uint64_t expectedPlace_ = 0;
	// Of the last packet, applied or not.
	Nanoseconds lastOffset_{0};

	// The contiguous audio so far, and the offset its place includes.
	Nanoseconds start_{0};
	uint64_t frames_ = 0;
	Nanoseconds placedOffset_{0};
	// It does not go on from the last packet given out.
	bool apart_ = true;

	// The last start of the source's buffer, and the last one known to be the end of a tick.
	// Zero is not known.
	Nanoseconds bufferStart_{0};
	Nanoseconds tickEnd_{0};

	// Of the last packet given out. Packets without frames can move the contiguous audio away
	// from its end.
	AudioFormat format_;
	std::optional<Nanoseconds> lastEnd_;
};

} // namespace tapeloop
