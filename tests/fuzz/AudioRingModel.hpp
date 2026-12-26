// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "FuzzInput.hpp"
#include "core/AudioBlock.hpp"
#include "core/AudioRing.hpp"
#include "core/AudioRun.hpp"
#include "core/AudioSlice.hpp"
#include "core/CapturedAudio.hpp"
#include "core/MediaTime.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>

namespace tapeloop::fuzz {

__extension__ typedef __int128 Int128;

// What a slice has to be, by value, so that it can still be checked once the ring has let go
// of everything. The data is the harness's own.
struct ExpectedAudio {
	struct Block {
		const AudioRun *run;
		uint64_t firstIndex;
		size_t packetCount;

		bool operator==(const Block &) const = default;
	};

	std::vector<EncodedAudioPacket> packets;
	std::vector<Block> blocks;
	Nanoseconds endTime{0};
};

inline bool samePacket(const EncodedAudioPacket &a, const EncodedAudioPacket &b)
{
	return a.time == b.time && a.samples == b.samples && a.preroll == b.preroll &&
	       std::equal(a.data.begin(), a.data.end(), b.data.begin(), b.data.end());
}

inline bool sameConfig(const AudioRun &a, const AudioRun &b)
{
	return a.codec == b.codec && a.format == b.format && a.config == b.config;
}

inline void checkSlice(const AudioSlice &slice, const ExpectedAudio &expected)
{
	require(slice.packets.size() == expected.packets.size());
	size_t bytes = 0;
	for (size_t i = 0; i < slice.packets.size(); ++i) {
		require(samePacket(slice.packets[i], expected.packets[i]));
		bytes += slice.packets[i].data.size();
	}
	require(slice.byteSize == bytes && slice.endTime == expected.endTime);

	require(slice.blocks.size() == expected.blocks.size());
	for (size_t i = 0; i < slice.blocks.size(); ++i) {
		const AudioBlock &block = *slice.blocks[i];
		require(ExpectedAudio::Block{&block.run(), block.firstIndex(), block.packets().size()} ==
			expected.blocks[i]);
		require(sameConfig(block.run(), *slice.run()));
	}
	require((slice.run() == nullptr) == slice.empty());
}

// What an AudioRing holds and what is heard of it, worked out from what the headers promise
// and not from how the ring keeps it. It remembers every packet the ring ever took, evicted
// or not, so it can tell whether a GOP lost any of its audio.
class AudioRingModel {
public:
	void startRun(std::shared_ptr<const AudioRun> run)
	{
		// With none after it, only the pre-roll at the end of a run has nothing to prepare for.
		const Nanoseconds start = run ? run->start : Nanoseconds::max();
		while (!packets_.empty() && packets_.back().start >= start) {
			packets_.pop_back();
		}
		while (!packets_.empty() && packets_.back().given.preroll) {
			packets_.pop_back();
		}
		held_ = std::min(held_, packets_.size());
		filling_ = 0;
		lastTime_.reset();
		open_ = run && readable(run->format);
		if (run) {
			++started_;
			runs_.push_back({std::move(run)});
		}
	}

	// True when the ring must keep the packet.
	bool push(const EncodedAudioPacket &packet)
	{
		if (!open_ || packet.data.empty() || packet.samples == 0 || packet.samples > kMaxAudioPacketSamples ||
		    (lastTime_ && packet.time <= *lastTime_)) {
			open_ = false;
			++refused_;
			return false;
		}
		if (filling_ == 0 || filling_ == kAudioBlockPackets) {
			++block_;
			filling_ = 0;
		}
		++filling_;
		lastTime_ = packet.time;

		Run &run = runs_.back();
		const Nanoseconds end = later(packet.time, packet.samples, run.object->format.sampleRate);
		if (!packets_.empty() && packets_.back().run == runs_.size() - 1) {
			// The end of a packet can be 1 ns before the time of the next one.
			const Int128 gap = Int128{packet.time.count()} - packets_.back().end.count();
			run.steady = run.steady && (gap == 0 || gap == 1);
		}
		packets_.push_back({packet, std::max(packet.time, run.object->start), end, runs_.size() - 1,
				    run.packetCount++, block_});
		return true;
	}

	void clear()
	{
		packets_.clear();
		held_ = 0;
		filling_ = 0;
		refused_ = 0;
		started_ = 0;
		evictedTo_ = Nanoseconds::min();
	}

	void evict(std::optional<Nanoseconds> oldestStart, Nanoseconds now)
	{
		constexpr Int128 kFirst = std::numeric_limits<int64_t>::min();
		const Int128 recent = std::max(Int128{now.count()} - Int128{Nanoseconds(kRecentAudio).count()}, kFirst);
		Nanoseconds from{static_cast<int64_t>(recent)};
		if (oldestStart) {
			from = std::min(from, *oldestStart);
		}
		evictedTo_ = std::max(evictedTo_, from);

		while (held_ < packets_.size()) {
			const size_t end = blockEnd(held_);
			if (staysFrom(held_, end, from)) {
				break;
			}
			held_ = end;
		}
		if (held_ == packets_.size()) {
			filling_ = 0;
		}
	}

	void checkStats(const AudioRingStats &stats) const
	{
		size_t bytes = 0;
		size_t blockCount = 0;
		size_t configBytes = 0;
		std::set<const AudioRun *> seen;
		for (size_t i = held_; i < packets_.size(); ++i) {
			bytes += packets_[i].given.data.size();
			blockCount += i == held_ || packets_[i].block != packets_[i - 1].block ? 1 : 0;
			const AudioRun &run = runOf(packets_[i]);
			configBytes += seen.insert(&run).second ? run.config.size() : 0;
		}
		require(stats.packetCount == packets_.size() - held_);
		require(stats.blockCount == blockCount);
		require(stats.bytes == bytes);
		require(stats.configBytes == configBytes);
		require(stats.refusedPackets == refused_ && stats.runs == started_);
		const bool empty = held_ == packets_.size();
		require(stats.oldestTime == (empty ? Nanoseconds{0} : packets_[held_].given.time));
		require(stats.newestTime == (empty ? Nanoseconds{0} : packets_.back().given.time));
	}

	// What a clip of the ring gives for [from, to): blocks held, in order, every one that a
	// slice of any part of it needs, and none that is only near it.
	void checkBlocks(std::span<const std::shared_ptr<const AudioBlock>> blocks, Nanoseconds from,
			 Nanoseconds to) const
	{
		const std::set<size_t> needed = neededBlocks(from, to);
		size_t given = 0;
		for (size_t first = held_; first < packets_.size();) {
			const size_t end = blockEnd(first);
			if (given < blocks.size() && isBlock(*blocks[given], first)) {
				checkBlock(*blocks[given], first, end);
				require(canBeNeeded(first, end, from, to));
				++given;
			} else {
				require(!needed.contains(packets_[first].block));
			}
			first = end;
		}
		require(given == blocks.size());
	}

	// The slice of [from, to) out of all the ring holds.
	ExpectedAudio slice(Nanoseconds from, Nanoseconds to) const { return sliceSince(held_, from, to); }

	// Whether nothing that is heard in a span has gone, evicted or not. It holds for the spans
	// that start no earlier than what every eviction was told to leave, and only for runs
	// without gaps or overlaps inside: after a gap, the packet before the first one heard can
	// have gone.
	void checkWhole(const ExpectedAudio &held, Nanoseconds from, Nanoseconds to) const
	{
		if (held_ == 0 || from < evictedTo_) {
			return;
		}
		for (size_t i = 0; i < packets_.size(); ++i) {
			if (!runs_[packets_[i].run].steady && heard(0, i, from, to)) {
				return;
			}
		}
		const ExpectedAudio all = sliceSince(0, from, to);
		require(all.endTime == held.endTime && all.blocks == held.blocks);
		require(std::equal(all.packets.begin(), all.packets.end(), held.packets.begin(), held.packets.end(),
				   samePacket));
	}

	// A time where what is heard changes: the start or the end of a packet held or the start
	// of its run, or a nanosecond to either side.
	Nanoseconds edge(size_t pick, uint8_t which) const
	{
		if (held_ == packets_.size()) {
			return Nanoseconds{0};
		}
		const Packet &packet = packets_[held_ + pick % (packets_.size() - held_)];
		const std::array<Nanoseconds, 3> times{packet.given.time, packet.end, runOf(packet).start};
		return saturatingAdd(times[which % 3], Nanoseconds{which / 3 % 3 - 1});
	}

	// Where the audio has got to, zero before the first packet.
	Nanoseconds newestEnd() const { return packets_.empty() ? Nanoseconds{0} : packets_.back().end; }

private:
	struct Run {
		std::shared_ptr<const AudioRun> object;
		uint64_t packetCount = 0;
		// Whether each packet follows the one before it.
		bool steady = true;
	};

	struct Packet {
		EncodedAudioPacket given;
		// When it starts to be heard, and when it ends.
		Nanoseconds start;
		Nanoseconds end;
		// Counted from the first one started, so an object started twice is two.
		size_t run;
		uint64_t index;
		size_t block;
	};

	static bool readable(const AudioFormat &format)
	{
		constexpr std::array<uint32_t, 7> kLayouts{1, 2, 3, 4, 5, 6, 8};
		return format.sampleRate > 0 && format.sampleRate <= uint32_t{std::numeric_limits<int32_t>::max()} &&
		       std::find(kLayouts.begin(), kLayouts.end(), format.layout) != kLayouts.end() &&
		       format.channels == format.layout;
	}

	static Nanoseconds later(Nanoseconds time, uint32_t samples, uint32_t sampleRate)
	{
		constexpr Int128 kLast = std::numeric_limits<int64_t>::max();
		const Int128 end = Int128{time.count()} + Int128{samples} * 1'000'000'000 / sampleRate;
		return Nanoseconds{static_cast<int64_t>(std::min(end, kLast))};
	}

	const AudioRun &runOf(const Packet &packet) const { return *runs_[packet.run].object; }

	size_t blockEnd(size_t first) const
	{
		size_t end = first + 1;
		while (end < packets_.size() && packets_[end].block == packets_[first].block) {
			++end;
		}
		return end;
	}

	bool follows(size_t i, size_t since) const { return i > since && packets_[i - 1].run == packets_[i].run; }

	// Heard in [from, to), as far as the packets from `since` on tell.
	bool heard(size_t since, size_t i, Nanoseconds from, Nanoseconds to) const
	{
		const Packet &packet = packets_[i];
		return !packet.given.preroll && (packet.index == 0 || follows(i, since)) &&
		       std::max(packet.start, from) < std::min(packet.end, to);
	}

	// The first packet to decode for one that is heard: the one before it, or all the priming
	// right before it if its run starts in the span.
	size_t leadOf(size_t since, size_t i, Nanoseconds from) const
	{
		if (!follows(i, since)) {
			return i;
		}
		size_t lead = i - 1;
		if (runOf(packets_[i]).start >= from && packets_[lead].given.preroll) {
			while (follows(lead, since) && packets_[lead - 1].given.preroll) {
				--lead;
			}
		}
		return lead;
	}

	ExpectedAudio sliceSince(size_t since, Nanoseconds from, Nanoseconds to) const
	{
		std::vector<size_t> played;
		for (size_t i = since; i < packets_.size(); ++i) {
			if (!heard(since, i, from, to)) {
				continue;
			}
			if (!played.empty() && !sameConfig(runOf(packets_[played.back()]), runOf(packets_[i]))) {
				played.clear();
			}
			played.push_back(i);
		}

		ExpectedAudio expected;
		size_t next = since;
		for (const size_t i : played) {
			for (size_t j = std::max(next, leadOf(since, i, from)); j <= i; ++j) {
				add(expected, j, j != i);
			}
			next = i + 1;
			expected.endTime = i == played.front() ? packets_[i].end
							       : std::max(expected.endTime, packets_[i].end);
		}
		return expected;
	}

	void add(ExpectedAudio &expected, size_t i, bool preroll) const
	{
		const Packet &packet = packets_[i];
		size_t first = i;
		while (first > 0 && packets_[first - 1].block == packet.block) {
			--first;
		}
		const ExpectedAudio::Block block{&runOf(packet), packets_[first].index, blockEnd(first) - first};
		if (expected.blocks.empty() || expected.blocks.back() != block) {
			expected.blocks.push_back(block);
		}
		expected.packets.push_back(packet.given);
		expected.packets.back().preroll = preroll;
	}

	// Those a slice of [from, to), or of any part of it, has a packet of.
	std::set<size_t> neededBlocks(Nanoseconds from, Nanoseconds to) const
	{
		std::set<size_t> needed;
		for (size_t i = held_; i < packets_.size(); ++i) {
			if (heard(held_, i, from, to)) {
				for (size_t j = leadOf(held_, i, from); j <= i; ++j) {
					needed.insert(packets_[j].block);
				}
			}
		}
		return needed;
	}

	// Whether a block can come with those: an end can be 1 ns early, so one right at `from`
	// counts, and so does the priming of a run whose first packets are not there yet. A block
	// can come for a span that is all in a gap between its packets, where nothing is heard.
	bool canBeNeeded(size_t first, size_t end, Nanoseconds from, Nanoseconds to) const
	{
		const AudioRun &run = runOf(packets_[first]);
		bool ends = false;
		bool starts = false;
		for (size_t i = first; i < packets_.size() && i <= end && packets_[i].run == packets_[first].run; ++i) {
			const bool priming = packets_[i].given.preroll || packets_[i].given.time < run.start;
			if (i < end && priming && run.start >= from && run.start < to) {
				return true;
			}
			ends = ends || packets_[i].end >= from;
			starts = starts || packets_[i].start < to;
		}
		return from < to && ends && starts;
	}

	// Whether a block outlives an eviction that leaves what is heard at `from` or later.
	bool staysFrom(size_t first, size_t end, Nanoseconds from) const
	{
		const AudioRun &run = runOf(packets_[first]);
		if (packets_[first].start == Nanoseconds::max()) {
			// No time is left to hear it in.
			return false;
		}
		if (run.start >= from) {
			return true;
		}
		for (size_t i = first; i < packets_.size() && i <= end && packets_[i].run == packets_[first].run; ++i) {
			if (packets_[i].end >= from) {
				return true;
			}
		}
		// The next packet of a run that goes on can need the last one. It can start 1 ns after
		// that one ends, and last as long as any.
		return end == packets_.size() && filling_ > 0 && open_ &&
		       later(saturatingAdd(packets_.back().end, Nanoseconds{1}), kMaxAudioPacketSamples,
			     run.format.sampleRate) >= from;
	}

	bool isBlock(const AudioBlock &block, size_t first) const
	{
		return &block.run() == &runOf(packets_[first]) && block.firstIndex() == packets_[first].index;
	}

	void checkBlock(const AudioBlock &block, size_t first, size_t end) const
	{
		require(block.packets().size() == end - first);
		size_t offset = 0;
		for (size_t i = 0; i < block.packets().size(); ++i) {
			const AudioPacketRecord &record = block.packets()[i];
			const EncodedAudioPacket &given = packets_[first + i].given;
			require(record.offset == offset && record.size == given.data.size());
			require(samePacket({block.packetData(i), record.time, record.samples, record.preroll}, given));
			offset += record.size;
		}
		require(block.byteSize() == offset);
		require(block.endTime() == packets_[end - 1].end);
	}

	std::vector<Run> runs_;
	// Of every run, in the order they play, less what gave way to a later run. Those before
	// held_ were evicted.
	std::vector<Packet> packets_;
	size_t held_ = 0;
	size_t block_ = 0;
	// In the block being filled.
	size_t filling_ = 0;
	bool open_ = false;
	std::optional<Nanoseconds> lastTime_;
	uint64_t refused_ = 0;
	uint64_t started_ = 0;
	// Nothing that starts earlier is promised to be whole.
	Nanoseconds evictedTo_ = Nanoseconds::min();
};

} // namespace tapeloop::fuzz
