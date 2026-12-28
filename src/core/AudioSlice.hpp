// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioBlock.hpp"
#include "core/AudioRun.hpp"
#include "core/Gop.hpp"
#include "core/MediaTime.hpp"

#include <cstddef>
#include <memory>
#include <span>
#include <vector>

namespace tapeloop {

// The audio of a span of time as a decoder takes it: the packets heard in it, and before
// them those it has to decode first, flagged as pre-roll. It has none if nothing is heard.
struct AudioSlice {
	// In the order they were encoded, whole, so what they play can start before the span and
	// end after it. Their data is that of the blocks below, so it is valid as long as this
	// slice, or a copy of it, holds them.
	std::vector<EncodedAudioPacket> packets;
	// The ones the packets are in and no other, which the slice keeps alive.
	std::vector<std::shared_ptr<const AudioBlock>> blocks;
	// When the last of what is heard ends, as endTimeOf gives it, which can be after the span.
	// What is recorded after the span never changes it, so slices of one span taken at two
	// moments can be compared by it. Zero if nothing is heard.
	Nanoseconds endTime{0};
	// Of the data of the packets, pre-roll included.
	size_t byteSize = 0;

	bool empty() const noexcept { return packets.empty(); }
	// The run of the last packet, null if there is none. Those of the others can be other
	// objects, with other starts, but their codec, format and configuration are the same.
	// Valid as long as the blocks are held.
	const AudioRun *run() const noexcept { return blocks.empty() ? nullptr : &blocks.back()->run(); }
};

// The audio heard in [from, to), out of blocks in the order AudioRing::clip gives them. A
// packet is heard from its time on, or from the start of its run if that is later, until its
// endTimeOf.
//
// The packet before the first one heard in its run comes too, as pre-roll. A run that starts
// in the span brings all its priming, which tells a decoder that another run starts there. If
// the packet before one is not in the blocks, that one cannot be decoded right, so it is not
// heard and can only be pre-roll. A clip of the span, or of a wider one, has it.
//
// A slice has one codec, format and configuration. If what is heard has several, only the
// packets of the last are in it.
//
// The blocks far from the span cost little, so a long clip can be gone through a little at a
// time. It throws nothing but std::bad_alloc.
AudioSlice sliceAudio(std::span<const std::shared_ptr<const AudioBlock>> blocks, Nanoseconds from, Nanoseconds to);

// The audio of a GOP, from its first frame to the end of its last one. If the next GOP starts
// later than that, what is only heard between the two is in the slice of neither.
AudioSlice sliceAudio(std::span<const std::shared_ptr<const AudioBlock>> blocks, const Gop &gop);

// Whether the slice of [from, to), or of any part of it, can need one of these packets, some
// that follow each other in a run: those heard in it, the one before each, and all the priming
// of a run that starts in it. `next` is the packet after them in their run, null if there is
// none. A slice of the blocks this gives is the one of all there are.
//
// It counts what ends right at `from`, since an end can be 1 ns early.
bool sliceNeeds(std::span<const AudioPacketRecord> packets, const AudioRun &run, const AudioPacketRecord *next,
		Nanoseconds from, Nanoseconds to) noexcept;

// A block that a replay in memory needs, by when it is needed rather than by itself, since it
// may be gone by then.
struct LiveAudioBlock {
	std::weak_ptr<const AudioBlock> block;
	// When what it can play starts, and when the last packet that sliceNeeds looks at ends.
	Nanoseconds start{0};
	Nanoseconds until{0};

	// As sliceNeeds says.
	bool neededBy(Nanoseconds from, Nanoseconds to) const noexcept
	{
		return from < to && start < to && until >= from;
	}
};

// One for each of the blocks, which are in the order AudioRing::clip gives them.
std::vector<LiveAudioBlock> liveAudioOf(std::span<const std::shared_ptr<const AudioBlock>> blocks);

// The slice of a whole span out of those of its parts, each of which starts where the one
// before ends. The blocks and runs of each can be others, as those read from different chunks
// are, so a packet that two of them have is told by its time, its length and its data. It is
// in the slice once.
//
// As in any slice, only the packets of the last format heard are in it. A part does not tell
// of others that it left out, so one with two changes in it, there and back, counts as none.
//
// If a run took the place of what one part has after the next was recorded, the later one
// wins, as it does in an AudioRing, so nothing sounds twice. It throws nothing but
// std::bad_alloc.
AudioSlice joinSlices(std::span<const AudioSlice> parts);

struct AudioRead {
	// Empty when nothing is heard there, or when it is unavailable.
	AudioSlice slice;
	// There may be audio there, and it may well be read later: memory ran out, or its file
	// could not be opened or read just then.
	bool unavailable = false;
	// Some of the audio there cannot be read, now or later. The slice has the rest.
	bool damaged = false;
	// Why, for the log, if either is set. It is in the source's own memory: valid until its
	// next read. Never null.
	const char *reason = "";
};

// sliceAudio for whoever cannot let it throw.
AudioRead readAudio(std::span<const std::shared_ptr<const AudioBlock>> blocks, Nanoseconds from,
		    Nanoseconds to) noexcept;

#ifdef TAPELOOP_COUNT_COMPARISONS
// The configurations compared so far, so that a test can bound what slicing costs without
// timing it. Only the test project builds it.
size_t audioConfigComparisons() noexcept;
#endif

} // namespace tapeloop
