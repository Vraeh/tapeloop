// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/MediaTime.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace tapeloop {

// Rates are in thousandths of real time: 250 is quarter speed, -1000 is real time
// backwards. Integers keep the accumulated position exact and replayable.
struct PlayheadConfig {
	int32_t minRate = 50;
	int32_t maxRate = 4000;

	// A scrub goes at the start rate until the key has been held for scrubRampStart,
	// then speeds up linearly to the end rate at scrubRampEnd.
	int32_t scrubStartRate = 500;
	int32_t scrubEndRate = 4000;
	Nanoseconds scrubRampStart = std::chrono::milliseconds(250);
	Nanoseconds scrubRampEnd = std::chrono::milliseconds(1500);
};

enum class ScrubDirection { Forward, Backward };
inline constexpr size_t kScrubDirections = 2;
static_assert(static_cast<size_t>(ScrubDirection::Backward) + 1 == kScrubDirections);

enum class ScrubHolder { Hotkeys, Dock };
inline constexpr size_t kScrubHolders = 2;
static_assert(static_cast<size_t>(ScrubHolder::Dock) + 1 == kScrubHolders);

// Never reads a clock: the caller passes the wall time elapsed since the previous call,
// so the same calls always give the same positions.
class Playhead {
public:
	explicit Playhead(PlayheadConfig config = {});

	// Waits paused on the first frame. The speed is kept from the previous clip, but
	// a new clip always plays forward.
	void load(std::vector<Nanoseconds> frameTimes);
	bool empty() const noexcept { return frames_.empty(); }
	Nanoseconds firstTime() const noexcept { return frames_.empty() ? Nanoseconds{0} : frames_.front(); }
	Nanoseconds lastTime() const noexcept { return frames_.empty() ? Nanoseconds{0} : frames_.back(); }

	void advance(Nanoseconds elapsed);

	// At the end it plays towards, starts again from the other one.
	void play() noexcept;
	void pause() noexcept { playing_ = false; }
	void togglePause() noexcept;

	// Clamped to the limits. Zero is not a rate: it pauses and keeps the current one.
	void setRate(int32_t rate) noexcept;
	void reverse() noexcept { rate_ = -rate_; }

	// Pauses. seek() leaves the play state alone.
	void step(int frames) noexcept;
	void seek(Nanoseconds time) noexcept;

	// Play state and rate are left alone, so the end of a scrub resumes exactly what
	// was going on. Held by several inputs at once, it goes the way of the latest one
	// still held, and an input never ends a scrub it did not begin. Every hold
	// restarts the curve.
	void holdScrub(ScrubHolder holder, ScrubDirection direction) noexcept;
	void releaseScrub(ScrubHolder holder, ScrubDirection direction) noexcept;

	Nanoseconds position() const noexcept { return position_; }
	int32_t rate() const noexcept { return rate_; }
	// Zero when paused, the scrub curve while scrubbing.
	int32_t effectiveRate() const noexcept;
	bool playing() const noexcept { return playing_; }
	bool scrubbing() const noexcept { return scrubbing_; }
	bool atStart() const noexcept;
	bool atEnd() const noexcept;

	size_t displayedFrame() const noexcept;

private:
	struct ScrubHold {
		ScrubHolder holder = ScrubHolder::Hotkeys;
		ScrubDirection direction = ScrubDirection::Forward;
	};
	static constexpr size_t kScrubHolds = kScrubHolders * kScrubDirections;

	void startScrub(ScrubDirection direction) noexcept;
	int32_t scrubRate(Nanoseconds held) const noexcept;
	void advanceScrub(int64_t elapsed) noexcept;
	void move(int64_t elapsed, int64_t doubledRate) noexcept;
	void moveTo(Nanoseconds time) noexcept;

	PlayheadConfig config_;
	std::vector<Nanoseconds> frames_;
	Nanoseconds position_{0};
	// Half-thousandths of a nanosecond not yet added to position_, always in
	// [0, 2000). Halves let a scrub piece move at the exact average of two rates.
	int64_t remainder_ = 0;
	int32_t rate_ = 1000;
	bool playing_ = false;
	bool scrubbing_ = false;
	ScrubDirection scrubDirection_ = ScrubDirection::Forward;
	Nanoseconds scrubHeld_{0};
	// Oldest first.
	std::array<ScrubHold, kScrubHolds> holds_{};
	size_t holdCount_ = 0;
};

} // namespace tapeloop
