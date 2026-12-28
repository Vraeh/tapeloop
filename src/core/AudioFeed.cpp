// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioFeed.hpp"

#include <algorithm>
#include <exception>
#include <memory>
#include <span>

namespace tapeloop {
namespace {

// What goes to the encoder at once. A packet of 10 ms fits at any rate up to 96 kHz.
constexpr uint32_t kPieceFrames = 1024;

} // namespace

AudioFeed::AudioFeed(AudioFormat format, AudioEncoder &encoder, AudioRing &ring)
	: intake_(format),
	  encoder_(encoder),
	  ring_(ring),
	  samples_(size_t{format.channels} * kPieceFrames)
{
	for (uint32_t channel = 0; channel < format.channels; ++channel) {
		planes_[channel] = &samples_[size_t{channel} * kPieceFrames];
	}
}

void AudioFeed::setOn(bool on, Nanoseconds now) noexcept
{
	std::lock_guard lock(changesMutex_);
	if (on == lastSet_) {
		return;
	}
	lastSet_ = on;
	if (changeCount_ == changes_.size()) {
		// Without the last one, the one before it already says what is wanted now.
		--changeCount_;
		return;
	}
	changes_[changeCount_++] = {now, on};
}

std::optional<AudioFeed::Change> AudioFeed::nextChange(Nanoseconds until) noexcept
{
	std::lock_guard lock(changesMutex_);
	if (changeCount_ == 0 || changes_.front().time > until) {
		return std::nullopt;
	}
	const Change change = changes_.front();
	std::copy(changes_.begin() + 1, changes_.end(), changes_.begin());
	--changeCount_;
	return change;
}

void AudioFeed::applyChanges(Nanoseconds until) noexcept
{
	while (const std::optional<Change> change = nextChange(until)) {
		finishRun(change->time);
		on_ = change->on;
		if (on_) {
			onSince_ = change->time;
			runsPaidUntil_ = Nanoseconds::min();
			retryAt_ = Nanoseconds::min();
		}
	}
}

Nanoseconds AudioFeed::lastChange() noexcept
{
	std::lock_guard lock(changesMutex_);
	return changeCount_ == 0 ? Nanoseconds::min() : changes_[changeCount_ - 1].time;
}

void AudioFeed::drain(Nanoseconds now) noexcept
{
	// A change that comes while the ring is emptied waits for the next time: packets from
	// before it can still be in there.
	const Nanoseconds last = lastChange();
	intake_.drain(this);
	// A source that has stopped sending brings no packet to see these changes with.
	applyChanges(last);
	const bool idle = saturatingSub(now, lastAudio_) >= kAudioRunIdle;
	if (idle) {
		finishRun(now);
	}
	ring_.expectMore(on_ && !idle && now >= retryAt_);
}

AudioFeedStats AudioFeed::stats() const noexcept
{
	AudioFeedStats stats;
	stats.runs = runs_.load(std::memory_order_relaxed);
	stats.packets = packets_.load(std::memory_order_relaxed);
	stats.refused = refused_.load(std::memory_order_relaxed);
	stats.encoderFailures = encoderFailures_.load(std::memory_order_relaxed);
	stats.lastFailure = lastFailure_.load(std::memory_order_relaxed);
	stats.framesLeftOut = framesLeftOut_.load(std::memory_order_relaxed);
	return stats;
}

void AudioFeed::take(const TimedAudio &audio, const RawAudioPacket &packet) noexcept
{
	const Nanoseconds arrival = packet.captured.arrival;
	applyChanges(arrival);
	// One from before the feed was switched on can come out after a drain that saw it.
	if (!on_ || arrival < onSince_) {
		return;
	}
	lastAudio_ = arrival;
	if (audio.discontinuity || packet.samplesLost) {
		finishRun(arrival);
	}
	if (packet.samplesLost || (!keeping_ && !startRun(audio.time, arrival))) {
		leaveOut(audio.time, audio.frames);
		return;
	}
	encode(audio.frames, arrival);
}

void AudioFeed::take(const EncodedAudioPacket &packet) noexcept
{
	if (!keeping_) {
		return;
	}
	try {
		keeping_ = ring_.push(packet);
	} catch (const std::exception &) {
		keeping_ = false;
	}
	if (!keeping_) {
		refused_.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	heardUntil_ = saturatingAdd(packet.time, framesToTime(packet.samples, captured().format().sampleRate));
	packets_.fetch_add(1, std::memory_order_relaxed);
}

bool AudioFeed::startRun(Nanoseconds time, Nanoseconds arrival) noexcept
{
	const Nanoseconds paid = std::max(runsPaidUntil_, arrival);
	if (arrival < retryAt_ || saturatingSub(paid, arrival) > (kAudioRunBurst - 1) * kAudioRunInterval) {
		return false;
	}
	runsPaidUntil_ = saturatingAdd(paid, kAudioRunInterval);

	const AudioEncodeStatus status = encoder_.start(captured().format(), time);
	if (status != AudioEncodeStatus::Ok) {
		encoderFailed(status, arrival);
		return false;
	}
	try {
		ring_.startRun(encoder_.run());
	} catch (const std::exception &) {
		refused_.fetch_add(1, std::memory_order_relaxed);
		return false;
	}
	keeping_ = true;
	runs_.fetch_add(1, std::memory_order_relaxed);
	return true;
}

void AudioFeed::finishRun(Nanoseconds arrival) noexcept
{
	if (!keeping_) {
		return;
	}
	const AudioEncodeStatus status = encoder_.finish(*this);
	if (status != AudioEncodeStatus::Ok) {
		encoderFailed(status, arrival);
	}
	keeping_ = false;
}

void AudioFeed::encode(uint32_t frames, Nanoseconds arrival) noexcept
{
	const uint32_t channels = captured().format().channels;
	uint32_t given = 0;
	while (keeping_ && given < frames) {
		const uint32_t count = std::min(kPieceFrames, frames - given);
		for (uint32_t channel = 0; channel < channels; ++channel) {
			captured().copySamples(channel, given,
					       std::span(samples_).subspan(size_t{channel} * kPieceFrames, count));
		}
		const AudioEncodeStatus status = encoder_.encode({planes_.data(), channels}, count, *this);
		if (status != AudioEncodeStatus::Ok) {
			encoderFailed(status, arrival);
			break;
		}
		given += count;
	}
	framesLeftOut_.fetch_add(frames - given, std::memory_order_relaxed);
}

void AudioFeed::leaveOut(Nanoseconds time, uint32_t frames) noexcept
{
	framesLeftOut_.fetch_add(frames, std::memory_order_relaxed);
	if (time >= heardUntil_) {
		return;
	}
	// The program plays this audio in place of what the ring holds from here on, which a run
	// takes away even if none of its packets ever come.
	try {
		ring_.startRun(
			std::make_shared<const AudioRun>(AudioRun{AudioCodec::AacLc, captured().format(), {}, time}));
		heardUntil_ = time;
	} catch (const std::exception &) {
		refused_.fetch_add(1, std::memory_order_relaxed);
	}
}

void AudioFeed::encoderFailed(AudioEncodeStatus status, Nanoseconds arrival) noexcept
{
	keeping_ = false;
	retryAt_ = saturatingAdd(arrival, kAudioEncoderRetry);
	lastFailure_.store(status, std::memory_order_relaxed);
	encoderFailures_.fetch_add(1, std::memory_order_relaxed);
}

} // namespace tapeloop
