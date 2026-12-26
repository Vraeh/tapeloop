// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/AudioCapture.hpp"

#include "core/CapturedAudio.hpp"
#include "core/MediaTime.hpp"
#include "core/RawAudioRing.hpp"

#include <util/base.h>
#include <util/platform.h>

#include <cstdint>
#include <exception>
#include <span>

namespace tapeloop::obs {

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
	// One removed can still be found while something holds it.
	if (source && obs_source_removed(source)) {
		source = nullptr;
	}
	// Once the source is destroyed another can have its address.
	if (source && !destroyed_ && obs_weak_source_references_source(source_, source)) {
		return;
	}
	if (!leave() || !source) {
		return;
	}

	const char *name = obs_source_get_name(source);
	try {
		if (!thread_) {
			// The ring refuses a format that is not valid().
			thread_ = std::make_unique<AudioThread>(mixFormat());
		}
	} catch (const std::exception &error) {
		if (!failureLogged_) {
			blog(LOG_WARNING, "[tapeloop] Could not start capturing the audio of '%s' for the replays: %s",
			     name, error.what());
		}
		failureLogged_ = true;
		return;
	}

	source_ = obs_source_get_weak_source(source);
	destroyed_ = false;
	thread_->ring().startSource();
	signal_handler_connect(obs_source_get_signal_handler(source), "destroy", handleDestroy, &destroyed_);
	obs_source_add_audio_capture_callback(source, captureAudio, &thread_->ring());
	blog(LOG_INFO, "[tapeloop] Capturing the audio of '%s' for the replays", name);
}

void AudioCapture::stop() noexcept
{
	while (!leave()) {
		os_sleep_ms(1);
	}
	thread_.reset();
	failureLogged_ = false;
}

std::optional<AudioIntakeStats> AudioCapture::stats() const noexcept
{
	if (!thread_) {
		return std::nullopt;
	}
	return thread_->stats();
}

// Takes the callback off the source. False while the source is on its way out: its last
// reference is gone, so nothing can be asked of it, but its callback can still run until
// libobs says that it is destroyed.
bool AudioCapture::leave() noexcept
{
	if (!source_) {
		return true;
	}
	if (!destroyed_) {
		OBSSourceAutoRelease source = obs_weak_source_get_source(source_);
		if (!source) {
			return false;
		}
		signal_handler_disconnect(obs_source_get_signal_handler(source), "destroy", handleDestroy, &destroyed_);
		obs_source_remove_audio_capture_callback(source, captureAudio, &thread_->ring());
	}
	source_ = nullptr;
	return true;
}

void AudioCapture::handleDestroy(void *data, calldata_t *) noexcept
{
	*static_cast<std::atomic<bool> *>(data) = true;
}

} // namespace tapeloop::obs
