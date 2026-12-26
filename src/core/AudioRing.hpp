// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioBlock.hpp"
#include "core/AudioRun.hpp"
#include "core/MediaTime.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace tapeloop {

// The most samples a packet can play. Those of AAC have 1024, and this is what 16 bits hold,
// so what keeps a packet can count them in as many.
inline constexpr uint32_t kMaxAudioPacketSamples = 65'535;

struct AudioRingStats {
	// Packet bytes, blocks and packets held, counting the block still being filled.
	size_t bytes = 0;
	size_t blockCount = 0;
	size_t packetCount = 0;
	// Bytes of the configurations of the runs those packets are of, each counted once.
	size_t configBytes = 0;
	// Times of the first and last packet held, priming included. Zero when the ring is
	// empty.
	Nanoseconds oldestTime{0};
	Nanoseconds newestTime{0};
	uint64_t refusedPackets = 0;
	// Started, whether anything of them is held or not.
	uint64_t runs = 0;
};

// The encoded audio of the one source whose audio replays carry, shared by the buffers of
// every video source. One thread starts runs and pushes their packets while any other reads;
// what a reader gets shares the blocks, so nothing done to the ring later changes it.
//
// What is heard is held in the order it plays: a run that starts before the end of the last
// one takes the place of what was to play from there on, as libobs drops it. By their own
// times packets can still overlap where two runs meet, since a packet is kept whole and the
// priming of a run is timed before its start.
class AudioRing {
public:
	AudioRing() = default;

	~AudioRing() = default;
	AudioRing(const AudioRing &) = delete;
	AudioRing &operator=(const AudioRing &) = delete;
	AudioRing(AudioRing &&) = delete;
	AudioRing &operator=(AudioRing &&) = delete;

	// Starts a run in place of the one that was open: the next packets are of this one. The
	// packets held that start to be heard when it starts, or later, give way to it, and so
	// does the pre-roll that is left with nothing to prepare for. Null leaves no run open.
	// If it throws, nothing has changed: the run that was open still is.
	void startRun(std::shared_ptr<const AudioRun> run);

	// Keeps the next packet of the run. It is refused if no run in a valid format is open,
	// if it has no data, which a decoder can take for the end of the stream, if it plays no
	// samples or more than kMaxAudioPacketSamples, or if its time is not after that of the
	// one before it in the run. Without it there is a hole in the run, so the ring then
	// refuses every packet until another run starts.
	// If it throws, all that was held still is, but this packet is lost, and the ring waits
	// for another run just the same.
	void push(const EncodedAudioPacket &packet);

	// The blocks with audio in [from, to), priming included, in order, with a copy of the one
	// being filled if it has any. They are whole, so they can have packets outside it.
	std::vector<std::shared_ptr<const AudioBlock>> clip(Nanoseconds from, Nanoseconds to) const;

	AudioRingStats stats() const;

	// Drops every packet and the counters. The run stays open and goes on: its next packet
	// has the index it would have had.
	void clear();

private:
	void sealLocked();

	mutable std::mutex mutex_;
	std::deque<std::shared_ptr<const AudioBlock>> blocks_;
	AudioBlockBuilder builder_;
	// False until a run starts, and again after a packet of it is refused or lost.
	bool open_ = false;
	// The time of the last packet of the run, held or not. Empty before the first.
	std::optional<Nanoseconds> lastTime_;
	uint64_t refusedPackets_ = 0;
	uint64_t runs_ = 0;
};

} // namespace tapeloop
