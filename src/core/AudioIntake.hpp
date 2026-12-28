// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioClock.hpp"
#include "core/CapturedAudio.hpp"
#include "core/MediaTime.hpp"
#include "core/RawAudioRing.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>

namespace tapeloop {

struct AudioIntakeStats {
	uint64_t packets = 0;
	// Only of packets with a time and their samples.
	uint64_t frames = 0;
	uint64_t runs = 0;
	// The first packet of every run is one.
	uint64_t discontinuities = 0;
	RawAudioLosses losses;
	// On the OBS clock, as lastTime. Empty before the first packet.
	std::optional<Nanoseconds> lastArrival;
	// When the program plays the last packet that had a time.
	std::optional<Nanoseconds> lastTime;
};

inline constexpr Nanoseconds kNoAudioAfter = std::chrono::seconds{5};

// The last packet can be of the source awaited before this one.
constexpr bool noAudioReceived(Nanoseconds now, Nanoseconds since, std::optional<Nanoseconds> lastArrival) noexcept
{
	return saturatingSub(now, std::max(since, lastArrival.value_or(since))) >= kNoAudioAfter;
}

// Called on the thread that drains the AudioIntake.
class TimedAudioSink {
public:
	TimedAudioSink() = default;
	virtual ~TimedAudioSink() = default;

	TimedAudioSink(const TimedAudioSink &) = delete;
	TimedAudioSink &operator=(const TimedAudioSink &) = delete;
	TimedAudioSink(TimedAudioSink &&) = delete;
	TimedAudioSink &operator=(TimedAudioSink &&) = delete;

	// Packets that have lost their samples come too. The samples of the others can be copied
	// from the ring, but only during the call.
	virtual void take(const TimedAudio &audio, const RawAudioPacket &packet) noexcept = 0;
};

// Takes captured audio out of its ring and gives it its times. Each ring needs a clock of
// its own, which tells sources and lost packets apart by the numbers that ring gives.
class AudioIntake {
public:
	// Throws as RawAudioRing does. Nothing else here allocates.
	explicit AudioIntake(AudioFormat format) : ring_(format) {}

	~AudioIntake() = default;
	AudioIntake(const AudioIntake &) = delete;
	AudioIntake &operator=(const AudioIntake &) = delete;
	AudioIntake(AudioIntake &&) = delete;
	AudioIntake &operator=(AudioIntake &&) = delete;

	// For the writer.
	RawAudioRing &ring() noexcept { return ring_; }

	// Takes all that was in the ring before the call, and no more than it can hold, so that it
	// returns even if packets come faster than it takes them. From one thread at a time.
	void drain(TimedAudioSink *sink = nullptr) noexcept;

	// From any thread. While another one drains, the numbers are not all from the same moment.
	AudioIntakeStats stats() const noexcept;

private:
	void take(const RawAudioPacket &packet, TimedAudioSink *sink) noexcept;

	RawAudioRing ring_;
	AudioClock clock_;
	// Audio was lost after the last samples there were, which the clock does not know.
	bool gap_ = false;

	// Written by the thread that drains. Nothing else is read on the strength of them, so
	// they need no order.
	std::atomic<uint64_t> packets_{0};
	std::atomic<uint64_t> frames_{0};
	std::atomic<uint64_t> runs_{0};
	std::atomic<uint64_t> discontinuities_{0};
	// Negative before the first packet.
	std::atomic<int64_t> lastArrival_{-1};
	// Before the first, since a time can be negative.
	static constexpr int64_t kNoTime = std::numeric_limits<int64_t>::min();
	std::atomic<int64_t> lastTime_{kNoTime};
	static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<int64_t>::is_always_lock_free);
};

} // namespace tapeloop
