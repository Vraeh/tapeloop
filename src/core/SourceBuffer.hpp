// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/Clip.hpp"
#include "core/Gop.hpp"
#include "core/MediaTime.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace tapeloop {

// The longest time a GOP being built may span, well past the longest an encoder is asked
// for: one that gets there has no keyframe coming.
inline constexpr Nanoseconds kMaxOpenGop = 2 * kLongestGop;

struct SourceBufferConfig {
	// How much history to keep, back from the newest keyframe. A GOP goes once it ends
	// before that, so eviction by age never leaves less than this and never keeps a GOP
	// that only older history needs; the byte budget and discontinuities can leave less.
	Nanoseconds window{0};
	// Upper bound for the packet data of the sealed GOPs; the newest one is kept even if
	// it alone is larger. Codec configurations do not count, and neither does the GOP being
	// built, which kMaxOpenGop bounds.
	size_t maxBytes = 0;
	// Used for the end time of the last frame of each GOP. Must be positive.
	Nanoseconds frameDuration{0};
};

struct SourceBufferStats {
	// Packet bytes and GOPs held, counting the GOP still being encoded.
	size_t bytes = 0;
	size_t gopCount = 0;
	// Bytes of the codec configurations those GOPs point at, each counted once.
	size_t configBytes = 0;
	// Times of the oldest and newest frame held. Zero when the buffer is empty.
	Nanoseconds oldestTime{0};
	Nanoseconds newestTime{0};
	uint64_t droppedBeforeKeyframe = 0;
	uint64_t discontinuities = 0;
	// GOPs dropped unfinished at kMaxOpenGop, each of them a discontinuity too.
	uint64_t droppedOpenGops = 0;
};

// The ring buffer of one replay source. The encoder thread pushes packets while any
// other thread cuts clips; a clip shares the GOPs it covers, so eviction and clear()
// never invalidate it. A packet that fails validPacketTiming breaks the run it comes in,
// as any discontinuity does, and is dropped, a keyframe included: the next packet kept is
// a keyframe that passes.
class SourceBuffer {
public:
	explicit SourceBuffer(SourceBufferConfig config);

	~SourceBuffer() = default;
	SourceBuffer(const SourceBuffer &) = delete;
	SourceBuffer &operator=(const SourceBuffer &) = delete;
	SourceBuffer(SourceBuffer &&) = delete;
	SourceBuffer &operator=(SourceBuffer &&) = delete;

	// A packet that would make the GOP being built span more than kMaxOpenGop drops that
	// GOP, and the next packet kept is a keyframe.
	void push(const EncodedPacket &packet);

	// Starts a new run of the encoder's codec, with a copy of the codec configuration it
	// reports, empty when it reports none. Call it between runs: after the last packet
	// of the previous encoder and before the first of the next one. The GOP being built
	// is sealed with the previous codec and configuration, the next packet kept is a
	// keyframe, and a run cut short this way counts as a discontinuity.
	void setCodecConfig(VideoCodec codec, std::span<const uint8_t> codecConfig);

	// The last duration up to the newest frame.
	Clip clip(Nanoseconds duration) const;
	// The frames held with times in [from, to].
	Clip clip(Nanoseconds from, Nanoseconds to) const;

	SourceBufferStats stats() const;
	// When the oldest GOP held starts, counting the one being built. Empty when the buffer
	// holds nothing.
	std::optional<Nanoseconds> oldestStart() const;
	// Whether the GOP is one the buffer holds: one it sealed and has not let go of. A copy
	// of the GOP being built is not.
	bool holds(const Gop &gop) const;

	// Drops every packet and the counters, keeps the codec configuration, and waits for a
	// keyframe again.
	void clear();
	// Lets go of what ends before the window back from now, for a buffer that gets no
	// keyframes: eviction runs only at them, and a capture can take none of it. When that
	// is everything, the next packet kept is a keyframe.
	void expire(Nanoseconds now);

	// Replaces the configured byte budget; eviction applies it at the next keyframe.
	void setByteBudget(size_t maxBytes);
	size_t byteBudget() const;
	Nanoseconds window() const noexcept { return config_.window; }

private:
	std::vector<std::shared_ptr<const Gop>> collectLocked(Nanoseconds from, Nanoseconds to) const;
	void sealLocked();
	// Measures the window back from newest, the time of the keyframe that starts the next
	// GOP.
	void evictLocked(Nanoseconds newest);
	void dropEndingByLocked(Nanoseconds start);
	void dropFromLocked(Nanoseconds time);
	std::optional<Nanoseconds> oldestStartLocked() const noexcept;
	Nanoseconds newestTimeLocked() const noexcept;

	const SourceBufferConfig config_;
	size_t maxBytes_;

	mutable std::mutex mutex_;
	GopBuilder builder_;
	std::deque<std::shared_ptr<const Gop>> gops_;
	size_t sealedBytes_ = 0;
	// False until a keyframe starts a run of packets, and again after a discontinuity or a
	// new codec configuration.
	bool synced_ = false;
	Nanoseconds lastTime_{0};
	int64_t lastDts_ = 0;
	uint64_t droppedBeforeKeyframe_ = 0;
	uint64_t discontinuities_ = 0;
	uint64_t droppedOpenGops_ = 0;
};

} // namespace tapeloop
