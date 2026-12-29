// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioTimeline.hpp"
#include "core/MediaTime.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace tapeloop {

// Frames counted from the clip's first time. The end is not included.
struct FrameRange {
	int64_t begin = 0;
	int64_t end = 0;

	bool operator==(const FrameRange &) const = default;
};

// What an AudioTimeline with the default fade may read in a tick, and a few frames more for its
// rounding. A tick that plays nothing has them too: they are what it would need to play.
FrameRange framesNeeded(const AudioTick &tick, uint32_t sampleRate) noexcept;

// The decoded audio of a clip around the playhead, a ring that covers one range of frames. One
// thread fills it, and the ticks read it through a Reading on another. The filler writes only
// outside the range, without the lock, and locks to move its ends, so a tick never waits for
// more than a few assignments.
//
// Pieces of audio come in the order they play. One that starts where the last ended, give or
// take a frame of rounding, goes on from it. At any other join the audio fades out and in, and
// of two that overlap the later wins, but for what was read already. So the last fade of what
// was written is not covered until what follows it is known.
class AudioWindow {
public:
	// Kept behind what the tick needs, so that a step or a short seek back finds it.
	static constexpr Nanoseconds kBehind = std::chrono::milliseconds(100);
	static constexpr Nanoseconds kMaxAhead = std::chrono::seconds(10);

	class Reading;

	enum class Follow {
		// Nothing to fill: the last tick showed another clip, or there is no memory.
		Elsewhere,
		GoesOn,
		// The audio to give now is that from next() on.
		StartedOver,
	};

	AudioWindow() = default;
	~AudioWindow() = default;

	AudioWindow(const AudioWindow &) = delete;
	AudioWindow &operator=(const AudioWindow &) = delete;
	AudioWindow(AudioWindow &&) = delete;
	AudioWindow &operator=(AudioWindow &&) = delete;

	// All but bytes() is for the thread that fills it.

	// `ahead` counts from the first frame a tick needs. Under what a tick needs, 0.1 s at 30 fps
	// and 1.6 s at the longest interval, nothing ever plays. Empties the window unless it has
	// that format and length already. False, with the memory freed, for a format that an
	// AudioTimeline does not play. If it throws std::bad_alloc nothing changed.
	bool prepare(const PcmFormat &format, Nanoseconds ahead);

	// What the last Reading was made with. Its provider is only of that tick.
	std::optional<AudioTick> lastTick() noexcept;

	// Goes where the last tick was, if it showed the clip with that number. Nothing else makes
	// room or starts over, so it comes before each piece of work.
	Follow follow(uint64_t shown) noexcept;
	// Empties it to be filled from a frame on, for a use of it that has no ticks to follow.
	void startOver(uint64_t shown, bool reversed, int64_t first, int64_t clipFrames) noexcept;

	// Whether the audio to give now is that of the mirrored clip. The last tick can be of the
	// other direction already.
	bool reversed() const noexcept { return reversed_; }
	int64_t fadeFrames() const noexcept { return memory_.fadeFrames(); }

	// Where audio that goes on starts, and how many frames fit from there.
	int64_t next() const noexcept { return written_; }
	int64_t room() const noexcept { return begin_ + memory_.frames - written_; }

	// Returns how many frames are done with, dropped ones included. The others did not fit, and
	// are to be given again, as a piece of their own, once there is room. Samples are limited to
	// 4 times full scale.
	size_t write(int64_t first, size_t frames, const float *const *planes) noexcept;
	// There is no audio before a frame. False if that did not fit yet, to be said again.
	bool silence(int64_t until) noexcept;
	// There is no more audio in the clip. Audio that lasts until its end does not fade, since the
	// timeline does it there. False as in silence().
	bool finish() noexcept;

	// For any thread.
	size_t bytes() const noexcept { return bytes_; }

private:
	struct Memory {
		PcmFormat format;
		int64_t frames = 0;
		int64_t behind = 0;
		// One ring after another, a channel each.
		std::vector<float> samples;
		// The gain of each frame of a fade in.
		std::vector<float> fade;

		int64_t fadeFrames() const noexcept { return static_cast<int64_t>(fade.size()); }
	};

	enum class Last { Nothing, Audio, Silence };

	std::span<float> held(size_t channel, int64_t first, int64_t last) noexcept;
	int64_t cutPlace(int64_t first) const noexcept;
	bool cut(int64_t first, int64_t last) noexcept;
	void fade(int64_t silence, int64_t first, int64_t last) noexcept;
	bool fillSilence(int64_t until) noexcept;
	void cover(int64_t end) noexcept;

	// Guards the memory, the range covered and what the ticks leave. The filler reads without it
	// what only the filler changes.
	std::mutex mutex_;
	Memory memory_;
	std::atomic<size_t> bytes_{0};
	std::optional<uint64_t> shown_;
	bool reversed_ = false;
	// The range covered.
	int64_t begin_ = 0;
	int64_t end_ = 0;

	// Left by the ticks.
	std::optional<AudioTick> tick_;
	int64_t readEnd_ = std::numeric_limits<int64_t>::min();
	float gain_ = 1.0f;
	float gainBefore_ = 1.0f;
	int64_t rampFrames_ = 1;
	int64_t rampLeft_ = 0;

	// Of the filler alone.
	int64_t clipFrames_ = 0;
	int64_t written_ = 0;
	// The first of the last frames written that are all audio without a join, or all silence.
	int64_t segment_ = 0;
	Last last_ = Last::Nothing;
	bool fadesIn_ = false;
	bool finished_ = false;
};

// The window during one tick. It holds the lock, so what is covered does not change while it
// lives, and it must not outlive the tick.
class AudioWindow::Reading final : public PcmProvider {
public:
	Reading(AudioWindow &window, const AudioTick &tick) noexcept;

	// For AudioTick::pcm: null while any frame that the tick needs is missing.
	PcmProvider *pcm() noexcept { return complete_ ? this : nullptr; }
	FrameRange covered() const noexcept { return covered_; }

	// Linear. A change ramps over the frames of a fade as they are read. A gain that is negative
	// or not a number is silence.
	void setGain(float gain) noexcept;
	// Without a ramp, for what starts to play.
	void startGain(float gain) noexcept;

	PcmFormat format() const noexcept override { return window_.memory_.format; }
	// Silence outside what is covered.
	void read(int64_t first, size_t frames, float *const *planes) noexcept override;

private:
	AudioWindow &window_;
	const std::lock_guard<std::mutex> lock_;
	FrameRange covered_;
	bool complete_ = false;
};

} // namespace tapeloop
