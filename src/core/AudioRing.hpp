// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioBlock.hpp"
#include "core/AudioRun.hpp"
#include "core/MediaTime.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace tapeloop {

// The most samples a packet can play. Those of AAC have 1024, and this is what 16 bits hold,
// so what keeps a packet can count them in as many.
inline constexpr uint32_t kMaxAudioPacketSamples = 65'535;

// How much of the latest audio stays whatever the buffers hold. A GOP gets to its buffer
// some time after it starts, more when its encoder has just started, and its audio must not
// be gone by then.
inline constexpr Nanoseconds kRecentAudio = std::chrono::seconds(5);

// The earliest of what SourceBuffer::oldestStart gives for each buffer, empty when none of
// them holds anything.
std::optional<Nanoseconds> earliestStart(std::span<const std::optional<Nanoseconds>> starts) noexcept;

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

// How far the audio of a ring goes.
struct AudioReach {
	// The end of the last packet, or the start of a run that has come since and starts before
	// it. The lowest time there is while no packet has come.
	Nanoseconds until = Nanoseconds::min();
	// Whether more may come, as expectMore() was last told.
	bool more = false;
};

// The encoded audio of the one source whose audio replays carry, shared by the buffers of
// every video source. One thread starts runs and pushes their packets while any other reads;
// what a reader gets shares the blocks, so nothing done to the ring later changes it.
//
// Unlike a SourceBuffer it has no window or byte budget and lets go of nothing as packets
// come: which audio is still needed depends on the buffers, so it grows until evict() is
// called.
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

	// Keeps the next packet of the run, or returns false. It is refused if no run in a valid
	// format is open, if it has no data, which a decoder can take for the end of the stream,
	// if it plays no samples or more than kMaxAudioPacketSamples, or if its time is not after
	// that of the one before it in the run. Without it there is a hole in the run, so false
	// means that nothing else is kept until another run starts, which is up to the caller.
	// If it throws, all that was held still is, but this packet is lost, and the ring waits
	// for another run just the same.
	[[nodiscard]] bool push(const EncodedAudioPacket &packet);

	// For whoever pushes: whether the ring can go further than it does now. False at first.
	// Said after the last packets are in, since who reads false waits for nothing else.
	void expectMore(bool more) noexcept;

	AudioReach reach() const noexcept;

	// The blocks that slices of [from, to), or of any part of it, need, in order: a slice of
	// them is the one of all the ring holds. The one being filled is a copy. Blocks are whole,
	// so they can have packets that no slice needs.
	std::vector<std::shared_ptr<const AudioBlock>> clip(Nanoseconds from, Nanoseconds to) const;

	// False for the copy that clip() gives of the block being filled.
	bool holds(const AudioBlock &block) const;

	AudioRingStats stats() const;

	// Lets go of the audio that no GOP can need, given the earliestStart of the buffers and
	// the time on the OBS clock before they were asked. Audio is needed if it is heard from
	// that start on, or in the last kRecentAudio, and so are the packet before it in its run
	// and the priming of a run that starts there. Blocks go whole, from the oldest on until
	// one is needed.
	//
	// The block being filled goes too, once audio has stopped coming for as long as the
	// longest packet lasts: until then the next one could still need it. The run stays open
	// and goes on as after clear().
	//
	// The buffers go on between the question and this call. If the oldest GOP went, its audio
	// stays until the next call. If one came that starts before the answer, as when a buffer
	// has just started, its audio is no older than kRecentAudio, so it stays too. With a time
	// taken after the answer it might not.
	//
	// Any thread can call it, and it allocates nothing.
	void evict(std::optional<Nanoseconds> oldestStart, Nanoseconds now) noexcept;

	// Drops every packet and the counters, and reach() starts again, except for whether more
	// may come. A run that is open stays open and goes on: its next packet has the index it
	// would have had. After a packet that was refused or lost the ring still waits for another
	// run. It allocates nothing.
	void clear() noexcept;

private:
	void sealLocked();
	// The packet after a full block in its run, null if there is none.
	const AudioPacketRecord *packetAfterLocked(size_t block) const noexcept;
	// Lets go of the oldest block unless a GOP that starts at `from` or later can need it.
	// False when there is none to let go of.
	bool evictOldest(Nanoseconds from) noexcept;

	mutable std::mutex mutex_;
	std::deque<std::shared_ptr<const AudioBlock>> blocks_;
	AudioBlockBuilder builder_;
	// False until a run starts, and again after a packet of it is refused or lost.
	bool open_ = false;
	// The time of the last packet of the run, held or not. Empty before the first.
	std::optional<Nanoseconds> lastTime_;
	AudioReach reach_;
	uint64_t refusedPackets_ = 0;
	uint64_t runs_ = 0;
};

} // namespace tapeloop
