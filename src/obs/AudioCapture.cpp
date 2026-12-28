// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/AudioCapture.hpp"

#include "core/CapturedAudio.hpp"
#include "core/MediaTime.hpp"
#include "core/RawAudioRing.hpp"

#include <util/base.h>
#include <util/platform.h>

#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <span>
#include <utility>

namespace tapeloop::obs {
namespace {

Nanoseconds obsClock() noexcept
{
	return Nanoseconds(static_cast<int64_t>(os_gettime_ns()));
}

const char *describe(AudioEncodeStatus status) noexcept
{
	switch (status) {
	case AudioEncodeStatus::Ok:
		return "no error";
	case AudioEncodeStatus::Unsupported:
		return "format not supported";
	case AudioEncodeStatus::OutOfMemory:
		return "out of memory";
	case AudioEncodeStatus::Failed:
		return "encoding error";
	}
	return "unknown";
}

} // namespace

AudioFormat mixFormat() noexcept
{
	obs_audio_info info{};
	if (!obs_get_audio_info(&info)) {
		return {};
	}
	return {info.samples_per_sec, get_audio_channels(info.speakers), static_cast<uint32_t>(info.speakers)};
}

void captureAudio(void *ring, obs_source_t *source, const audio_data *audio, bool) noexcept
{
	CapturedAudio packet;
	// Before anything else: with the packet already in the source's buffer, each tick of
	// libobs's own audio thread moves its start on.
	packet.bufferStart = Nanoseconds(static_cast<int64_t>(obs_source_get_audio_timestamp(source)));
	packet.arrival = Nanoseconds(static_cast<int64_t>(os_gettime_ns()));
	packet.syncOffset = Nanoseconds(obs_source_get_sync_offset(source));
	packet.frames = audio->frames;
	packet.rawTime = audio->timestamp;
	// Whether the source is muted does not matter here: the samples are whole either way.
	const uint8_t *const *planes = std::data(audio->data);
	static_cast<RawAudioRing *>(ring)->push(packet, std::span(planes, MAX_AV_PLANES));
}

void AudioCapture::follow(obs_source_t *source) noexcept
{
	if (!buffersRunning_ && thread_ && thread_->settled()) {
		logLosses();
	}
	// One removed can still be found while something holds it.
	if (source && obs_source_removed(source)) {
		source = nullptr;
	}
	if (!source || !isOn(source)) {
		leave();
		if (!source || !attach(source)) {
			return;
		}
	}
	if (buffersRunning_ && !sourceLogged_) {
		blog(LOG_INFO, "[tapeloop] Capturing the audio of '%s' for the replays", obs_source_get_name(source));
		sourceLogged_ = true;
	}
}

void AudioCapture::setBuffersRunning(bool running) noexcept
{
	if (running == buffersRunning_) {
		return;
	}
	buffersRunning_ = running;
	if (running) {
		// Before the thread counts any of this run. What it has not counted yet of the last
		// one is logged with this one's.
		if (!thread_ || thread_->settled()) {
			logLosses();
		}
		sourceLogged_ = false;
		failureLogged_ = false;
		lostBefore_ = lostPackets();
	} else {
		lostInRun_ = lostInRun_.value_or(0) + lostPackets() - lostBefore_;
	}
	if (thread_) {
		thread_->setOn(running, obsClock());
	}
}

void AudioCapture::logLosses() noexcept
{
	if (!lostInRun_) {
		return;
	}
	const uint64_t packets = *lostInRun_;
	lostInRun_.reset();
	if (packets != 0) {
		blog(LOG_WARNING, "[tapeloop] The replay audio has gaps: %llu packets of it were dropped",
		     static_cast<unsigned long long>(packets));
	}
	const AudioFeedStats stats = feedStats().value_or(AudioFeedStats{});
	const uint64_t failures = stats.encoderFailures - logged_.encoderFailures;
	const uint64_t refused = stats.refused - logged_.refused;
	const uint64_t frames = stats.framesLeftOut - logged_.framesLeftOut;
	logged_ = stats;
	if (!thread_) {
		return;
	}
	const Nanoseconds leftOut = framesToTime(frames, thread_->captured().format().sampleRate);
	const double seconds = std::chrono::duration<double>(leftOut).count();
	if (failures != 0 || refused != 0) {
		blog(LOG_WARNING,
		     "[tapeloop] %.1f s of the replay audio could not be kept: the encoder failed %llu times (%s), "
		     "and %llu parts could not be stored",
		     seconds, static_cast<unsigned long long>(failures),
		     describe(failures != 0 ? stats.lastFailure : AudioEncodeStatus::Ok),
		     static_cast<unsigned long long>(refused));
	} else if (frames != 0 && packets == 0) {
		// Dropped packets leave out frames too, which their own line has.
		blog(LOG_WARNING,
		     "[tapeloop] %.1f s of the replay audio could not be kept: the source sends it with too many gaps",
		     seconds);
	}
}

AudioCounts AudioCapture::stop() noexcept
{
	leave();
	if (thread_) {
		// Before the log, which has all of the run then.
		thread_->stop();
	}
	setBuffersRunning(false);
	logLosses();
	const AudioCounts last = counts();
	thread_.reset();
	logged_ = {};
	return last;
}

std::optional<AudioIntakeStats> AudioCapture::stats() const noexcept
{
	if (!thread_) {
		return std::nullopt;
	}
	return thread_->stats();
}

std::optional<AudioFeedStats> AudioCapture::feedStats() const noexcept
{
	if (!thread_) {
		return std::nullopt;
	}
	return thread_->feedStats();
}

AudioCounts AudioCapture::counts() const noexcept
{
	const AudioFeedStats fed = feedStats().value_or(AudioFeedStats{});
	// What an encoder still held when it failed is in no other count.
	return {.kept = fed.packets,
		.dropped = lostPackets(),
		.leftOut = fed.framesLeftOut + fed.refused + fed.encoderFailures};
}

bool AudioCapture::isOn(const obs_source_t *source) const noexcept
{
	if (!attachment_) {
		return false;
	}
	// Once the source is destroyed another can have its address.
	const std::lock_guard lock(attachment_->mutex);
	return attachment_->source == source;
}

bool AudioCapture::attach(obs_source_t *source) noexcept
{
	std::shared_ptr<Attachment> attachment;
	try {
		attachment = std::make_shared<Attachment>();
		if (!thread_) {
			// The ring refuses a format that is not valid(). The mix keeps the one it has:
			// OBS sets it before it loads its plugins, and changes it only by restarting.
			thread_ = std::make_unique<AudioThread>(mixFormat(), encoders_(), kept_);
			thread_->setOn(buffersRunning_, obsClock());
		}
	} catch (const std::exception &error) {
		if (buffersRunning_ && !failureLogged_) {
			blog(LOG_WARNING, "[tapeloop] Could not start capturing the audio of '%s' for the replays: %s",
			     obs_source_get_name(source), error.what());
			failureLogged_ = true;
		}
		return false;
	}

	attachment->source = source;
	attachment->self = attachment;
	signal_handler_connect(obs_source_get_signal_handler(source), "destroy", handleDestroy, attachment.get());
	attachment_ = std::move(attachment);
	source_ = obs_source_get_weak_source(source);
	sourceLogged_ = false;
	thread_->captured().startSource();
	obs_source_add_audio_capture_callback(source, captureAudio, &thread_->captured());
	return true;
}

void AudioCapture::leave() noexcept
{
	if (!attachment_) {
		return;
	}
	{
		// Without a reference left the source can still be running its callbacks. libobs
		// keeps it and its mutexes until its destroy signal comes back, which needs this
		// lock.
		const std::lock_guard lock(attachment_->mutex);
		if (attachment_->source) {
			obs_source_remove_audio_capture_callback(attachment_->source, captureAudio,
								 &thread_->captured());
		}
	}
	// With a reference held the signal cannot come. Without one it is on its way or has come,
	// and the attachment is left to it.
	if (const OBSSourceAutoRelease source = obs_weak_source_get_source(source_)) {
		signal_handler_disconnect(obs_source_get_signal_handler(source), "destroy", handleDestroy,
					  attachment_.get());
		attachment_->self.reset();
	}
	attachment_.reset();
	source_ = nullptr;
}

uint64_t AudioCapture::lostPackets() const noexcept
{
	return thread_ ? thread_->stats().losses.total() : 0;
}

void AudioCapture::handleDestroy(void *data, calldata_t *) noexcept
{
	auto *attachment = static_cast<Attachment *>(data);
	// Goes after the lock does, and may be the last to hold the attachment.
	const std::shared_ptr<Attachment> self = std::move(attachment->self);
	const std::lock_guard lock(attachment->mutex);
	attachment->source = nullptr;
}

} // namespace tapeloop::obs
