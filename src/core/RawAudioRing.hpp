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

// A captured packet as the ring gives it back.
struct RawAudioPacket {
	// Its format and source number are the ring's.
	CapturedAudio captured;
	// It had frames and the ring has none of them: they did not fit, or a plane was missing.
	// The clock needs the packet all the same.
	bool samplesLost = false;
};

struct RawAudioLosses {
	// Packets that kept only what RawAudioPacket holds.
	uint64_t samples = 0;
	// Packets of which nothing is left.
	uint64_t packets = 0;

	uint64_t total() const noexcept { return samples + packets; }
};

// Takes the audio of the capture callback to the thread that times it: the callback runs
// on the source's own thread, inside three of its mutexes, so it can only copy and leave.
// One thread writes and another reads, and neither ever waits for the other. What does not
// fit is lost, never what is already in. Only the constructor allocates.
//
// It goes on over a change of source, while the reader keeps reading: take the callback off
// the old source, call startSource() and put it on the new one. libobs runs the callback
// inside the mutex that adding and removing it take, so the writing passes from thread to
// thread in order and no packet is written meanwhile. What the old source left is still
// read, with its own number.
class RawAudioRing {
public:
	// Enough for 12 s of packets of 3 ms, so that they outlast the samples by far: a packet
	// without its samples can still be timed.
	static constexpr size_t kPacketCapacity = 4096;
	static constexpr uint32_t kSeconds = 2;
	// Two seconds at 384 kHz, far over any rate OBS offers. A higher one gets less time.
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
	// Gives the packets from here on a source number that none had before.
	void startSource() noexcept { ++source_; }
	// Copies the packet and its samples, one plane of floats per channel, as libobs hands
	// them over. The packet's own format and source number are not looked at: the ring sets
	// them, and after a packet of which nothing is left it goes on with another number, so
	// that the clock knows it missed one.
	void push(const CapturedAudio &packet, std::span<const uint8_t *const> planes) noexcept;

	// For the reader.
	//
	// The oldest packet, null if there is none. It stays as it is until pop().
	const RawAudioPacket *front() const noexcept;
	// Copies samples of the oldest packet from one of its frames on, as many as it has and
	// `to` takes, and returns how many those were.
	size_t copySamples(uint32_t channel, uint32_t firstFrame, std::span<float> to) const noexcept;
	// Lets go of the oldest packet and its samples, if there is one.
	void pop() noexcept;

	// For any thread. Counts at least every loss before the packets the reader has seen.
	RawAudioLosses losses() const noexcept;

private:
	struct Slot {
		RawAudioPacket packet;
		// Where its samples end, in frames since the ring was made. They start as many
		// frames before as the packet has, if they are there.
		uint64_t end = 0;
	};

	bool fits(const CapturedAudio &packet, uint64_t read) const noexcept;
	const Slot *oldest() const noexcept;

	const AudioFormat format_;
	const size_t frameCapacity_;
	std::vector<Slot> slots_;
	// One channel after the other, each with room for frameCapacity_.
	std::vector<float> samples_;

	// The writer's own: where the samples it wrote end, and the number of the source.
	uint64_t end_ = 0;
	uint64_t source_ = 0;

	// The packets written and those let go of since the ring was made, each changed by one
	// side only. A slot and its samples are the reader's from the change of written_ that
	// counts them to the change of read_ that does, and the writer's otherwise.
	std::atomic<uint64_t> written_{0};
	std::atomic<uint64_t> read_{0};

	std::atomic<uint64_t> lostSamples_{0};
	std::atomic<uint64_t> lostPackets_{0};
	static_assert(std::atomic<uint64_t>::is_always_lock_free);
};

} // namespace tapeloop
