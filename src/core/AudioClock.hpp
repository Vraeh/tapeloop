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
// It has to be told all that libobs was, so give it every packet of the source that reaches
// the callback, in order: also one without frames, and one whose samples are lost later.
//
// What it cannot see is left out:
// - The delay of libobs's resampler, a third of a millisecond at 44.1 kHz. It has no getter,
//   and is zero for a source already in OBS's format. Only a packet that starts the source's
//   buffer shows it.
// - The correction libobs takes from the video of a source on another clock when it draws a
//   frame. Here it always comes from the audio.
// - A source both unbuffered and decoupled from its video, whose correction libobs works out
//   again on every packet.
// - That the source's buffer ran short, until the next packet. Each time the buffer has too
//   little for a tick of 1024 frames, what is left of it and all that is appended after it
//   play up to a tick later. The start of the buffer shows it when the next packet comes,
//   and the audio is timed right from there on, but what was given out before and had not
//   played yet keeps its earlier time.
// - That it ran short by less than half a sample. The audio is up to a tick early for as long
//   as the packets keep coming in time. If it was in the tick the buffer started in, the next
//   time it runs short counts as a whole tick, and the audio is late by the part before the
//   start until a packet is placed by its own time.
// - A tick between libobs taking the packet and the callback reading the start of the buffer.
//   It is rare, and matters only to a packet that came just in time: the audio is then given
//   a tick late until the buffer runs short or starts again. If that packet started the
//   buffer inside a tick, the audio is given early instead, by the rest of that tick, until a
//   packet is placed by its own time.
// - Where libobs had the audio when the clock starts on a source that was running. It can be
//   off by up to 70 ms, by as much as the buffer had run short and by a sync offset the
//   program has not applied yet, until libobs and the clock both place a packet by its own
//   time. If a gap followed the packet that started the buffer, the sync offset adds to the
//   70 ms. On another clock it is also off by what the two drifted since the source started,
//   180 ms an hour at 50 parts per million, and by how much later or earlier the first packet
//   here came than the source's own first, until the correction is taken again. A clock that
//   gets the source's first packet has none of this.
// - Whether the buffer starts with a packet or a tick ended there by chance, within 0.1 ms, or
//   2 ms if no end of a tick was seen yet. A source on another clock can then take a
//   correction that libobs did not take, or miss one, and is off by how late the packet was
//   from there on. When the correction is taken again, a source that is resampled, or a
//   callback over 0.1 ms after libobs took the packet, is always outside the 0.1 ms, and a
//   start that falls on the end of a tick is missed.
// - Which correction libobs used when the old one and a new one put a packet at nearly the
//   same place. The old one can be kept by mistake, and later audio can be up to 140 ms off
//   until the correction is taken again.
// - A correction taken again, as libobs does at the maximum audio buffering, that puts the
//   audio less than three ticks past the end of the last while no end of a tick was seen yet.
//   It is missed, and the audio is off by as long as the packets were held up, 0.2 s in a
//   stall of 0.2 s, until it is taken once more.
// - Audio that libobs leaves out: of a source on "Monitor Only", and past the 1000 ticks that a
//   buffer holds, 21 s at 48 kHz. It gets a time but never plays, and what comes after it can
//   be off until a packet is placed by its own time.
// - Without the start of the buffer, none of what the audio thread does: that the buffer ran
//   short, a tick each time and adding up until a packet is placed by its own time; that the
//   buffer of a source that stopped was emptied, so the next packet is placed by its own time
//   even if here it is close enough to be appended; and that at the maximum audio buffering
//   libobs dropped the source's audio and took its correction again.
//
// It belongs to one thread at a time, never reads a clock and never allocates.
class AudioClock {
public:
	// Empty for a packet that is not valid(), with nothing changed, and for one without
	// frames. libobs counts that one too, so it can decide where the audio after it goes,
	// but it starts no run.
	//
	// Another source number is timed afresh, in a new run, so a source keeps its number for
	// as long as its callback stays on. Lost samples need no other number: the caller knows
	// which are missing, and nothing here marks them. Only if packets never got here is it a
	// last resort, and neither way is right then. Under the same number, less than 70 ms of
	// them pull all the audio after them early by what is missing. Another number forgets
	// what libobs keeps: the audio of a source on another clock is then off by what the two
	// clocks drifted since it started, and a sync offset the program has not applied yet is
	// applied.
	//
	// A run can start before the end of the last one. If the source is the same, libobs
	// dropped what it had not played yet from that point on.
	std::optional<TimedAudio> place(const CapturedAudio &packet) noexcept;

private:
	// Where libobs would put a packet by its timestamp, before the sync offset.
	struct Placement {
		uint64_t position = 0;
		// It goes after what the source has, wherever that ends.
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
	// The runs given out so far, over all the sources.
	uint64_t runs_ = 0;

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
	// It does not go on from the last packet given out.
	bool apart_ = true;

	// Where the source's buffer last started, and the last of those places known to be the
	// end of a tick. Zero is not known.
	Nanoseconds bufferStart_{0};
	Nanoseconds tickEnd_{0};

	// The last packet of the source given out: its format, and its end if there is one.
	// Packets without frames can move the contiguous audio away from there.
	AudioFormat format_;
	std::optional<Nanoseconds> lastEnd_;
};

} // namespace tapeloop
