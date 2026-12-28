// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioRun.hpp"
#include "core/CapturedAudio.hpp"
#include "core/MediaTime.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace tapeloop {

// The most packets in a block. Of AAC at 48 kHz it is half a second, so blocks are made
// about as often as GOPs.
inline constexpr size_t kAudioBlockPackets = 24;

struct AudioPacketRecord {
	Nanoseconds time{0};
	uint32_t samples = 0;
	bool preroll = false;
	size_t offset = 0;
	size_t size = 0;
};

// When a packet of a run in this format ends. The time of the packet and its length are
// each rounded down, so this can be 1 ns before the time of the next one.
Nanoseconds endTimeOf(const AudioPacketRecord &packet, const AudioFormat &format) noexcept;

// Packets of one run that follow each other: one contiguous block with the data of all of
// them, plus a table describing each, plus the run. It has at least one, and their times are
// strictly increasing. Immutable once built, so it can be shared between threads.
class AudioBlock {
public:
	// Only AudioBlockBuilder can make a Key, so only it can build an AudioBlock, while
	// make_shared can still reach the constructor.
	class Key {
		friend class AudioBlockBuilder;
		Key() = default;
	};

	AudioBlock(Key, std::vector<uint8_t> bytes, std::vector<AudioPacketRecord> packets,
		   std::shared_ptr<const AudioRun> run, uint64_t firstIndex);

	std::span<const AudioPacketRecord> packets() const noexcept { return packets_; }
	std::span<const uint8_t> packetData(size_t index) const noexcept;

	// Valid as long as any block of the run lives. Two blocks are of the same run only if
	// this is the same object, however alike two of them are.
	const AudioRun &run() const noexcept { return *run_; }
	// How many packets the run had before the first one here: zero if the run starts here.
	// The block that goes on from this one has the same run and this plus the packets here.
	uint64_t firstIndex() const noexcept { return firstIndex_; }

	// The time of the first packet, which is before the start of the run if it is priming.
	Nanoseconds startTime() const noexcept { return packets_.front().time; }
	Nanoseconds lastTime() const noexcept { return packets_.back().time; }
	Nanoseconds endTime() const noexcept { return endTimeOf(packets_.back(), run_->format); }

	size_t byteSize() const noexcept { return bytes_.size(); }

private:
	friend class AudioBlockBuilder;

	std::vector<uint8_t> bytes_;
	std::vector<AudioPacketRecord> packets_;
	std::shared_ptr<const AudioRun> run_;
	uint64_t firstIndex_;
};

// Collects the packets of the block being filled, and counts those of the run. Its buffers
// keep their capacity from one block to the next and reserve headroom at the start of each,
// so in steady state appending does not allocate; a snapshot copies the packets into an
// AudioBlock of exactly the right size.
class AudioBlockBuilder {
public:
	bool empty() const noexcept { return packets_.empty(); }
	bool full() const noexcept { return packets_.size() >= kAudioBlockPackets; }
	size_t byteSize() const noexcept { return bytes_.size(); }
	std::span<const AudioPacketRecord> packets() const noexcept { return packets_; }
	Nanoseconds startTime() const noexcept { return packets_.front().time; }
	Nanoseconds lastTime() const noexcept { return packets_.back().time; }
	Nanoseconds endTime() const noexcept { return endTimeOf(packets_.back(), run_->format); }

	// Needs a run and a block that is not full, and times must increase. If it throws,
	// nothing was appended.
	void append(const EncodedAudioPacket &packet);

	// An immutable copy of the packets collected so far, or of the first `count` of them. It
	// must have at least one.
	std::shared_ptr<const AudioBlock> snapshot() const { return snapshot(packets_.size()); }
	std::shared_ptr<const AudioBlock> snapshot(size_t count) const;
	// A copy of the first `count` packets of a block, at least one.
	static std::shared_ptr<const AudioBlock> trim(const AudioBlock &block, size_t count);

	// Drops the packets and starts the next block of the run, keeping the buffers.
	void clear() noexcept;
	// The same without the data's buffer, which the caller gets, to free it outside a lock.
	std::vector<uint8_t> release() noexcept;
	// The data's buffer, when one block far larger than the last left it that way; otherwise
	// the builder keeps it and this is empty. The builder must be empty.
	std::vector<uint8_t> takeExcess() noexcept;

	// The run of the packets appended from now on, none until set, and how many packets of it
	// came before them. Gives back the one it had, to free it outside a lock too. The builder
	// must be empty.
	std::shared_ptr<const AudioRun> setRun(std::shared_ptr<const AudioRun> run, uint64_t firstIndex = 0) noexcept;
	const AudioRun *run() const noexcept { return run_.get(); }

private:
	static std::shared_ptr<const AudioBlock> makeBlock(std::span<const uint8_t> bytes,
							   std::span<const AudioPacketRecord> packets,
							   const std::shared_ptr<const AudioRun> &run,
							   uint64_t firstIndex);

	std::shared_ptr<const AudioRun> run_;
	uint64_t firstIndex_ = 0;
	std::vector<uint8_t> bytes_;
	std::vector<AudioPacketRecord> packets_;
	// Size of the last block, to reserve room for the next one.
	size_t lastByteCount_ = 0;
};

} // namespace tapeloop
