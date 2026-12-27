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
	// All that came out of the ring, also those without frames and those without samples.
	uint64_t packets = 0;
	// Only those with a time and their samples.
	uint64_t frames = 0;
	uint64_t runs = 0;
	// Packets whose samples do not go on from the ones before. The first of every run is one.
	uint64_t discontinuities = 0;
	RawAudioLosses losses;
	// When the last packet got to the callback, on the OBS clock. Empty before the first.
	std::optional<Nanoseconds> lastArrival;
	// When the program plays the last packet that had a time, on the same clock. Empty before
	// the first.
	std::optional<Nanoseconds> lastTime;
};

// How long nothing has to come from a source before it is said.
inline constexpr Nanoseconds kNoAudioAfter = std::chrono::seconds{5};

// Whether nothing has come for that long from a source awaited since then. The last packet
// can be of the source before it.
constexpr bool noAudioReceived(Nanoseconds now, Nanoseconds since, std::optional<Nanoseconds> lastArrival) noexcept
{
	return saturatingSub(now, std::max(since, lastArrival.value_or(since))) >= kNoAudioAfter;
}

// Takes captured audio out of its ring and gives it its times. Each ring needs a clock of
// its own, which tells sources and lost packets apart by the numbers that ring gives, so the
// two are kept together here.
class AudioIntake {
public:
	// Throws as RawAudioRing does. Nothing else here allocates.
	explicit AudioIntake(AudioFormat format) : ring_(format) {}

	~AudioIntake() = default;
	AudioIntake(const AudioIntake &) = delete;
	AudioIntake &operator=(const AudioIntake &) = delete;
	AudioIntake(AudioIntake &&) = delete;
	AudioIntake &operator=(AudioIntake &&) = delete;

	// For the writer of the ring.
	RawAudioRing &ring() noexcept { return ring_; }

	// Empties the ring and times what was in it. Returns even if packets come faster than it
	// takes them: it takes no more than the ring can hold, so all that was in it before the
	// call. From one thread at a time.
	void drain() noexcept;

	// From any thread. Each number is right by itself, but while another thread drains they
	// are not all from the same moment: a packet can be in some of them and not yet in
	// others.
	AudioIntakeStats stats() const noexcept;

private:
	void take(const RawAudioPacket &packet) noexcept;

	RawAudioRing ring_;
	AudioClock clock_;
	// Audio went missing after the last samples that were there, which the clock does not
	// know.
	bool gap_ = false;

	// Written by the thread that drains. Nothing else is read on the strength of them, so
	// they need no order.
	std::atomic<uint64_t> packets_{0};
	std::atomic<uint64_t> frames_{0};
	std::atomic<uint64_t> runs_{0};
	std::atomic<uint64_t> discontinuities_{0};
	// Negative before the first packet.
	std::atomic<int64_t> lastArrival_{-1};
	// kNoTime before the first with one: a time can be negative.
	static constexpr int64_t kNoTime = std::numeric_limits<int64_t>::min();
	std::atomic<int64_t> lastTime_{kNoTime};
	static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<int64_t>::is_always_lock_free);
};

} // namespace tapeloop
