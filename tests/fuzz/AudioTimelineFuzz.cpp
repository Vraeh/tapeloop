// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioTimeline.hpp"
#include "core/Playhead.hpp"

#include "FuzzInput.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <numbers>
#include <optional>
#include <span>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AudioChunk;
using tapeloop::AudioSink;
using tapeloop::AudioTick;
using tapeloop::AudioTimeline;
using tapeloop::AudioTimelineConfig;
using tapeloop::kMaxPcmChannels;
using tapeloop::Nanoseconds;
using tapeloop::PcmFormat;
using tapeloop::PcmProvider;
using tapeloop::Playhead;
using tapeloop::ScrubDirection;
using tapeloop::ScrubHolder;
using tapeloop::fuzz::FuzzInput;
using tapeloop::fuzz::require;

namespace {

__extension__ typedef __int128 Int128;

constexpr Int128 kSecond = 1'000'000'000;
constexpr Int128 kMinTime = std::numeric_limits<int64_t>::min();
constexpr Int128 kMaxTime = std::numeric_limits<int64_t>::max();

constexpr double kTolerance = 5e6;
constexpr int64_t kMixFrames = 1024;
// What a resampler of libobs holds back, in frames of its lower rate, and the least and the
// most silence that is worth pushing for it.
constexpr int64_t kHeld = 16;
constexpr int64_t kLeastHeld = 17;
constexpr int64_t kMostHeld = 33;

// An input ends after either, which keeps the slowest ones to some tens of milliseconds.
constexpr int kMaxTicks = 100;
constexpr int64_t kMaxSamples = 250'000;

// Halves go away from zero. The divisor must be positive.
Int128 divideRounded(Int128 value, Int128 divisor)
{
	const Int128 half = value < 0 ? -divisor : divisor;
	return (2 * value + half) / (2 * divisor);
}

Int128 divideUp(Int128 value, Int128 divisor)
{
	return (value + divisor - 1) / divisor;
}

Int128 clampTime(Int128 time)
{
	return std::clamp(time, kMinTime, kMaxTime);
}

// Whether OBS has a layout for the channels and it is the one given.
bool hasLayout(const PcmFormat &format)
{
	return format.layout == format.channels &&
	       ((format.channels >= 1 && format.channels <= 6) || format.channels == 8);
}

// Far enough from the ends of the clock that no sum in a tick reaches them.
bool farFromEnds(Int128 time)
{
	constexpr Int128 kFar = Int128{1} << 60;
	return time > -kFar && time < kFar;
}

// What a sample is before any fade. The first channel is constant, so it carries the gain
// alone; the others tell the clip, its direction, the frame and the channel.
float sampleOf(uint64_t shown, bool reversed, int64_t frame, size_t channel)
{
	if (channel == 0) {
		return 1.0f;
	}
	const uint64_t number =
		static_cast<uint64_t>(frame) + shown * 7919 + channel * 104'729 + (reversed ? 31'337 : 0);
	return 1.0f + static_cast<float>(number & 0xffff) / 65536.0f;
}

// Frames of one clip in one direction at one rate, one after another.
struct Stretch {
	uint64_t shown = 0;
	bool reversed = false;
	PcmFormat format;
	Int128 rate = 1;
	int64_t clipFrames = 0;
	int64_t fadeFrames = 1;
	// The frames read and not pushed yet are [next, readEnd).
	int64_t next = 0;
	int64_t readEnd = 0;
	int64_t pushed = 0;

	int64_t held() const { return readEnd - next; }
	double level(int64_t framesFromSilence) const
	{
		if (framesFromSilence >= fadeFrames) {
			return 1.0;
		}
		return 0.5 - 0.5 * std::cos(std::numbers::pi * (static_cast<double>(framesFromSilence) + 0.5) /
					    static_cast<double>(fadeFrames));
	}
};

// The end that libobs counts for the audio of a source, from what comes out of its resampler.
class LibobsEnd {
public:
	explicit LibobsEnd(Int128 outputRate) : outputRate_(outputRate) {}

	Int128 end() const { return end_; }
	// Whether the last chunk was moved to where the one before it ended.
	bool moved() const { return moved_; }

	void push(const AudioChunk &chunk)
	{
		const PcmFormat format{chunk.sampleRate, chunk.channels, chunk.layout};
		if (format != format_) {
			format_ = format;
			in_ = 0;
			out_ = 0;
		}
		const Int128 stamp = chunk.time.count();
		const Int128 off = stamp < end_ ? end_ - stamp : stamp - end_;
		moved_ = off < 70'000'000;
		in_ += chunk.frames;
		Int128 out = in_;
		if (format.sampleRate != outputRate_) {
			const Int128 held =
				divideRounded(kHeld * outputRate_, std::min<Int128>(format.sampleRate, outputRate_));
			out = std::max<Int128>(divideRounded(in_ * outputRate_, format.sampleRate) - held, 0);
		}
		end_ = (moved_ ? end_ : stamp) + (out - out_) * kSecond / outputRate_;
		out_ = out;
	}

private:
	Int128 outputRate_;
	PcmFormat format_;
	Int128 in_ = 0;
	Int128 out_ = 0;
	Int128 end_ = 2 * kMinTime;
	bool moved_ = false;
};

// The rules of the timeline, checked against what it reads and pushes in each tick.
class Model final : public AudioSink {
public:
	explicit Model(const AudioTimelineConfig &config)
		: outputRate_(std::clamp(config.outputRate, 8'000u, 192'000u)),
		  fade_(std::clamp<Nanoseconds>(config.fade, 1ms, 100ms).count()),
		  gap_((std::clamp<Nanoseconds>(config.gap, 0ns, 1s) +
			std::clamp<Nanoseconds>(config.gapMargin, 0ns, 1s))
			       .count()),
		  libobs_(outputRate_)
	{
	}

	int64_t samples() const { return samples_; }
	// Where the audio pushed so far ends.
	Nanoseconds end() const { return Nanoseconds{static_cast<int64_t>(end_.value_or(now_))}; }

	void begin(const AudioTick &tick, const PcmFormat &format)
	{
		tick_ = tick;
		format_ = format;
		now_ = tick.videoTime.count();
		interval_ = std::clamp<Nanoseconds>(tick.interval, 1ms, 750ms).count();
		horizon_ = clampTime(now_ + 2 * interval_ + 1'000'000);
		furthest_ = std::max(furthest_, horizon_);
		started_ = false;
		silentBefore_ = silentFrames_;

		rate_ = 0;
		const bool audibleRate = tick.rate == 1000 || (tick.slowMotion && tick.rate >= 250 && tick.rate <= 999);
		if (tick.withAudio && tick.pcm && tick.playing && !tick.scrubbing && audibleRate &&
		    tick.position >= tick.clipStart && tick.clipEnd > tick.clipStart && format.sampleRate > 0 &&
		    format.sampleRate <= 192'000 && hasLayout(format)) {
			rate_ = divideRounded(Int128{format.sampleRate} * tick.rate, 1000);
		}
		const Int128 clipLength = Int128{tick.clipEnd.count()} - tick.clipStart.count();
		clipFrames_ = rate_ == 0 ? 0
					 : static_cast<int64_t>(
						   divideRounded(clampTime(clipLength) * format.sampleRate, kSecond));

		// Audio that has all played can only be cut.
		ranOut_ = !end_ || *end_ <= now_;
		if (ranOut_) {
			stretch_.readEnd = stretch_.next;
			silenceDue_ = false;
			lastGain_ = 0.0;
		}
		wasPlaying_ = stretch_.held() > 0;

		exact_ = farFromEnds(now_) && farFromEnds(tick.position.count()) &&
			 farFromEnds(tick.clipStart.count()) && farFromEnds(tick.clipEnd.count()) &&
			 (!end_ || end_ == kMinTime || farFromEnds(*end_));
		const bool same = rate_ != 0 && tick.shown == stretch_.shown && tick.reversed == stretch_.reversed &&
				  format == stretch_.format && rate_ == stretch_.rate &&
				  clipFrames_ == stretch_.clipFrames;
		const double off = same && wasPlaying_ && exact_ ? distance(stretch_.next, *end_) : 0.0;
		mustGoOn_ = wasPlaying_ && same && exact_ && off <= kTolerance - 2.0;
		mustStop_ = !same || off > kTolerance + 2.0;
	}

	void read(int64_t first, int64_t frames)
	{
		require(rate_ != 0 && frames > 0 && first >= 0 && first <= clipFrames_ - frames);
		if (stretch_.held() > 0) {
			require(first == stretch_.readEnd && (started_ || !mustStop_));
			stretch_.readEnd += frames;
			return;
		}

		// Everything of the last stretch was pushed before this one was read.
		require(!started_ && !mustGoOn_);
		started_ = true;
		if (silenceDue_) {
			require(!resamplerChanges() || silentFrames_ >= heldBack(kLeastHeld));
			checkSilenceBetween();
		}
		followStart();
		if (ranOut_ || resamplerChanges()) {
			pieceStart_ = start();
			pieceFrames_ = 0;
		}
		end_ = start();
		stretch_ = {tick_.shown,
			    tick_.reversed,
			    format_,
			    rate_,
			    clipFrames_,
			    std::max(static_cast<int64_t>(divideRounded(fade_ * rate_, kSecond)), int64_t{1}),
			    first,
			    first + frames,
			    0};
		if (exact_) {
			require(distance(first, *end_) <= frameTime(format_.sampleRate) / 2 + 2.0);
		}
	}

	void push(const AudioChunk &chunk) noexcept override
	{
		require(end_ && chunk.time.count() == *end_ && *end_ >= now_);
		require(chunk.frames > 0 && chunk.frames <= AudioTimeline::kMaxChunkFrames);
		require(chunk.sampleRate == stretch_.rate);
		require(chunk.channels == stretch_.format.channels && chunk.layout == stretch_.format.layout);
		for (size_t channel = 0; channel < kMaxPcmChannels; ++channel) {
			require((chunk.planes[channel] != nullptr) == (channel < chunk.channels));
		}

		const bool current = started_ || mustGoOn_;
		if (current && exact_ && chunk.planes[0][0] != 0.0f) {
			// The declared rate is up to half a hertz off, which adds up until the next tick.
			const double drift = static_cast<double>(*end_ - now_) * 0.5 / static_cast<double>(rate_);
			require(distance(stretch_.next, *end_) <=
				kTolerance + frameTime(format_.sampleRate) / 2 + drift + 2.0);
		}
		if (chunk.planes[0][0] == 0.0f) {
			checkSilentFrames(chunk);
		} else {
			checkSound(chunk, current);
		}

		samples_ += int64_t{chunk.frames} * chunk.channels;
		pieceFrames_ += chunk.frames;
		end_ = clampTime(pieceStart_ + divideRounded(pieceFrames_ * kSecond, stretch_.rate));
		checkLibobs(chunk);
		if (silentFrames_ == 0) {
			heardEnd_ = *end_;
			require(!current || heardEnd_ <= horizon_ + oneFrame());
			require(heardEnd_ <= furthest_ + fade_ + 2 * oneFrame());
		}
	}

	void finish()
	{
		if (rate_ == 0) {
			require(!started_ && stretch_.held() == 0);
			checkSilence();
			return;
		}
		const bool playedOut = (started_ || mustGoOn_) && stretch_.next == stretch_.clipFrames;
		if (stretch_.held() > 0) {
			require(started_ || !mustStop_);
			require(*end_ >= horizon_ - oneFrame());
			require(stretch_.held() == std::min(stretch_.fadeFrames, stretch_.clipFrames - stretch_.next));
			return;
		}
		require(!mustGoOn_ || playedOut);
		if (playedOut) {
			checkSilence();
			return;
		}
		// Nothing plays: the next audio is not due yet or its place is not in the clip.
		const Int128 length = Int128{clipFrames_} * kSecond / format_.sampleRate;
		const double slack = frameTime(format_.sampleRate) + 2.0;
		const double afterClip = exact_ ? static_cast<double>(mediaAt(start()) / 1000 - length) : 0.0;
		if (exact_ && afterClip > slack) {
			checkSilence();
		} else if (exact_ && afterClip < -slack) {
			require(start() >= horizon_ - divideUp(kSecond, rate_));
			checkSilenceBetween();
		}
	}

private:
	// Where new audio starts: after what has not played yet, less what libobs loses of it, else
	// at the next tick and a gap away from it.
	Int128 start() const
	{
		if (end_ && *end_ > now_) {
			return resamplerChanges() ? std::max(now_, *end_ - lost()) : *end_;
		}
		const Int128 nextTick = clampTime(now_ + interval_);
		return end_ ? std::max(nextTick, clampTime(*end_ + gap_)) : nextTick;
	}
	// Where the playhead will be, from the clip's start, in thousandths of a nanosecond.
	Int128 mediaAt(Int128 time) const
	{
		return (Int128{tick_.position.count()} - tick_.clipStart.count()) * 1000 + (time - now_) * tick_.rate;
	}
	// How far a frame at a time is from the playhead, in nanoseconds.
	double distance(int64_t frame, Int128 time) const
	{
		const Int128 off = Int128{frame} * kSecond * 1000 - mediaAt(time) * format_.sampleRate;
		return std::abs(static_cast<double>(off)) / 1000.0 / format_.sampleRate;
	}
	static double frameTime(uint32_t sampleRate) { return 1e9 / sampleRate; }
	Int128 oneFrame() const { return divideUp(kSecond, stretch_.rate); }
	// Frames of what is pushed that last as long as some of the resampler's lower rate.
	Int128 heldBack(int64_t frames) const
	{
		return stretch_.rate == outputRate_
			       ? 0
			       : divideUp(frames * stretch_.rate, std::min<Int128>(stretch_.rate, outputRate_));
	}
	Int128 windowFrames() const
	{
		return std::max<Int128>(kMixFrames, divideUp(kMixFrames * stretch_.rate, outputRate_));
	}

	// How long what the resampler loses when it changes lasts.
	Int128 lost() const
	{
		return stretch_.rate == outputRate_
			       ? 0
			       : divideRounded(kHeld * kSecond, std::min<Int128>(stretch_.rate, outputRate_));
	}

	// Frames of another rate can declare the rate of the last ones.
	bool resamplerChanges() const { return rate_ != stretch_.rate || format_.channels != stretch_.format.channels; }

	// What the end of libobs may be off by from here on. New audio after a gap starts afresh,
	// and else each change of rate rounds, and may come too late to go back by all it lost.
	void followStart()
	{
		const Int128 frame = divideUp(kSecond, outputRate_);
		if (ranOut_) {
			mustMove_ = false;
			// With a gap of less, libobs moves the start back onto the last audio.
			const bool apart = gap_ - wander_ >= 70'000'000;
			mustStay_ = libobsKnown_ && apart;
			libobsKnown_ = exact_ && (apart || !end_);
			// The same resampler still holds the end of the last audio, and loses no more.
			wander_ = frame + (resamplerChanges() ? 0 : lost());
		} else if (resamplerChanges()) {
			wander_ += frame + start() - (*end_ - lost());
		}
	}

	void checkLibobs(const AudioChunk &chunk)
	{
		libobs_.push(chunk);
		require(!mustStay_ || !libobs_.moved());
		mustStay_ = false;
		// Slower than any real audio, what is held lasts longer than libobs closes.
		if (!libobsKnown_ || !exact_ || lost() + wander_ >= 70'000'000) {
			libobsKnown_ = false;
			return;
		}
		require(!mustMove_ || libobs_.moved());
		mustMove_ = true;
		// Each chunk rounds down by less than a nanosecond.
		++wander_;
		const Int128 behind = *end_ - libobs_.end();
		require(behind >= -wander_ && behind <= lost() + wander_);
	}

	// Audio that continues the last leaves no silence before it but what the resampler needs.
	void checkSilenceBetween() const
	{
		const Int128 most = resamplerChanges() ? heldBack(kMostHeld) + 1 : 0;
		require(silentFrames_ <= std::max(silentBefore_, most));
	}

	void checkSilence()
	{
		require(!silenceDue_ || silentFrames_ >= windowFrames() + heldBack(kLeastHeld));
		silenceDue_ = false;
	}

	// The steepest step of a fade. Two fades out that fall together are steeper than one, by
	// less than a third.
	double steepest(bool together) const
	{
		return (together ? 1.3 : 1.0) * std::numbers::pi / (2.0 * static_cast<double>(stretch_.fadeFrames)) +
		       1e-6;
	}

	// No fade reaches zero within a frame, so only silence is zero.
	void checkSilentFrames(const AudioChunk &chunk)
	{
		require(stretch_.held() == 0 && lastGain_ <= lastSteepest_);
		for (size_t channel = 0; channel < chunk.channels; ++channel) {
			const std::span<const float> plane{chunk.planes[channel], chunk.frames};
			require(std::ranges::all_of(plane, [](float sample) { return sample == 0.0f; }));
		}
		lastGain_ = 0.0;
		silentFrames_ += chunk.frames;
		require(silentFrames_ <= windowFrames() + heldBack(kMostHeld) + 1);
	}

	void checkSound(const AudioChunk &chunk, bool current)
	{
		require(stretch_.held() >= chunk.frames);
		if (stretch_.pushed == 0) {
			require(lastGain_ <= lastSteepest_);
			lastGain_ = 0.0;
		}
		const double alone = steepest(false);
		const double together = steepest(true);
		for (uint32_t frame = 0; frame < chunk.frames; ++frame) {
			const float gain = chunk.planes[0][frame];
			const int64_t untilClipEnd = stretch_.clipFrames - stretch_.next;
			lastSteepest_ = untilClipEnd <= stretch_.fadeFrames ? together : alone;
			require(gain > 0.0f && gain <= 1.0f && std::abs(gain - lastGain_) <= lastSteepest_);
			const double planned = stretch_.level(stretch_.pushed) * stretch_.level(untilClipEnd - 1);
			require(gain <= planned + 1e-6 && (!current || gain >= planned - 1e-6));
			for (size_t channel = 1; channel < chunk.channels; ++channel) {
				const float expected =
					gain * sampleOf(stretch_.shown, stretch_.reversed, stretch_.next, channel);
				require(std::abs(chunk.planes[channel][frame] - expected) <= 1e-6f * expected);
			}
			lastGain_ = gain;
			++stretch_.next;
			++stretch_.pushed;
		}
		silentFrames_ = 0;
		silentBefore_ = 0;
		silenceDue_ = true;
	}

	Int128 outputRate_;
	Int128 fade_;
	Int128 gap_;

	AudioTick tick_;
	PcmFormat format_;
	Int128 now_ = 0;
	Int128 interval_ = 0;
	Int128 horizon_ = 0;
	Int128 furthest_ = kMinTime;
	// The rate audio has to declare in this tick, zero when it has to be silent.
	Int128 rate_ = 0;
	int64_t clipFrames_ = 0;
	bool ranOut_ = true;
	bool wasPlaying_ = false;
	// False near the ends of the clock, where sums are clamped.
	bool exact_ = true;
	// Neither holds when rounding decides.
	bool mustGoOn_ = false;
	bool mustStop_ = false;
	// Whether the stretch began in this tick.
	bool started_ = false;

	Stretch stretch_;
	Int128 pieceStart_ = 0;
	Int128 pieceFrames_ = 0;
	std::optional<Int128> end_;
	LibobsEnd libobs_;
	// How far the end of libobs may be from where it should.
	Int128 wander_ = 0;
	bool libobsKnown_ = false;
	// Whether libobs has to put the next chunk after the last, or must not.
	bool mustMove_ = false;
	bool mustStay_ = false;
	Int128 heardEnd_ = kMinTime;
	double lastGain_ = 0.0;
	double lastSteepest_ = 0.0;
	bool silenceDue_ = false;
	Int128 silentFrames_ = 0;
	// As many at the start of the tick, or none if anything sounded since.
	Int128 silentBefore_ = 0;
	int64_t samples_ = 0;
};

class NumberedPcm final : public PcmProvider {
public:
	NumberedPcm(PcmFormat format, const AudioTick &tick, Model &model)
		: format_(format),
		  shown_(tick.shown),
		  reversed_(tick.reversed),
		  model_(model)
	{
	}

	PcmFormat format() const noexcept override { return format_; }
	void read(int64_t first, size_t frames, float *const *planes) noexcept override
	{
		model_.read(first, static_cast<int64_t>(frames));
		for (size_t channel = 0; channel < format_.channels; ++channel) {
			for (size_t frame = 0; frame < frames; ++frame) {
				planes[channel][frame] =
					sampleOf(shown_, reversed_, first + static_cast<int64_t>(frame), channel);
			}
		}
	}

private:
	PcmFormat format_;
	uint64_t shown_;
	bool reversed_;
	Model &model_;
};

template<typename T, size_t size> T choose(FuzzInput &input, const std::array<T, size> &values)
{
	return values[input.byte() % size];
}

Nanoseconds readInterval(FuzzInput &input)
{
	constexpr std::array<Nanoseconds, 8> kIntervals{16'666'667ns, 16'683'333ns, 20ms,  33'366'667ns,
							40ms,         8'333'333ns,  250ms, 0ns};
	const Nanoseconds interval = choose(input, kIntervals);
	return interval == 0ns ? Nanoseconds{input.i64()} : interval;
}

int32_t readRate(FuzzInput &input)
{
	constexpr std::array<int32_t, 12> kRates{1000, 500, 250, 249, 333, 999, 1001, 2000, -1000, -500, 750, 0};
	const int32_t rate = choose(input, kRates);
	return rate == 0 ? input.i32() : rate;
}

PcmFormat readFormat(FuzzInput &input)
{
	constexpr std::array<uint32_t, 8> kSampleRates{48'000, 44'100, 96'000, 192'000, 8'000, 32'000, 11'025, 0};
	PcmFormat format;
	format.sampleRate = choose(input, kSampleRates);
	if (format.sampleRate == 0) {
		format.sampleRate = static_cast<uint32_t>(input.below(200'000));
	}
	const uint8_t shape = input.byte();
	format.channels = shape % 10;
	format.layout = shape < 200 ? format.channels : (shape - 200u) / 6;
	return format;
}

AudioTimelineConfig readConfig(FuzzInput &input)
{
	AudioTimelineConfig config;
	constexpr std::array<uint32_t, 4> kOutputRates{48'000, 44'100, 96'000, 0};
	config.outputRate = choose(input, kOutputRates);
	if (config.outputRate == 0) {
		config.outputRate = static_cast<uint32_t>(input.u64());
	}
	if (input.byte() % 4 == 3) {
		config.fade = Nanoseconds{input.i64()};
		config.gap = Nanoseconds{input.i64()};
		config.gapMargin = Nanoseconds{input.i64()};
	}
	return config;
}

// A player as the timeline sees it. A real playhead moves through a clip, or while `loose`
// the values of the tick are whatever the input says.
class Player {
public:
	Player()
	{
		tick_.interval = 16'666'667ns;
		tick_.videoTime = 100s;
		tick_.withAudio = true;
		load(60, 16'666'667ns, 40s);
	}

	void control(FuzzInput &input, uint8_t operation, Nanoseconds audioEnd)
	{
		constexpr std::array<Nanoseconds, 8> kNudges{1ns, 4'999'999ns, 5ms, 5'000'001ns, 6ms, 25ms, 400ms, 0ns};
		constexpr std::array<Nanoseconds, 4> kFrameTimes{16'666'667ns, 33'333'333ns, 1ms, 200ms};
		constexpr std::array<Nanoseconds, 4> kStarts{40s, 0s, -7s, 0s};

		switch (operation) {
		case 0:
			tick_.playing = !tick_.playing;
			playhead_.togglePause();
			break;
		case 1:
			tick_.rate = readRate(input);
			playhead_.setRate(tick_.rate);
			break;
		case 2:
			moveTo(tapeloop::saturatingAdd(playhead_.firstTime(),
						       (playhead_.lastTime() - playhead_.firstTime()) * input.byte() /
							       255));
			break;
		case 3: {
			const uint8_t direction = input.byte();
			const Nanoseconds size = choose(input, kNudges);
			const Nanoseconds nudge = (direction & 1) != 0 ? -size : size;
			if ((direction & 2) != 0) {
				tick_.clipEnd = tapeloop::saturatingAdd(tick_.clipEnd, nudge);
			} else {
				moveTo(tapeloop::saturatingAdd(tick_.position, nudge));
			}
			break;
		}
		case 4:
			tick_.scrubbing = !tick_.scrubbing;
			if (playhead_.scrubbing()) {
				playhead_.releaseScrub(ScrubHolder::Dock, scrubDirection_);
			} else {
				scrubDirection_ = input.flag() ? ScrubDirection::Forward : ScrubDirection::Backward;
				playhead_.holdScrub(ScrubHolder::Dock, scrubDirection_);
			}
			break;
		case 5:
			playhead_.step(input.flag() ? 1 : -1);
			break;
		case 6: {
			const size_t frames = input.byte();
			const Nanoseconds frameTime = choose(input, kFrameTimes);
			const size_t start = input.byte() % kStarts.size();
			load(frames, frameTime, start == 3 ? Nanoseconds{input.i64()} : kStarts[start]);
			break;
		}
		case 7: {
			const uint8_t flags = input.byte();
			tick_.withAudio = (flags & 1) != 0;
			tick_.slowMotion = (flags & 2) != 0;
			hasPcm_ = (flags & 4) != 0;
			tick_.shown += (flags >> 3) & 1;
			backwards_ = (flags & 16) != 0;
			// The other direction, from where the clip is in this one.
			tick_.reversed = tick_.reversed != ((flags & 32) != 0);
			break;
		}
		case 8:
			format_ = readFormat(input);
			break;
		case 9:
			tick_.interval = readInterval(input);
			break;
		case 10:
			// A stall, a repeated tick or a clock that is set back.
			wait(Nanoseconds{(input.byte() - 16) * 1ms});
			break;
		case 11:
			tick_.videoTime = Nanoseconds{input.i64()};
			break;
		case 12:
			// To where the audio ends, give or take a nanosecond.
			wait(tapeloop::saturatingAdd(tapeloop::saturatingSub(audioEnd, tick_.videoTime),
						     Nanoseconds{input.byte() % 3 - 1}));
			break;
		default:
			loose_ = !loose_;
			if (loose_) {
				tick_.position = Nanoseconds{input.i64()};
				tick_.clipStart = Nanoseconds{input.i64()};
				tick_.clipEnd = Nanoseconds{input.i64()};
				tick_.playing = input.flag();
				tick_.scrubbing = input.flag();
			}
			break;
		}
	}

	// The clock and the playhead, up to the next tick.
	void wait(Nanoseconds elapsed)
	{
		tick_.videoTime = tapeloop::saturatingAdd(tick_.videoTime, elapsed);
		playhead_.advance(elapsed);
		if (loose_ && tick_.playing) {
			const Int128 moved = Int128{elapsed.count()} * tick_.rate / 1000;
			tick_.position =
				Nanoseconds{static_cast<int64_t>(clampTime(Int128{tick_.position.count()} + moved))};
		}
	}

	// The provider only lives through the tick, so any later use of it is one of freed memory.
	void tick(AudioTimeline &timeline, Model &model)
	{
		if (!loose_) {
			tick_.position = playhead_.position();
			tick_.clipStart = playhead_.firstTime();
			tick_.clipEnd = playhead_.lastTime();
			tick_.rate = playhead_.rate();
			tick_.playing = playhead_.playing();
			tick_.scrubbing = playhead_.scrubbing();
		}
		AudioTick tick = backwards_ && tick_.rate < 0 ? tapeloop::mirrored(tick_) : tick_;
		const auto pcm = std::make_unique<NumberedPcm>(format_, tick, model);
		tick.pcm = hasPcm_ ? pcm.get() : nullptr;
		model.begin(tick, format_);
		timeline.tick(tick, model);
		model.finish();
	}

	Nanoseconds interval() const { return std::clamp<Nanoseconds>(tick_.interval, 0ns, 1s); }
	// The most samples a tick may push for two intervals of audio.
	int64_t samplesAhead() const { return 2 * interval() / 1ms * format_.sampleRate / 1000 * format_.channels; }

private:
	void load(size_t frames, Nanoseconds frameTime, Nanoseconds start)
	{
		std::vector<Nanoseconds> times(frames);
		for (size_t frame = 0; frame < frames; ++frame) {
			times[frame] = tapeloop::saturatingAdd(start, frameTime * static_cast<int64_t>(frame));
		}
		playhead_.load(std::move(times));
		playhead_.play();
		++tick_.shown;
	}
	void moveTo(Nanoseconds position)
	{
		tick_.position = position;
		playhead_.seek(position);
	}

	Playhead playhead_;
	ScrubDirection scrubDirection_ = ScrubDirection::Forward;
	AudioTick tick_;
	PcmFormat format_{48'000, 2, 2};
	bool hasPcm_ = true;
	// Whether a clip that plays backwards is mirrored, and so heard.
	bool backwards_ = false;
	bool loose_ = false;
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	FuzzInput input(data, size);

	const AudioTimelineConfig config = readConfig(input);
	AudioTimeline timeline(config);
	Model model(config);
	Player player;

	for (int ticks = 0; ticks < kMaxTicks && !input.empty();) {
		// Half of the operations play on for up to eight ticks, the rest change something
		// first.
		const uint8_t operation = input.byte();
		int count = 1;
		if (operation % 2 == 0) {
			count += operation / 2 % 8;
		} else {
			player.control(input, operation / 2 % 14, model.end());
		}
		for (; count > 0; --count, ++ticks) {
			if (model.samples() + player.samplesAhead() > kMaxSamples) {
				return 0;
			}
			player.tick(timeline, model);
			player.wait(player.interval());
		}
	}
	return 0;
}
