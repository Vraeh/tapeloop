// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AacConfig.hpp"
#include "core/AudioBlock.hpp"
#include "core/AudioRing.hpp"
#include "core/AudioRun.hpp"
#include "core/AudioSlice.hpp"
#include "core/MediaTime.hpp"

#include "AudioRingModel.hpp"
#include "FuzzInput.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace tapeloop::fuzz {

using AudioBlocks = std::vector<std::shared_ptr<const AudioBlock>>;

inline size_t readSize(FuzzInput &input)
{
	const size_t low = input.byte();
	const size_t high = input.byte();
	return low | high << 8;
}

// Often right where the audio ends or a nanosecond off, as rounding leaves it.
inline Nanoseconds readRunStart(FuzzInput &input, Nanoseconds audioEnd, Nanoseconds videoEnd)
{
	constexpr int64_t kMillisecond = 1'000'000;
	switch (input.byte() % 8) {
	case 0:
		return audioEnd;
	case 1:
		return saturatingAdd(audioEnd, Nanoseconds{1});
	case 2:
		return saturatingAdd(audioEnd, Nanoseconds{-1});
	case 3:
		return saturatingAdd(audioEnd, Nanoseconds{input.byte() * kMillisecond});
	case 4:
		return saturatingAdd(audioEnd, Nanoseconds{-input.byte() * kMillisecond});
	case 5:
		return saturatingAdd(videoEnd, Nanoseconds{(input.byte() - 128) * kMillisecond});
	case 6:
		return saturatingAdd(audioEnd, Nanoseconds{static_cast<int64_t>(input.below(10'000'000'000))});
	default:
		return Nanoseconds{input.i64()};
	}
}

// Audio near a video of [from, to), as the ring gives it to a capture: runs with their
// priming, of packets that at times play later than their run has them.
inline AudioBlocks readAudioBlocks(FuzzInput &input, Nanoseconds from, Nanoseconds to)
{
	constexpr std::array<AudioFormat, 4> kFormats{{{48000, 2, 2}, {44100, 2, 2}, {8000, 1, 1}, {96000, 8, 8}}};
	constexpr size_t kMaxPackets = 1024;
	AudioRing ring;
	AudioRun like;
	like.format = kFormats[0];
	Nanoseconds end = from;
	size_t packets = 0;
	for (int runs = 1 + input.byte() % 4; runs > 0; --runs) {
		const uint8_t shape = input.byte();
		if (shape & 1) {
			like.format = kFormats[shape / 2 % 4];
			// An encoder's own, without which no sound goes to MP4, or the input's.
			const uint8_t length = input.byte();
			if (const auto real = aacLcConfig(like.format); real && length >= 128) {
				like.config.assign(real->begin(), real->end());
			} else {
				const std::span<const uint8_t> config = input.bytes(length % 8);
				like.config.assign(config.begin(), config.end());
			}
		}
		like.start = readRunStart(input, end, to);
		const auto run = std::make_shared<const AudioRun>(like);
		ring.startRun(run);
		int64_t sample = -int64_t{1024} * (shape / 8 % 4);
		Nanoseconds shift{0};
		bool open = true;
		for (int bursts = 1 + shape / 64; bursts > 0; --bursts) {
			const uint8_t kind = input.byte();
			const size_t count = size_t{1} + input.byte();
			const size_t size = size_t{1} + input.byte() % 64;
			uint32_t samples = 1024;
			if (kind % 4 == 2) {
				samples = kMaxAudioPacketSamples;
			} else if (kind % 4 == 3) {
				samples = 1 + static_cast<uint32_t>(readSize(input)) % kMaxAudioPacketSamples;
			}
			if (kind / 4 % 4 == 2) {
				shift = saturatingAdd(shift, Nanoseconds{1});
			} else if (kind / 4 % 4 == 3) {
				shift = saturatingAdd(shift,
						      Nanoseconds{static_cast<int64_t>(input.below(1'000'000'000))});
			}
			// Pre-roll where no encoder has it, which the ring keeps all the same.
			const bool flagged = kind / 32 == 7;
			for (size_t i = 0; i < count && open && packets < kMaxPackets; ++i) {
				const Nanoseconds time = saturatingAdd(run->timeOf(sample), shift);
				sample += samples;
				open = ring.push({payload(packets++, size), time, samples, sample <= 0 || flagged});
			}
		}
		end = saturatingAdd(run->timeOf(sample), shift);
	}
	return ring.clip(Nanoseconds::min(), Nanoseconds::max());
}

// Packet by packet: the blocks and the runs they are in can be others.
inline bool sameAudio(const AudioSlice &a, const AudioSlice &b)
{
	return a.endTime == b.endTime && a.byteSize == b.byteSize &&
	       std::equal(a.packets.begin(), a.packets.end(), b.packets.begin(), b.packets.end(), samePacket) &&
	       (a.empty() || sameConfig(*a.run(), *b.run()));
}

// Whether the packets alone tell where the runs start, as those of a recording do, and neither
// end of [from, to) is between the start of a run and its first packet heard. A chunk does not
// say what run a packet was of, so only then is the slice of [from, to) out of chunks sure to
// be that of the blocks they were made of.
inline bool packetsTellRuns(std::span<const std::shared_ptr<const AudioBlock>> blocks, Nanoseconds from, Nanoseconds to)
{
	const AudioRun *run = nullptr;
	bool heard = false;
	std::vector<Nanoseconds> ends;
	for (const std::shared_ptr<const AudioBlock> &block : blocks) {
		if (!sameConfig(block->run(), blocks.front()->run())) {
			return false;
		}
		for (const AudioPacketRecord &packet : block->packets()) {
			const auto goesOnFrom = [&packet](Nanoseconds end) {
				return packet.time >= saturatingSub(end, Nanoseconds{1}) &&
				       packet.time <= saturatingAdd(end, Nanoseconds{1});
			};
			if (&block->run() != run) {
				run = &block->run();
				heard = false;
				if (!packet.preroll && std::any_of(ends.begin(), ends.end(), goesOnFrom)) {
					return false;
				}
			} else if (heard && (packet.preroll || !goesOnFrom(ends.back()))) {
				return false;
			}
			if (packet.preroll) {
				continue;
			}
			if (!heard && packet.time != run->start) {
				const auto [low, high] = std::minmax(packet.time, run->start);
				if ((from >= low && from <= high) || (to >= low && to <= high)) {
					return false;
				}
			}
			heard = true;
			ends.push_back(endTimeOf(packet, run->format));
		}
	}
	return true;
}

// What everything that takes audio relies on, whatever the file it was read from holds.
inline void requireSound(std::span<const std::shared_ptr<const AudioBlock>> blocks)
{
	const AudioBlock *last = nullptr;
	for (const std::shared_ptr<const AudioBlock> &block : blocks) {
		require(block != nullptr);
		const std::span<const AudioPacketRecord> packets = block->packets();
		require(!packets.empty() && packets.size() <= kAudioBlockPackets);
		require(block->run().format.valid() && sameConfig(block->run(), blocks.front()->run()));
		const bool goesOn = last && &last->run() == &block->run();
		if (goesOn) {
			require(block->firstIndex() == last->firstIndex() + last->packets().size());
			require(block->startTime() > last->lastTime());
		}
		size_t bytes = 0;
		for (size_t i = 0; i < packets.size(); ++i) {
			require(packets[i].samples > 0 && packets[i].samples <= kMaxAudioPacketSamples);
			require(i == 0 || packets[i].time > packets[i - 1].time);
			require(packets[i].size > 0 && packets[i].offset == bytes);
			bytes += packets[i].size;
		}
		require(bytes == block->byteSize());
		last = block.get();
	}
}

inline void requireSound(const AudioSlice &slice)
{
	require(slice.packets.empty() == slice.blocks.empty());
	size_t bytes = 0;
	for (const EncodedAudioPacket &packet : slice.packets) {
		require(!packet.data.empty() && packet.samples > 0);
		bytes += packet.data.size();
	}
	require(bytes == slice.byteSize);
	for (const std::shared_ptr<const AudioBlock> &block : slice.blocks) {
		require(sameConfig(block->run(), *slice.run()));
	}
	require(slice.empty() || !slice.packets.back().preroll);
}

} // namespace tapeloop::fuzz
