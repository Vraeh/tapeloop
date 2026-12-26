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
// heard and can only be pre-roll. Clip from a packet earlier than the span to have it: a clip
// from its start can leave out the block that ends there.
//
// A slice has one codec, format and configuration. If what is heard has several, only the
// packets of the last are in it.
//
// It throws nothing but std::bad_alloc. It looks at every packet of the blocks.
AudioSlice sliceAudio(std::span<const std::shared_ptr<const AudioBlock>> blocks, Nanoseconds from, Nanoseconds to);

// The audio of a GOP, from its first frame to the end of its last one.
AudioSlice sliceAudio(std::span<const std::shared_ptr<const AudioBlock>> blocks, const Gop &gop);

} // namespace tapeloop
