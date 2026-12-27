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
#include <span>
#include <vector>

namespace tapeloop {

// Well past the longest GOP an encoder is asked for: past it no keyframe is coming.
inline constexpr Nanoseconds kMaxOpenGop = 2 * kLongestGop;

struct SourceBufferConfig {
	// Back from the newest keyframe. Eviction by age never leaves less than this; the
	// byte budget and discontinuities can.
	Nanoseconds window{0};
	// The newest sealed GOP is kept even if it alone is larger. The GOP being built
	// does not count: kMaxOpenGop bounds it.
	size_t maxBytes = 0;
	// For the end of each GOP's last frame. Must be positive.
	Nanoseconds frameDuration{0};
};

struct SourceBufferStats {
	// Counting the GOP still being encoded.
	size_t bytes = 0;
	size_t gopCount = 0;
	// Of the codec configurations those GOPs point at, each counted once.
	size_t configBytes = 0;
	Nanoseconds oldestTime{0};
	Nanoseconds newestTime{0};
	uint64_t droppedBeforeKeyframe = 0;
	uint64_t discontinuities = 0;
	// Dropped unfinished at kMaxOpenGop; each is a discontinuity too.
	uint64_t droppedOpenGops = 0;
};

// The encoder thread pushes packets while any other thread cuts clips; a clip shares the
// GOPs it covers, so eviction and clear() never invalidate it. After a discontinuity, a
// packet that fails validPacketTiming included, the next packet kept is a keyframe.
class SourceBuffer {
public:
	explicit SourceBuffer(SourceBufferConfig config);

	~SourceBuffer() = default;
	SourceBuffer(const SourceBuffer &) = delete;
	SourceBuffer &operator=(const SourceBuffer &) = delete;
	SourceBuffer(SourceBuffer &&) = delete;
	SourceBuffer &operator=(SourceBuffer &&) = delete;

	void push(const EncodedPacket &packet);

	// Call it after the last packet of the previous encoder and before the first of
	// the next one. The configuration is empty when the encoder reports none.
	void setCodecConfig(VideoCodec codec, std::span<const uint8_t> codecConfig);

	Clip clip(Nanoseconds duration) const;
	Clip clip(Nanoseconds from, Nanoseconds to) const;

	SourceBufferStats stats() const;
	// False for a copy of the GOP being built.
	bool holds(const Gop &gop) const;

	// Resets the counters too, but keeps the codec configuration.
	void clear();
	// For a buffer that gets no keyframes, since eviction runs only at them.
	void expire(Nanoseconds now);

	// Eviction applies it at the next keyframe.
	void setByteBudget(size_t maxBytes);
	size_t byteBudget() const;
	Nanoseconds window() const noexcept { return config_.window; }

private:
	std::vector<std::shared_ptr<const Gop>> collectLocked(Nanoseconds from, Nanoseconds to) const;
	void sealLocked();
	// newest is the keyframe that starts the next GOP.
	void evictLocked(Nanoseconds newest);
	void dropEndingByLocked(Nanoseconds start);
	void dropFromLocked(Nanoseconds time);
	Nanoseconds newestTimeLocked() const noexcept;

	const SourceBufferConfig config_;
	size_t maxBytes_;

	mutable std::mutex mutex_;
	GopBuilder builder_;
	std::deque<std::shared_ptr<const Gop>> gops_;
	size_t sealedBytes_ = 0;
	// False while waiting for a keyframe.
	bool synced_ = false;
	Nanoseconds lastTime_{0};
	int64_t lastDts_ = 0;
	uint64_t droppedBeforeKeyframe_ = 0;
	uint64_t discontinuities_ = 0;
	uint64_t droppedOpenGops_ = 0;
};

} // namespace tapeloop
