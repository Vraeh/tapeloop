// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/MediaTime.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace tapeloop {

inline constexpr size_t kMaxPcmChannels = 8;

struct PcmFormat {
	uint32_t sampleRate = 0;
	uint32_t channels = 0;
	// The number of OBS's speaker_layout, passed on as it is.
	uint32_t layout = 0;

	bool operator==(const PcmFormat &) const = default;
};

// The audio of a clip, as planar floats.
class PcmProvider {
public:
	PcmProvider() = default;
	virtual ~PcmProvider() = default;

	PcmProvider(const PcmProvider &) = delete;
	PcmProvider &operator=(const PcmProvider &) = delete;
	PcmProvider(PcmProvider &&) = delete;
	PcmProvider &operator=(PcmProvider &&) = delete;

	virtual PcmFormat format() const noexcept = 0;
	// Fills `frames` samples of one plane per channel, from the frame `first`, which counts
	// from the clip's first time. Where it has no audio it writes silence.
	virtual void read(int64_t first, size_t frames, float *const *planes) noexcept = 0;
};

// Audio to push to OBS. The planes past the channels are null, and the samples are only
// borrowed for the call.
struct AudioChunk {
	// When the first frame plays, on the OBS clock.
	Nanoseconds time{0};
	uint32_t sampleRate = 0;
	uint32_t frames = 0;
	uint32_t channels = 0;
	uint32_t layout = 0;
	std::array<const float *, kMaxPcmChannels> planes{};
};

// Takes the chunks in order, as they are made.
class AudioSink {
public:
	AudioSink() = default;
	virtual ~AudioSink() = default;

	AudioSink(const AudioSink &) = delete;
	AudioSink &operator=(const AudioSink &) = delete;
	AudioSink(AudioSink &&) = delete;
	AudioSink &operator=(AudioSink &&) = delete;

	virtual void push(const AudioChunk &chunk) noexcept = 0;
};

// What a player shows at one video tick, once the tick's controls have applied.
struct AudioTick {
	Nanoseconds videoTime{0};
	// The time to the next tick.
	Nanoseconds interval{0};
	// Whether this airing plays the replay's audio.
	bool withAudio = false;
	// Another number whenever the shown source or clip changes, and so the provider.
	uint64_t shown = 0;
	Nanoseconds clipStart{0};
	Nanoseconds clipEnd{0};
	// The playhead: its place on the clip's clock and its rate in thousandths.
	Nanoseconds position{0};
	int32_t rate = 1000;
	bool playing = false;
	bool scrubbing = false;
	// Null without audio to play. Only used during the tick.
	PcmProvider *pcm = nullptr;
};

// Turns the ticks of a player into the audio to push to OBS, so that each sample plays when
// the playhead is on it. Audio that reaches OBS late delays the audio of the whole program
// until OBS restarts, so it goes out ahead of the ticks, each chunk stamped to the sample
// where the last one ended. It never reads a clock and does not allocate after
// construction. Used from one thread.
class AudioTimeline {
public:
	static constexpr size_t kMaxChunkFrames = 1024;
	// Above it a provider is not played, which bounds the work of a tick.
	static constexpr uint32_t kMaxSampleRate = 192'000;

	AudioTimeline();

	// Pushes what is missing up to two intervals after the video time: the audio until the
	// next tick, and as much again in case that one is late.
	void tick(const AudioTick &tick, AudioSink &sink) noexcept;

private:
	void push(PcmProvider &pcm, int64_t frames, AudioSink &sink) noexcept;

	std::vector<float> samples_;

	// The audio being played, while active_.
	bool active_ = false;
	uint64_t shown_ = 0;
	PcmFormat format_;
	// The frames of the provider follow each other from here on.
	int64_t nextFrame_ = 0;

	// The end of what was pushed. It is counted in frames from the start of a piece, because
	// adding up the lengths of chunks, each rounded to a nanosecond, would drift.
	Nanoseconds pieceStart_{0};
	int64_t pieceFrames_ = 0;
	Nanoseconds end_ = Nanoseconds::min();
};

} // namespace tapeloop
