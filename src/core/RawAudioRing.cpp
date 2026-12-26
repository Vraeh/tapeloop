// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/RawAudioRing.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace tapeloop {

namespace {

AudioFormat checked(AudioFormat format)
{
	if (!format.valid()) {
		throw std::invalid_argument("a ring of raw audio needs a valid format");
	}
	return format;
}

size_t framesFor(uint32_t sampleRate) noexcept
{
	const uint64_t frames = uint64_t{sampleRate} * RawAudioRing::kSeconds;
	return static_cast<size_t>(std::min<uint64_t>(frames, RawAudioRing::kMaxFrameCapacity));
}

bool hasPlanes(std::span<const uint8_t *const> planes, uint32_t channels) noexcept
{
	return planes.size() >= channels &&
	       std::ranges::all_of(planes.first(channels), [](const uint8_t *plane) { return plane != nullptr; });
}

} // namespace

RawAudioRing::RawAudioRing(AudioFormat format)
	: format_(checked(format)),
	  frameCapacity_(framesFor(format.sampleRate)),
	  slots_(kPacketCapacity),
	  samples_(frameCapacity_ * format.channels)
{
}

void RawAudioRing::push(const CapturedAudio &packet, std::span<const uint8_t *const> planes) noexcept
{
	const uint64_t written = written_.load(std::memory_order_relaxed);
	// Acquire, against the release in pop(): the reader is done with what it let go of
	// before any of it is written over.
	const uint64_t read = read_.load(std::memory_order_acquire);
	if (written - read == kPacketCapacity) {
		++source_;
		lostPackets_.fetch_add(1, std::memory_order_relaxed);
		return;
	}

	const bool lost = packet.frames != 0 && !(fits(packet, read) && hasPlanes(planes, format_.channels));
	if (lost) {
		lostSamples_.fetch_add(1, std::memory_order_relaxed);
	} else if (packet.frames != 0) {
		const size_t offset = end_ % frameCapacity_;
		const size_t untilWrap = std::min<size_t>(packet.frames, frameCapacity_ - offset);
		for (size_t channel = 0; channel < format_.channels; ++channel) {
			const std::span<float> to =
				std::span(samples_).subspan(channel * frameCapacity_, frameCapacity_);
			const std::span<const uint8_t> from(planes[channel], packet.frames * sizeof(float));
			const std::span<const uint8_t> wrapped = from.subspan(untilWrap * sizeof(float));
			std::memcpy(to.subspan(offset).data(), from.data(), untilWrap * sizeof(float));
			std::memcpy(to.data(), wrapped.data(), wrapped.size());
		}
		end_ += packet.frames;
	}

	Slot &slot = slots_[written % kPacketCapacity];
	slot.packet.captured = packet;
	slot.packet.captured.format = format_;
	slot.packet.captured.source = source_;
	slot.packet.samplesLost = lost;
	slot.end = end_;
	// Release, against the acquire in oldest(): a reader that sees the packet counted sees
	// all that was written for it, the losses before it included.
	written_.store(written + 1, std::memory_order_release);
}

const RawAudioPacket *RawAudioRing::front() const noexcept
{
	const Slot *slot = oldest();
	return slot != nullptr ? &slot->packet : nullptr;
}

size_t RawAudioRing::copySamples(uint32_t channel, uint32_t firstFrame, std::span<float> to) const noexcept
{
	const Slot *slot = oldest();
	if (slot == nullptr || slot->packet.samplesLost || channel >= format_.channels ||
	    firstFrame >= slot->packet.captured.frames) {
		return 0;
	}
	const uint32_t frames = slot->packet.captured.frames;
	const size_t count = std::min<size_t>(to.size(), frames - firstFrame);
	const size_t offset = (slot->end - frames + firstFrame) % frameCapacity_;
	const size_t untilWrap = std::min(count, frameCapacity_ - offset);
	const std::span<const float> from = std::span(samples_).subspan(channel * frameCapacity_, frameCapacity_);
	std::ranges::copy(from.subspan(offset, untilWrap), to.begin());
	std::ranges::copy(from.first(count - untilWrap), to.subspan(untilWrap).begin());
	return count;
}

void RawAudioRing::pop() noexcept
{
	if (oldest() == nullptr) {
		return;
	}
	// Release, against the acquire in push(): the writer writes over the packet only after
	// everything the reader did with it.
	read_.store(read_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
}

RawAudioLosses RawAudioRing::losses() const noexcept
{
	return {.samples = lostSamples_.load(std::memory_order_relaxed),
		.packets = lostPackets_.load(std::memory_order_relaxed)};
}

bool RawAudioRing::fits(const CapturedAudio &packet, uint64_t read) const noexcept
{
	// The samples still in use start where those of the last packet let go of end. Its slot
	// still says where: this packet is the first that can take it over.
	const uint64_t start = read != 0 ? slots_[(read - 1) % kPacketCapacity].end : 0;
	return packet.frames <= frameCapacity_ - (end_ - start);
}

const RawAudioRing::Slot *RawAudioRing::oldest() const noexcept
{
	const uint64_t read = read_.load(std::memory_order_relaxed);
	// Acquire, against the release in push(): the packet counted is there whole.
	if (read == written_.load(std::memory_order_acquire)) {
		return nullptr;
	}
	return &slots_[read % kPacketCapacity];
}

} // namespace tapeloop
