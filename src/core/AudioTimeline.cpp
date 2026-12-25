// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioTimeline.hpp"

#include <algorithm>
#include <chrono>

namespace tapeloop {
namespace {

using namespace std::chrono_literals;

// How far the playhead may be from the audio before that counts as a jump. Rounding and
// the noise of the tick times stay far below it, and nobody hears it.
constexpr Nanoseconds kMappingTolerance = 5ms;

// libobs takes a timestamp two seconds or more from now for one of another clock. Two of
// the longest interval stay below that and still reach the next tick at 1 fps.
constexpr Nanoseconds kMinInterval = 1ms;
constexpr Nanoseconds kMaxInterval = 750ms;

Rational frameTimebase(uint32_t sampleRate) noexcept
{
	return {1, static_cast<int32_t>(sampleRate)};
}

Nanoseconds timeOfFrames(int64_t frames, uint32_t sampleRate) noexcept
{
	return Nanoseconds{rescale(frames, frameTimebase(sampleRate), kNanosecondTimebase)};
}

int64_t framesAt(Nanoseconds time, uint32_t sampleRate) noexcept
{
	return rescale(time.count(), kNanosecondTimebase, frameTimebase(sampleRate));
}

bool audible(const AudioTick &tick) noexcept
{
	return tick.withAudio && tick.pcm && tick.playing && !tick.scrubbing && tick.rate == 1000 &&
	       tick.position >= tick.clipStart;
}

bool playable(const PcmFormat &format) noexcept
{
	return format.sampleRate != 0 && format.sampleRate <= AudioTimeline::kMaxSampleRate && format.channels != 0 &&
	       format.channels <= kMaxPcmChannels;
}

} // namespace

AudioTimeline::AudioTimeline() : samples_(kMaxPcmChannels * kMaxChunkFrames) {}

void AudioTimeline::tick(const AudioTick &tick, AudioSink &sink) noexcept
{
	const PcmFormat format = audible(tick) ? tick.pcm->format() : PcmFormat{};
	if (!playable(format)) {
		active_ = false;
		return;
	}

	// Audio that ran out before this tick starts again from it rather than late.
	const bool continues = active_ && tick.shown == shown_ && format == format_ && end_ > tick.videoTime;
	if (!continues) {
		active_ = true;
		shown_ = tick.shown;
		format_ = format;
		pieceStart_ = std::max(tick.videoTime, end_);
		pieceFrames_ = 0;
		end_ = pieceStart_;
	}

	// Where the playhead will be when the next frame plays, from the start of the clip.
	const Nanoseconds ahead = saturatingSub(end_, tick.videoTime);
	const Nanoseconds media = saturatingSub(saturatingAdd(tick.position, ahead), tick.clipStart);
	const Nanoseconds planned = timeOfFrames(nextFrame_, format.sampleRate);
	if (!continues || saturatingSub(media, planned) > kMappingTolerance ||
	    saturatingSub(planned, media) > kMappingTolerance) {
		nextFrame_ = framesAt(media, format.sampleRate);
	}

	const Nanoseconds interval = std::clamp(tick.interval, kMinInterval, kMaxInterval);
	const Nanoseconds horizon = saturatingAdd(tick.videoTime, 2 * interval);
	const int64_t missing = framesAt(saturatingSub(horizon, pieceStart_), format.sampleRate) - pieceFrames_;
	const int64_t left = framesAt(saturatingSub(tick.clipEnd, tick.clipStart), format.sampleRate) - nextFrame_;
	push(*tick.pcm, std::min(missing, left), sink);
}

void AudioTimeline::push(PcmProvider &pcm, int64_t frames, AudioSink &sink) noexcept
{
	std::array<float *, kMaxPcmChannels> planes{};
	AudioChunk chunk;
	chunk.sampleRate = format_.sampleRate;
	chunk.channels = format_.channels;
	chunk.layout = format_.layout;
	for (size_t channel = 0; channel < format_.channels; ++channel) {
		planes[channel] = &samples_[channel * kMaxChunkFrames];
		chunk.planes[channel] = planes[channel];
	}

	while (frames > 0) {
		const int64_t count = std::min(frames, static_cast<int64_t>(kMaxChunkFrames));
		pcm.read(nextFrame_, static_cast<size_t>(count), planes.data());
		chunk.time = end_;
		chunk.frames = static_cast<uint32_t>(count);
		sink.push(chunk);

		nextFrame_ += count;
		pieceFrames_ += count;
		end_ = saturatingAdd(pieceStart_, timeOfFrames(pieceFrames_, format_.sampleRate));
		frames -= count;
	}
}

} // namespace tapeloop
