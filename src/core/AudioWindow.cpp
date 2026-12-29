// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioWindow.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <numbers>
#include <utility>

namespace tapeloop {
namespace {

using namespace std::chrono_literals;

constexpr Nanoseconds kFade = AudioTimelineConfig{}.fade;

// How AudioTimeline reads: from no more than this before the playhead to as much past where
// it will be, two intervals and a margin later.
constexpr Nanoseconds kMappingTolerance = 5ms;
constexpr Nanoseconds kLeadMargin = 1ms;
constexpr Nanoseconds kMinInterval = 1ms;
constexpr Nanoseconds kMaxInterval = 750ms;
constexpr int32_t kNormalRate = 1000;
// It rounds the playhead, the rate it declares, the frames of a tick and those of a fade,
// which add up to less than this.
constexpr int64_t kRoundingFrames = 3;

// A damaged packet can decode to samples of hundreds of millions, and a filter after this one
// would take long to forget them. Sound a little over full scale is no fault, since the level
// can still bring it down.
constexpr float kLoudestSample = 4.0f;

// Past any frame that a time can stand for, and far from where sums overflow.
constexpr int64_t kFurthestFrame = int64_t{1} << 60;

int64_t framesAt(Nanoseconds time, uint32_t sampleRate) noexcept
{
	return rescale(time.count(), kNanosecondTimebase, {1, static_cast<int32_t>(sampleRate)});
}

int64_t clipFramesOf(const AudioTick &tick, uint32_t sampleRate) noexcept
{
	return std::max(framesAt(saturatingSub(tick.clipEnd, tick.clipStart), sampleRate), int64_t{0});
}

// The formats that AudioTimeline plays.
bool playable(const PcmFormat &format) noexcept
{
	return format.sampleRate != 0 && format.sampleRate <= AudioTimeline::kMaxSampleRate && format.channels != 0 &&
	       format.channels <= kMaxPcmChannels && format.channels != 7 && format.layout == format.channels;
}

// The raised cosine of AudioTimeline.
std::vector<float> fadeIn(int64_t frames)
{
	std::vector<float> gains(static_cast<size_t>(frames));
	for (size_t frame = 0; frame < gains.size(); ++frame) {
		const double place = (static_cast<double>(frame) + 0.5) / static_cast<double>(frames);
		gains[frame] = static_cast<float>(0.5 - 0.5 * std::cos(std::numbers::pi * place));
	}
	return gains;
}

float validGain(float gain) noexcept
{
	return std::isfinite(gain) && gain > 0.0f ? gain : 0.0f;
}

} // namespace

FrameRange framesNeeded(const AudioTick &tick, uint32_t sampleRate) noexcept
{
	if (sampleRate == 0 || sampleRate > AudioTimeline::kMaxSampleRate) {
		return {};
	}
	const Nanoseconds lead = 2 * std::clamp(tick.interval, kMinInterval, kMaxInterval) + kLeadMargin;
	const Nanoseconds moves = tick.rate > 0 ? Nanoseconds{rescale(lead.count(), {tick.rate, kNormalRate}, {1, 1})}
						: 0ns;
	const Nanoseconds place = saturatingSub(tick.position, tick.clipStart);
	const Nanoseconds from = saturatingSub(place, kMappingTolerance);
	const Nanoseconds to = saturatingAdd(place, moves + kMappingTolerance + kFade);

	const int64_t clipFrames = clipFramesOf(tick, sampleRate);
	return {std::clamp(framesAt(from, sampleRate) - kRoundingFrames, int64_t{0}, clipFrames),
		std::clamp(framesAt(to, sampleRate) + kRoundingFrames, int64_t{0}, clipFrames)};
}

bool AudioWindow::prepare(const PcmFormat &format, Nanoseconds ahead)
{
	Memory memory;
	if (playable(format)) {
		const int64_t fadeFrames = std::max(framesAt(kFade, format.sampleRate), int64_t{1});
		memory.format = format;
		memory.behind = framesAt(kBehind, format.sampleRate);
		memory.frames =
			memory.behind + framesAt(std::clamp(ahead, 0ns, kMaxAhead), format.sampleRate) + fadeFrames;
		if (format == memory_.format && memory.frames == memory_.frames) {
			return true;
		}
		memory.samples.resize(static_cast<size_t>(memory.frames) * format.channels);
		memory.fade = fadeIn(fadeFrames);
	}
	{
		const std::lock_guard lock(mutex_);
		std::swap(memory, memory_);
		shown_.reset();
		begin_ = 0;
		end_ = 0;
	}
	written_ = 0;
	bytes_ = (memory_.samples.size() + memory_.fade.size()) * sizeof(float);
	return memory_.frames != 0;
}

std::optional<AudioTick> AudioWindow::lastTick() noexcept
{
	const std::lock_guard lock(mutex_);
	return tick_;
}

AudioWindow::Follow AudioWindow::follow(uint64_t shown) noexcept
{
	const std::optional<AudioTick> tick = lastTick();
	if (memory_.frames == 0 || !tick || tick->shown != shown) {
		return Follow::Elsewhere;
	}
	const FrameRange needed = framesNeeded(*tick, memory_.format.sampleRate);
	const int64_t kept = std::max(needed.begin - memory_.behind, int64_t{0});
	if (shown_ == shown && reversed_ == tick->reversed && needed.begin >= begin_ && kept <= written_) {
		const std::lock_guard lock(mutex_);
		begin_ = std::max(begin_, std::min(kept, end_));
		return Follow::GoesOn;
	}
	startOver(shown, tick->reversed, kept, clipFramesOf(*tick, memory_.format.sampleRate));
	return Follow::StartedOver;
}

void AudioWindow::startOver(uint64_t shown, bool reversed, int64_t first, int64_t clipFrames) noexcept
{
	{
		const std::lock_guard lock(mutex_);
		shown_ = shown;
		reversed_ = reversed;
		begin_ = first;
		end_ = first;
		readEnd_ = std::numeric_limits<int64_t>::min();
	}
	clipFrames_ = clipFrames;
	written_ = first;
	segment_ = first;
	last_ = Last::Nothing;
	fadesIn_ = false;
	finished_ = false;
}

size_t AudioWindow::write(int64_t first, size_t frames, const float *const *planes) noexcept
{
	if (!shown_ || finished_ || frames == 0) {
		return frames;
	}
	const auto count = static_cast<int64_t>(frames);
	first = std::clamp(first, -kFurthestFrame, kFurthestFrame);

	// The first frames of the piece that are not kept.
	int64_t dropped = 0;
	if (last_ == Last::Nothing && first <= written_ + 1) {
		dropped = std::max(written_ - first, int64_t{0});
		if (dropped >= count) {
			return frames;
		}
		last_ = Last::Audio;
	} else if (last_ != Last::Audio || first < written_ - 1 || first > written_ + 1) {
		if (!cut(first, first + count)) {
			return frames;
		}
		if (first > written_ && !silence(first)) {
			return 0;
		}
		dropped = written_ - first;
		segment_ = written_;
		last_ = Last::Audio;
		fadesIn_ = true;
	}

	const int64_t begin = written_;
	written_ += std::min(count - dropped, room());
	const std::span<const float *const> sources{planes, memory_.format.channels};
	for (size_t channel = 0; channel < sources.size(); ++channel) {
		std::span<const float> source{sources[channel], frames};
		source = source.subspan(static_cast<size_t>(dropped));
		for (int64_t frame = begin; frame < written_;) {
			const std::span<float> part = held(channel, frame, written_);
			std::ranges::transform(source.first(part.size()), part.begin(), [](float sample) {
				return std::clamp(sample, -kLoudestSample, kLoudestSample);
			});
			source = source.subspan(part.size());
			frame += static_cast<int64_t>(part.size());
		}
	}
	if (fadesIn_) {
		fade(segment_, begin, std::min(written_, segment_ + memory_.fadeFrames()));
	}
	cover(std::max(segment_, written_ - memory_.fadeFrames()));
	return static_cast<size_t>(dropped + written_ - begin);
}

bool AudioWindow::silence(int64_t until) noexcept
{
	if (!shown_ || finished_) {
		return true;
	}
	until = std::min(until, kFurthestFrame);
	if (last_ != Last::Silence) {
		if (until <= written_ + 1) {
			return true;
		}
		cut(until, until + 1);
	}
	const bool done = fillSilence(until);
	cover(written_);
	return done;
}

bool AudioWindow::finish() noexcept
{
	if (!shown_ || finished_) {
		return true;
	}
	// The one frame that rounding can leave after the audio is where the timeline has faded
	// to nothing.
	if (!silence(clipFrames_) || !fillSilence(clipFrames_)) {
		return false;
	}
	cover(written_);
	finished_ = true;
	return true;
}

// The frames of a channel from the first on that lie together in the ring.
std::span<float> AudioWindow::held(size_t channel, int64_t first, int64_t last) noexcept
{
	const int64_t place = first % memory_.frames;
	const int64_t count = std::min(last - first, memory_.frames - place);
	return std::span{memory_.samples}.subspan(
		channel * static_cast<size_t>(memory_.frames) + static_cast<size_t>(place), static_cast<size_t>(count));
}

// Where what is held ends for a piece that starts at a frame: there, or further on when the
// audio that has to fade out before it was read already. Silence needs no fade, and neither
// does what precedes the last segment, which ends in one.
int64_t AudioWindow::cutPlace(int64_t first) const noexcept
{
	const int64_t faded = std::max(first, readEnd_ + memory_.fadeFrames());
	int64_t place = first;
	if (readEnd_ > segment_) {
		place = last_ == Last::Audio ? faded : std::max(first, readEnd_);
	} else if (first < segment_) {
		place = std::min(faded, segment_);
	}
	return std::clamp(place, begin_, written_);
}

// Ends what is held, with a fade out, to make way for a piece of [first, last). False if that
// would leave nothing of the piece, and then nothing changed.
bool AudioWindow::cut(int64_t first, int64_t last) noexcept
{
	int64_t place = 0;
	int64_t fadeStart = 0;
	{
		const std::lock_guard lock(mutex_);
		place = cutPlace(first);
		if (last <= place) {
			return false;
		}
		fadeStart = place;
		if (place < segment_) {
			fadeStart = std::max(place - memory_.fadeFrames(), begin_);
		} else if (last_ == Last::Audio) {
			fadeStart = std::max(place - memory_.fadeFrames(), segment_);
		}
		end_ = std::min(end_, fadeStart);
	}
	fade(place, fadeStart, place);
	written_ = place;
	if (last_ != Last::Silence) {
		segment_ = place;
		last_ = Last::Silence;
	}
	return true;
}

// Fades frames out to a silence after them, or in from one before them.
void AudioWindow::fade(int64_t silence, int64_t first, int64_t last) noexcept
{
	for (int64_t frame = first; frame < last; ++frame) {
		const int64_t away = frame < silence ? silence - frame - 1 : frame - silence;
		for (size_t channel = 0; channel < memory_.format.channels; ++channel) {
			held(channel, frame, last).front() *= memory_.fade[static_cast<size_t>(away)];
		}
	}
}

// Writes silence up to a frame, or as far as it fits. False if that is not all of it.
bool AudioWindow::fillSilence(int64_t until) noexcept
{
	const int64_t begin = written_;
	written_ = std::clamp(until, written_, written_ + room());
	for (size_t channel = 0; channel < memory_.format.channels; ++channel) {
		for (int64_t frame = begin; frame < written_;) {
			const std::span<float> part = held(channel, frame, written_);
			std::ranges::fill(part, 0.0f);
			frame += static_cast<int64_t>(part.size());
		}
	}
	return written_ >= until;
}

void AudioWindow::cover(int64_t end) noexcept
{
	const std::lock_guard lock(mutex_);
	end_ = end;
}

AudioWindow::Reading::Reading(AudioWindow &window, const AudioTick &tick) noexcept
	: window_(window),
	  lock_(window.mutex_)
{
	window_.tick_ = tick;
	if (window_.shown_ == tick.shown && window_.reversed_ == tick.reversed) {
		covered_ = {window_.begin_, window_.end_};
		const FrameRange needed = framesNeeded(tick, window_.memory_.format.sampleRate);
		complete_ = needed.begin >= covered_.begin && needed.end <= covered_.end;
	}
}

void AudioWindow::Reading::setGain(float gain) noexcept
{
	gain = validGain(gain);
	if (gain == window_.gain_) {
		return;
	}
	const float left = static_cast<float>(window_.rampLeft_) / static_cast<float>(window_.rampFrames_);
	window_.gainBefore_ = window_.gain_ + (window_.gainBefore_ - window_.gain_) * left;
	window_.gain_ = gain;
	window_.rampFrames_ = std::max(window_.memory_.fadeFrames(), int64_t{1});
	window_.rampLeft_ = window_.rampFrames_;
}

void AudioWindow::Reading::startGain(float gain) noexcept
{
	window_.gain_ = validGain(gain);
	window_.rampLeft_ = 0;
}

void AudioWindow::Reading::read(int64_t first, size_t frames, float *const *planes) noexcept
{
	first = std::clamp(first, -kFurthestFrame, kFurthestFrame);
	const auto count = static_cast<int64_t>(frames);
	const int64_t begin = std::max(first, covered_.begin);
	const int64_t end = std::min(first + count, covered_.end);
	const int64_t ramped = std::min(window_.rampLeft_, count);
	const std::span<float *const> destinations{planes, window_.memory_.format.channels};
	for (size_t channel = 0; channel < destinations.size(); ++channel) {
		const std::span<float> plane{destinations[channel], frames};
		if (end - begin < count) {
			std::ranges::fill(plane, 0.0f);
		}
		for (int64_t frame = begin; frame < end;) {
			const std::span<const float> part = window_.held(channel, frame, end);
			std::ranges::copy(part, plane.begin() + (frame - first));
			frame += static_cast<int64_t>(part.size());
		}
		for (int64_t frame = 0; frame < ramped; ++frame) {
			const float left = static_cast<float>(window_.rampLeft_ - frame - 1) /
					   static_cast<float>(window_.rampFrames_);
			plane[static_cast<size_t>(frame)] *=
				window_.gain_ + (window_.gainBefore_ - window_.gain_) * left;
		}
		for (float &sample : plane.subspan(static_cast<size_t>(ramped))) {
			sample *= window_.gain_;
		}
	}
	window_.rampLeft_ -= ramped;
	if (begin < end) {
		window_.readEnd_ = end;
	}
}

} // namespace tapeloop
