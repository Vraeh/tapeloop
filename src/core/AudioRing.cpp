// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioRing.hpp"

#include <algorithm>
#include <iterator>
#include <mutex>
#include <span>
#include <utility>

namespace tapeloop {
namespace {

// How many of these packets, the last ones held of their run, stay when another run starts at
// `start`. Nothing is heard before its run starts, whatever the time of its packet, and
// pre-roll is only worth keeping for a packet after it.
size_t countStaying(std::span<const AudioPacketRecord> packets, const AudioRun &run, Nanoseconds start) noexcept
{
	if (run.start >= start) {
		return 0;
	}
	size_t count = packets.size();
	while (count > 0 && (packets[count - 1].preroll || packets[count - 1].time >= start)) {
		--count;
	}
	return count;
}

// Whether a block, or the one being filled, has audio in [from, to). Its end can be 1 ns
// early, so one that ends at `from` can still reach into it.
template<typename Packets> bool meets(const Packets &packets, Nanoseconds from, Nanoseconds to) noexcept
{
	return packets.startTime() < to && packets.endTime() >= from;
}

} // namespace

void AudioRing::startRun(std::shared_ptr<const AudioRun> run)
{
	const Nanoseconds start = run ? run->start : Nanoseconds::max();

	// Freed after unlocking, so a capture does not wait for it.
	std::vector<std::shared_ptr<const AudioBlock>> released;
	std::vector<uint8_t> releasedBytes;
	std::shared_ptr<const AudioRun> releasedRun;
	std::lock_guard lock(mutex_);

	// The blocks that stay as they are, and the copy of what stays of the one after them.
	size_t whole = blocks_.size();
	std::shared_ptr<const AudioBlock> trimmed;
	const size_t staying = builder_.empty() ? 0 : countStaying(builder_.packets(), *builder_.run(), start);
	if (staying > 0) {
		trimmed = builder_.snapshot(staying);
	}
	while (!trimmed && whole > 0) {
		const AudioBlock &block = *blocks_[whole - 1];
		const size_t count = countStaying(block.packets(), block.run(), start);
		if (count == block.packets().size()) {
			break;
		}
		if (count > 0) {
			trimmed = AudioBlockBuilder::trim(block, count);
		}
		--whole;
	}

	const size_t dropped = blocks_.size() - whole;
	released.reserve(dropped);
	if (trimmed) {
		blocks_.push_back(std::move(trimmed));
	}

	// Nothing from here on can fail.
	const auto first = blocks_.begin() + static_cast<std::ptrdiff_t>(whole);
	const auto last = first + static_cast<std::ptrdiff_t>(dropped);
	released.insert(released.end(), std::make_move_iterator(first), std::make_move_iterator(last));
	blocks_.erase(first, last);

	builder_.clear();
	releasedBytes = builder_.takeExcess();
	open_ = run && run->format.valid();
	lastTime_.reset();
	if (run) {
		++runs_;
	}
	releasedRun = builder_.setRun(std::move(run));
}

void AudioRing::push(const EncodedAudioPacket &packet)
{
	// Freed after unlocking, so a capture does not wait for it.
	std::vector<uint8_t> releasedBytes;
	std::lock_guard lock(mutex_);

	if (!open_ || packet.data.empty() || packet.samples == 0 || packet.samples > kMaxAudioPacketSamples ||
	    (lastTime_ && packet.time <= *lastTime_)) {
		open_ = false;
		++refusedPackets_;
		return;
	}

	// Until the packet is stored, the ring counts as waiting for a run, so a failed
	// allocation never leaves a run with a packet missing.
	open_ = false;
	if (builder_.full()) {
		sealLocked();
		releasedBytes = builder_.takeExcess();
	}
	builder_.append(packet);
	lastTime_ = packet.time;
	open_ = true;
}

std::vector<std::shared_ptr<const AudioBlock>> AudioRing::clip(Nanoseconds from, Nanoseconds to) const
{
	std::vector<std::shared_ptr<const AudioBlock>> blocks;
	if (from >= to) {
		return blocks;
	}

	// Where two runs meet, neither the starts nor the ends of the blocks have to be in order,
	// so there is nothing to search by.
	const auto wanted = [from, to](const auto &block) {
		return meets(*block, from, to);
	};
	std::lock_guard lock(mutex_);
	blocks.reserve(static_cast<size_t>(std::count_if(blocks_.begin(), blocks_.end(), wanted)) + 1);
	std::copy_if(blocks_.begin(), blocks_.end(), std::back_inserter(blocks), wanted);
	if (!builder_.empty() && meets(builder_, from, to)) {
		blocks.push_back(builder_.snapshot());
	}
	return blocks;
}

AudioRingStats AudioRing::stats() const
{
	std::lock_guard lock(mutex_);

	AudioRingStats stats;
	// The blocks of a run are adjacent, because a run that starts again drops all it had, so
	// counting at each change of run counts each configuration once.
	const AudioRun *previous = nullptr;
	const auto add = [&](size_t bytes, size_t packets, const AudioRun &run) {
		stats.bytes += bytes;
		++stats.blockCount;
		stats.packetCount += packets;
		if (&run != previous) {
			stats.configBytes += run.config.size();
		}
		previous = &run;
	};
	for (const auto &block : blocks_) {
		add(block->byteSize(), block->packets().size(), block->run());
	}
	if (!blocks_.empty()) {
		stats.oldestTime = blocks_.front()->startTime();
		stats.newestTime = blocks_.back()->lastTime();
	}
	if (!builder_.empty()) {
		add(builder_.byteSize(), builder_.packets().size(), *builder_.run());
		stats.oldestTime = blocks_.empty() ? builder_.startTime() : stats.oldestTime;
		stats.newestTime = builder_.lastTime();
	}
	stats.refusedPackets = refusedPackets_;
	stats.runs = runs_;
	return stats;
}

void AudioRing::clear()
{
	// Released after unlocking, so freeing the memory does not hold up the audio thread.
	std::deque<std::shared_ptr<const AudioBlock>> released;
	std::vector<uint8_t> releasedBytes;
	std::lock_guard lock(mutex_);
	released.swap(blocks_);
	releasedBytes = builder_.release();
	refusedPackets_ = 0;
	runs_ = 0;
}

void AudioRing::sealLocked()
{
	// Stored before the builder lets go of the packets, so a failed allocation loses nothing.
	blocks_.push_back(builder_.snapshot());
	builder_.clear();
}

} // namespace tapeloop
