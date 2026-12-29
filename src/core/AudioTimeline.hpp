// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/MediaTime.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace tapeloop {

inline constexpr size_t kMaxPcmChannels = 8;

struct PcmFormat {
	uint32_t sampleRate = 0;
	uint32_t channels = 0;
	// The number of OBS's speaker_layout. The audio is not played unless it is the layout of
	// that many channels.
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
	// from the clip's first time. Where it has no audio it writes silence, with a fade out
	// before it and a fade in after it: the timeline only fades where it starts and stops the
	// audio itself. A frame is not asked for again while the audio goes on, so silence given
	// for audio that arrives later is what plays.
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
	// Whether the audio also plays while the replay is slowed down, lower in pitch.
	bool slowMotion = false;
	// Another number whenever the shown source or clip changes, and so the provider.
	uint64_t shown = 0;
	Nanoseconds clipStart{0};
	Nanoseconds clipEnd{0};
	// The playhead: its place on the clip's clock and its rate in thousandths.
	Nanoseconds position{0};
	int32_t rate = 1000;
	bool playing = false;
	bool scrubbing = false;
	// Whether the clip is played from its end to its start: see mirrored(). Another direction is
	// other audio, as another clip is.
	bool reversed = false;
	// Null without audio to play, or while any of what it may be asked for is still missing:
	// the media of the clip from 5 ms before the position to 5 ms and a fade past where the
	// playhead will be two intervals and a millisecond later. When it becomes null the audio
	// fades out, and once it is back the audio fades in again, behind the silence that ended
	// it or after the gap. Only used during the tick.
	PcmProvider *pcm = nullptr;
};

// A clip played backwards as if it were another that has its frames in the other order, which
// plays forwards: the frame f of n is n - 1 - f there. Its provider has to give them so.
AudioTick mirrored(AudioTick tick) noexcept;

// Out of range values are brought into range.
struct AudioTimelineConfig {
	// The rate OBS mixes at.
	uint32_t outputRate = 48'000;
	// How long each fade in or out lasts.
	Nanoseconds fade = std::chrono::milliseconds(10);
	// libobs moves audio stamped closer than this to the end of the last back onto that end.
	Nanoseconds gap = std::chrono::milliseconds(70);
	// Added to the gap. libobs counts that end by itself, without what its resampler holds
	// back. What is taken off here for that is up to a frame off at each change of rate, and
	// for the same rates always to the same side: 600 changes with no gap between them can
	// leave its end almost 10 ms later than ours.
	Nanoseconds gapMargin = std::chrono::milliseconds(10);
};

// Turns the ticks of a player into the audio to push to OBS, so that each sample plays
// when the playhead is on it. Audio that reaches OBS late delays the audio of the whole
// program until OBS restarts, so it goes out ahead of the ticks, each chunk stamped to the
// sample where the last one ended, or a little before when the rate or the channels of the
// chunks change, which loses the end of the silence between them. What was pushed cannot
// be taken back, so when the audio stops or moves elsewhere it first fades out from there.
// Audio that starts before the last has played continues it. Any later one starts at the
// next tick, or further on to leave a gap that OBS does not close. Slowed down, the frames
// of a clip stay as they are and only declare a lower rate, which OBS resamples. It never
// reads a clock and does not allocate after construction. Used from one thread.
//
// Each OBS source that plays replays has one, kept as long as the source and made anew only
// when the audio of OBS is reset: a new one does not know where the last audio of the source
// ends, and could start within the gap.
class AudioTimeline {
public:
	static constexpr size_t kMaxChunkFrames = 1024;
	// Above it a provider is not played, which bounds the work of a tick.
	static constexpr uint32_t kMaxSampleRate = 192'000;

	explicit AudioTimeline(AudioTimelineConfig config = {});

	// Pushes what is missing up to two intervals after the video time and a millisecond
	// more: the audio until the next tick, and as much again in case a frame is skipped. A
	// fade out and the silence that ends the audio go past that, at once. The provider is
	// read one fade further than what is pushed, and never again once the audio it gave has
	// to stop.
	void tick(const AudioTick &tick, AudioSink &sink) noexcept;

	// When what was pushed ends, silence included, on the clock of the video times. The lowest
	// time if nothing was.
	Nanoseconds end() const noexcept { return end_; }

private:
	bool playing() const noexcept { return ahead_ > 0; }
	bool follows(const AudioTick &tick) const noexcept;
	Nanoseconds nextStart(Nanoseconds videoTime, Nanoseconds interval, bool newResampler) const noexcept;
	std::span<float> plane(size_t channel) noexcept
	{
		return std::span{samples_}.subspan(channel * planeFrames_, planeFrames_);
	}

	void play(PcmProvider &pcm, int64_t frames, AudioSink &sink) noexcept;
	void fadeOut(AudioSink &sink) noexcept;
	void pushTail(AudioSink &sink) noexcept;
	void pushSilence(int64_t frames, AudioSink &sink) noexcept;
	int64_t flushFrames() const noexcept;
	Nanoseconds lostTime() const noexcept;

	void readAhead(PcmProvider &pcm, int64_t frames) noexcept;
	void applyFades(int64_t frames, int64_t untilSilence) noexcept;
	void pushAhead(int64_t frames, int64_t untilSilence, AudioSink &sink) noexcept;
	void push(int64_t frames, AudioSink &sink) noexcept;
	float level(int64_t framesFromSilence) const noexcept;

	uint32_t outputRate_;
	Nanoseconds fade_;
	Nanoseconds gap_;

	// One plane per channel. While playing they hold the frames that follow the end of what
	// was pushed, enough of them for a fade out unless the clip ends before.
	size_t planeFrames_;
	std::vector<float> samples_;
	int64_t ahead_ = 0;

	// The audio being played.
	uint64_t shown_ = 0;
	bool reversed_ = false;
	PcmFormat format_;
	// The rate its frames are pushed at: the provider's times the rate of the playhead.
	uint32_t rate_ = 0;
	int64_t clipFrames_ = 0;
	int64_t fadeFrames_ = 1;
	// The first frame held, and how many were pushed since the audio last faded in.
	int64_t nextFrame_ = 0;
	int64_t played_ = 0;
	// Whether audio was pushed that the silence that ends it does not follow yet, and how much
	// silence does.
	bool tailDue_ = false;
	int64_t silentFrames_ = 0;

	// The end of what was pushed. It is counted in frames from the start of a piece, because
	// adding up the lengths of chunks, each rounded to a nanosecond, would drift. The lowest
	// time stands for nothing pushed yet.
	Nanoseconds pieceStart_{0};
	int64_t pieceFrames_ = 0;
	Nanoseconds end_ = Nanoseconds::min();
};

} // namespace tapeloop
