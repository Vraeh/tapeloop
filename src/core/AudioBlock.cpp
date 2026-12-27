// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioBlock.hpp"

#include <algorithm>
#include <cassert>
#include <utility>

namespace tapeloop {
namespace {

// The most a builder reserves for a block, and what it keeps from one to the next however
// small they are. AAC-LC has at most 768 bytes per channel in a packet, so a block of 7.1
// fits with room to spare.
constexpr size_t kMaxReservedBytes = size_t{256} << 10;

} // namespace

Nanoseconds endTimeOf(const AudioPacketRecord &packet, const AudioFormat &format) noexcept
{
	return saturatingAdd(packet.time, framesToTime(packet.samples, format.sampleRate));
}

AudioBlock::AudioBlock(Key, std::vector<uint8_t> bytes, std::vector<AudioPacketRecord> packets,
		       std::shared_ptr<const AudioRun> run, uint64_t firstIndex)
	: bytes_(std::move(bytes)),
	  packets_(std::move(packets)),
	  run_(std::move(run)),
	  firstIndex_(firstIndex)
{
	assert(!packets_.empty() && run_);
}

std::span<const uint8_t> AudioBlock::packetData(size_t index) const noexcept
{
	const AudioPacketRecord &packet = packets_[index];
	return std::span<const uint8_t>(bytes_).subspan(packet.offset, packet.size);
}

void AudioBlockBuilder::append(const EncodedAudioPacket &packet)
{
	assert(run_ && !full());
	assert(packets_.empty() || packet.time > packets_.back().time);

	if (packets_.empty()) {
		// Room for a block half again as large as the last one, so that a slightly larger
		// one does not reallocate halfway through. A buffer with room for a quarter more is
		// kept, since asking for half again each time would replace it at every block a
		// little larger than all before it. Past the cap only appending makes it grow.
		if (bytes_.capacity() < lastByteCount_ + lastByteCount_ / 4) {
			bytes_.reserve(std::min(lastByteCount_ + lastByteCount_ / 2, kMaxReservedBytes));
		}
		packets_.reserve(kAudioBlockPackets);
	}

	const size_t offset = bytes_.size();
	bytes_.insert(bytes_.end(), packet.data.begin(), packet.data.end());
	// There is room for all the records of a block, so this does not fail after the data
	// went in.
	packets_.push_back({packet.time, packet.samples, packet.preroll, offset, packet.data.size()});
}

std::shared_ptr<const AudioBlock> AudioBlockBuilder::snapshot(size_t count) const
{
	return makeBlock(bytes_, std::span(packets_).first(count), run_, firstIndex_);
}

std::shared_ptr<const AudioBlock> AudioBlockBuilder::trim(const AudioBlock &block, size_t count)
{
	return makeBlock(block.bytes_, block.packets().first(count), block.run_, block.firstIndex_);
}

void AudioBlockBuilder::clear() noexcept
{
	if (packets_.empty()) {
		return;
	}
	firstIndex_ += packets_.size();
	lastByteCount_ = bytes_.size();
	bytes_.clear();
	packets_.clear();
}

std::vector<uint8_t> AudioBlockBuilder::release() noexcept
{
	clear();
	return std::exchange(bytes_, {});
}

std::vector<uint8_t> AudioBlockBuilder::takeExcess() noexcept
{
	assert(packets_.empty());
	// Growing leaves up to twice a block, so four times leaves room for blocks of uneven
	// sizes without allocating again at each large one.
	if (bytes_.capacity() <= kMaxReservedBytes || bytes_.capacity() / 4 <= lastByteCount_) {
		return {};
	}
	return release();
}

std::shared_ptr<const AudioRun> AudioBlockBuilder::setRun(std::shared_ptr<const AudioRun> run,
							  uint64_t firstIndex) noexcept
{
	assert(packets_.empty());
	firstIndex_ = firstIndex;
	return std::exchange(run_, std::move(run));
}

std::shared_ptr<const AudioBlock> AudioBlockBuilder::makeBlock(std::span<const uint8_t> bytes,
							       std::span<const AudioPacketRecord> packets,
							       const std::shared_ptr<const AudioRun> &run,
							       uint64_t firstIndex)
{
	assert(!packets.empty());
	const std::span<const uint8_t> data = bytes.first(packets.back().offset + packets.back().size);
	return std::make_shared<const AudioBlock>(AudioBlock::Key{}, std::vector<uint8_t>(data.begin(), data.end()),
						  std::vector<AudioPacketRecord>(packets.begin(), packets.end()), run,
						  firstIndex);
}

} // namespace tapeloop
