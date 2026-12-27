// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/CapturedAudio.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace tapeloop {

struct RawAudioPacket {
	// Its format and source number are the ring's.
	CapturedAudio captured;
	// They did not fit, or a plane was missing. The clock needs the packet all the same.
	bool samplesLost = false;
};

struct RawAudioLosses {
	// In packets: those with samplesLost.
	uint64_t samples = 0;
	// Packets of which nothing is left.
	uint64_t packets = 0;

	uint64_t total() const noexcept { return samples + packets; }
};

// Takes the audio of the capture callback, which can only copy and leave, to the thread that
// times it. One thread writes and another reads, and neither ever waits for the other. What
// does not fit is lost, never what is already in. Only the constructor allocates.
//
// To change the source while the reader goes on, take the callback off the old one, call
// startSource() and put it on the new one. libobs runs the callback inside the mutex that
// adding and removing it take, so the writing passes from thread to thread in order.
class RawAudioRing {
public:
	// 12 s of packets of 3 ms, far more than the samples: a packet without them can still be
	// timed.
	static constexpr size_t kPacketCapacity = 4096;
	static constexpr uint32_t kSeconds = 2;
	// Two seconds at 384 kHz, far over any rate OBS offers.
	static constexpr size_t kMaxFrameCapacity = 768'000;

	// Throws std::invalid_argument for a format that is not valid(), and std::bad_alloc.
	explicit RawAudioRing(AudioFormat format);

	~RawAudioRing() = default;
	RawAudioRing(const RawAudioRing &) = delete;
	RawAudioRing &operator=(const RawAudioRing &) = delete;
	RawAudioRing(RawAudioRing &&) = delete;
	RawAudioRing &operator=(RawAudioRing &&) = delete;

	const AudioFormat &format() const noexcept { return format_; }
	size_t frameCapacity() const noexcept { return frameCapacity_; }

	// For the writer.
	//
	// The packets from here on get a source number that none had before.
	void startSource() noexcept { ++source_; }
	// One plane of floats per channel, as libobs hands them over. The ring sets the packet's
	// format and source number, and after a packet of which nothing is left it goes on with
	// another number, so that the clock knows it missed one.
	void push(const CapturedAudio &packet, std::span<const uint8_t *const> planes) noexcept;

	// For the reader.
	//
	// Null if there is none. It stays as it is until pop().
	const RawAudioPacket *front() const noexcept;
	// Of the oldest packet, from firstFrame on, as many as it has and `to` takes. Returns how
	// many.
	size_t copySamples(uint32_t channel, uint32_t firstFrame, std::span<float> to) const noexcept;
	// Does nothing if there is none.
	void pop() noexcept;

	// For any thread. Counts at least every loss before the packets the reader has seen.
	RawAudioLosses losses() const noexcept;

private:
	struct Slot {
		RawAudioPacket packet;
		// Where its samples end, in frames since the ring was made.
		uint64_t end = 0;
	};

	bool fits(const CapturedAudio &packet, uint64_t read) const noexcept;
	const Slot *oldest() const noexcept;

	const AudioFormat format_;
	const size_t frameCapacity_;
	std::vector<Slot> slots_;
	// One channel after the other, each with room for frameCapacity_.
	std::vector<float> samples_;

	// The writer's own. The end is that of the last samples, as in a Slot.
	uint64_t end_ = 0;
	uint64_t source_ = 0;

	// Packets since the ring was made, each changed by one side only. A slot and its samples
	// are the reader's from the change of written_ that counts them to the change of read_
	// that does, and the writer's otherwise.
	std::atomic<uint64_t> written_{0};
	std::atomic<uint64_t> read_{0};

	std::atomic<uint64_t> lostSamples_{0};
	std::atomic<uint64_t> lostPackets_{0};
	static_assert(std::atomic<uint64_t>::is_always_lock_free);
};

} // namespace tapeloop
