// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioTimeline.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <numbers>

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

// Added to the two intervals the audio goes ahead. After one skipped frame the next tick
// comes when those end, and rounding would leave the audio short of it by up to a frame.
constexpr Nanoseconds kLeadMargin = 1ms;

// The pitch goes down with the rate: two octaves here, and little worth hearing below.
constexpr int32_t kMinAudibleRate = 250;
constexpr int32_t kNormalRate = 1000;

constexpr Nanoseconds kMinFade = 1ms;
constexpr Nanoseconds kMaxFade = 100ms;
constexpr Nanoseconds kMaxGap = 1s;
constexpr uint32_t kMinOutputRate = 8'000;

// libobs mixes this many frames at a time and drops what is left of a source that stops
// pushing when it is less, so the end of a fade out is only heard with as much after it.
constexpr int64_t kMixFrames = 1024;
// Its resampler also holds back about 16 frames of the lower rate, and loses them when the
// rate or the format of the chunks changes.
constexpr int64_t kResamplerFrames = 16;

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

// As many frames of one rate as last what some of another do.
int64_t framesAtRate(int64_t frames, uint32_t from, uint32_t to) noexcept
{
	return frames * to / from;
}

// Where the playhead will be at a time, from the start of the clip.
Nanoseconds mediaAt(const AudioTick &tick, Nanoseconds time) noexcept
{
	const Nanoseconds ahead{rescale(saturatingSub(time, tick.videoTime).count(), {tick.rate, kNormalRate}, {1, 1})};
	return saturatingSub(saturatingAdd(tick.position, ahead), tick.clipStart);
}

bool audible(const AudioTick &tick) noexcept
{
	const bool audibleRate = tick.rate == kNormalRate ||
				 (tick.slowMotion && tick.rate >= kMinAudibleRate && tick.rate < kNormalRate);
	return tick.withAudio && tick.pcm && tick.playing && !tick.scrubbing && audibleRate &&
	       tick.position >= tick.clipStart;
}

// The rate at which a clip's frames last as long as they do on screen.
uint32_t rateAt(uint32_t sampleRate, int32_t rate) noexcept
{
	return static_cast<uint32_t>(rescale(sampleRate, {rate, kNormalRate}, {1, 1}));
}

// libobs takes the number of planes it reads from the layout, not from the channels. Its
// layouts are numbered by their channels, and none has seven.
bool playable(const PcmFormat &format) noexcept
{
	return format.sampleRate != 0 && format.sampleRate <= AudioTimeline::kMaxSampleRate && format.channels != 0 &&
	       format.channels <= kMaxPcmChannels && format.channels != 7 && format.layout == format.channels;
}

} // namespace

AudioTick mirrored(AudioTick tick) noexcept
{
	tick.position = saturatingAdd(tick.clipStart, saturatingSub(tick.clipEnd, tick.position));
	tick.rate = -std::max(tick.rate, -std::numeric_limits<int32_t>::max());
	tick.reversed = !tick.reversed;
	return tick;
}

AudioTimeline::AudioTimeline(AudioTimelineConfig config)
	: outputRate_(std::clamp(config.outputRate, kMinOutputRate, kMaxSampleRate)),
	  fade_(std::clamp(config.fade, kMinFade, kMaxFade)),
	  gap_(std::clamp(config.gap, Nanoseconds{0}, kMaxGap) + std::clamp(config.gapMargin, Nanoseconds{0}, kMaxGap)),
	  planeFrames_(kMaxChunkFrames + static_cast<size_t>(framesAt(fade_, kMaxSampleRate))),
	  samples_(kMaxPcmChannels * planeFrames_)
{
}

void AudioTimeline::tick(const AudioTick &tick, AudioSink &sink) noexcept
{
	const PcmFormat format = audible(tick) ? tick.pcm->format() : PcmFormat{};
	const uint32_t rate = playable(format) ? rateAt(format.sampleRate, tick.rate) : 0;
	const bool wanted = rate != 0;
	const int64_t clipFrames = wanted ? framesAt(saturatingSub(tick.clipEnd, tick.clipStart), format.sampleRate)
					  : 0;

	// Audio that ran out before this tick has already been cut, and its fade would be late.
	const bool ranOut = end_ <= tick.videoTime;
	if (ranOut) {
		ahead_ = 0;
		tailDue_ = false;
	}
	const bool continues = wanted && tick.shown == shown_ && tick.reversed == reversed_ && format == format_ &&
			       rate == rate_ && clipFrames == clipFrames_ && follows(tick);
	if (playing() && !continues) {
		fadeOut(sink);
	}
	if (!wanted) {
		pushTail(sink);
		return;
	}
	// libobs only sees the rate that the chunks declare. Frames of another rate at another speed
	// can declare the same, and go through the same resampler.
	const bool newResampler = rate != rate_ || format.channels != format_.channels;
	if (!playing() && tailDue_ && newResampler) {
		pushSilence(flushFrames(), sink);
	}

	const Nanoseconds interval = std::clamp(tick.interval, kMinInterval, kMaxInterval);
	const Nanoseconds start = nextStart(tick.videoTime, interval, newResampler);
	const bool newPiece = ranOut || newResampler;
	const Nanoseconds pieceStart = newPiece ? start : pieceStart_;
	const int64_t pieceFrames = newPiece ? 0 : pieceFrames_;
	const Nanoseconds horizon = saturatingAdd(tick.videoTime, 2 * interval + kLeadMargin);
	const int64_t missing = framesAt(saturatingSub(horizon, pieceStart), rate) - pieceFrames;

	if (!playing()) {
		const int64_t first = framesAt(mediaAt(tick, start), format.sampleRate);
		if (first >= clipFrames) {
			pushTail(sink);
			return;
		}
		// A fade out, its tail or the gap after them can reach further than this tick has
		// to. The playhead may still move until the start is due. If the ticks stall until the
		// audio runs out, that fade out never gets its silence and may end in a click. It takes
		// a stall right after a jump or a change of speed, at about 100 fps or more, and the
		// silence pushed here would delay the audio after every such jump.
		if (missing <= 0) {
			return;
		}
		shown_ = tick.shown;
		reversed_ = tick.reversed;
		format_ = format;
		rate_ = rate;
		clipFrames_ = clipFrames;
		fadeFrames_ = std::max(framesAt(fade_, rate), int64_t{1});
		nextFrame_ = first;
		played_ = 0;
		pieceStart_ = pieceStart;
		pieceFrames_ = pieceFrames;
		end_ = start;
	}

	play(*tick.pcm, missing, sink);
	if (!playing()) {
		pushTail(sink);
	}
}

bool AudioTimeline::follows(const AudioTick &tick) const noexcept
{
	const Nanoseconds media = mediaAt(tick, end_);
	const Nanoseconds planned = timeOfFrames(nextFrame_, format_.sampleRate);
	return saturatingSub(media, planned) <= kMappingTolerance && saturatingSub(planned, media) <= kMappingTolerance;
}

// Audio that has not played yet is continued. For libobs it ends before the silence that its
// resampler lost, and the next audio goes there. Counted from the end of what was pushed it
// would come that much too early, and more with each change, until a stamp was a gap away
// from the end of libobs and left a hole.
//
// Once the audio has played, what comes next must not land within the gap: libobs would move
// it back onto an end it may have mixed past already. Nor may it start on the tick, whose
// video time has passed when the audio reaches libobs, by up to an interval after a late
// frame: a window mixed in between would find it missing.
Nanoseconds AudioTimeline::nextStart(Nanoseconds videoTime, Nanoseconds interval, bool newResampler) const noexcept
{
	if (end_ > videoTime) {
		return newResampler ? std::max(videoTime, saturatingSub(end_, lostTime())) : end_;
	}
	const Nanoseconds nextTick = saturatingAdd(videoTime, interval);
	return end_ == Nanoseconds::min() ? nextTick : std::max(nextTick, saturatingAdd(end_, gap_));
}

// Stops playing once the clip has no more frames.
void AudioTimeline::play(PcmProvider &pcm, int64_t frames, AudioSink &sink) noexcept
{
	while (frames > 0) {
		const int64_t wanted = std::min(frames, static_cast<int64_t>(kMaxChunkFrames));
		readAhead(pcm, wanted + fadeFrames_);
		const int64_t count = std::min(wanted, ahead_);
		if (count == 0) {
			return;
		}
		pushAhead(count, std::numeric_limits<int64_t>::max(), sink);
		frames -= count;
	}
}

void AudioTimeline::fadeOut(AudioSink &sink) noexcept
{
	int64_t untilSilence = fadeFrames_;
	while (ahead_ > 0) {
		const int64_t count = std::min(ahead_, static_cast<int64_t>(kMaxChunkFrames));
		pushAhead(count, untilSilence, sink);
		untilSilence -= count;
	}
}

void AudioTimeline::pushTail(AudioSink &sink) noexcept
{
	if (!tailDue_) {
		return;
	}
	pushSilence(std::max(kMixFrames, framesAtRate(kMixFrames, outputRate_, rate_)) + flushFrames(), sink);
	tailDue_ = false;
}

// Brings the silence after the last audio up to a number of frames.
void AudioTimeline::pushSilence(int64_t frames, AudioSink &sink) noexcept
{
	for (size_t channel = 0; channel < format_.channels; ++channel) {
		std::ranges::fill(plane(channel).first(kMaxChunkFrames), 0.0f);
	}
	while (silentFrames_ < frames) {
		const int64_t count = std::min(frames - silentFrames_, static_cast<int64_t>(kMaxChunkFrames));
		push(count, sink);
		silentFrames_ += count;
	}
}

// The silence that brings the last audio out of the resampler. Twice what it holds is safe,
// and covers the rounding between rates.
int64_t AudioTimeline::flushFrames() const noexcept
{
	return rate_ == outputRate_ ? 0 : framesAtRate(2 * kResamplerFrames, std::min(rate_, outputRate_), rate_);
}

// How long what the resampler holds lasts.
Nanoseconds AudioTimeline::lostTime() const noexcept
{
	return rate_ == outputRate_ ? 0ns : timeOfFrames(kResamplerFrames, std::min(rate_, outputRate_));
}

// Brings the frames held up to a number, or to the end of the clip.
void AudioTimeline::readAhead(PcmProvider &pcm, int64_t frames) noexcept
{
	const int64_t first = nextFrame_ + ahead_;
	const int64_t count = std::min(frames - ahead_, clipFrames_ - first);
	if (count <= 0) {
		return;
	}
	std::array<float *, kMaxPcmChannels> planes{};
	for (size_t channel = 0; channel < format_.channels; ++channel) {
		planes[channel] = &plane(channel)[static_cast<size_t>(ahead_)];
	}
	pcm.read(first, static_cast<size_t>(count), planes.data());
	ahead_ += count;
}

// The gain is the product of every fade that reaches a frame, so it never steps when one
// begins before another is over.
void AudioTimeline::applyFades(int64_t frames, int64_t untilSilence) noexcept
{
	const int64_t untilClipEnd = clipFrames_ - nextFrame_;
	if (played_ >= fadeFrames_ && untilClipEnd - frames >= fadeFrames_ && untilSilence - frames >= fadeFrames_) {
		return;
	}
	for (int64_t frame = 0; frame < frames; ++frame) {
		const float gain =
			level(played_ + frame) * level(untilClipEnd - frame - 1) * level(untilSilence - frame - 1);
		for (size_t channel = 0; channel < format_.channels; ++channel) {
			plane(channel)[static_cast<size_t>(frame)] *= gain;
		}
	}
}

void AudioTimeline::pushAhead(int64_t frames, int64_t untilSilence, AudioSink &sink) noexcept
{
	applyFades(frames, untilSilence);
	push(frames, sink);
	tailDue_ = true;
	silentFrames_ = 0;

	ahead_ -= frames;
	nextFrame_ += frames;
	played_ += frames;
	for (size_t channel = 0; channel < format_.channels; ++channel) {
		const std::span<float> held = plane(channel);
		std::ranges::copy(held.subspan(static_cast<size_t>(frames), static_cast<size_t>(ahead_)), held.begin());
	}
}

void AudioTimeline::push(int64_t frames, AudioSink &sink) noexcept
{
	AudioChunk chunk;
	chunk.time = end_;
	chunk.sampleRate = rate_;
	chunk.frames = static_cast<uint32_t>(frames);
	chunk.channels = format_.channels;
	chunk.layout = format_.layout;
	for (size_t channel = 0; channel < format_.channels; ++channel) {
		chunk.planes[channel] = plane(channel).data();
	}
	sink.push(chunk);

	pieceFrames_ += frames;
	end_ = saturatingAdd(pieceStart_, timeOfFrames(pieceFrames_, rate_));
}

// A raised cosine, taken at the middle of each frame so that a fade in and a fade out
// mirror each other.
float AudioTimeline::level(int64_t framesFromSilence) const noexcept
{
	if (framesFromSilence >= fadeFrames_) {
		return 1.0f;
	}
	const double place = (static_cast<double>(framesFromSilence) + 0.5) / static_cast<double>(fadeFrames_);
	return static_cast<float>(0.5 - 0.5 * std::cos(std::numbers::pi * place));
}

} // namespace tapeloop
