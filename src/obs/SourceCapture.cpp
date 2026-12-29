// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/SourceCapture.hpp"

#include "core/MediaTime.hpp"
#include "obs/ObsEncoders.hpp"

#include <util/base.h>
#include <util/platform.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <optional>
#include <thread>

namespace tapeloop::obs {
namespace {

// Paths that are not the optimal one work, and say so in the log in plain words.
void warnAboutPath(const char *name, const char *encoder, EncoderPath path, ReadbackReason reason, bool chosen) noexcept
{
	constexpr const char *kCost =
		"Replays work, but this costs CPU time and memory bandwidth: it is not the optimal path";
	if (path == EncoderPath::Software && chosen) {
		blog(LOG_WARNING,
		     "[tapeloop] '%s' is encoded by %s on the CPU, the encoder chosen for replays. Replays work, "
		     "but this costs CPU time: it is not the optimal path",
		     name, encoder);
		return;
	}
	if (path == EncoderPath::Software) {
		blog(LOG_WARNING,
		     "[tapeloop] '%s' is encoded by %s on the CPU because no hardware encoder could take it. "
		     "Replays work, but this costs CPU time: it is not the optimal path",
		     name, encoder);
		return;
	}
	if (path != EncoderPath::Readback) {
		return;
	}
	switch (reason) {
	case ReadbackReason::OtherAdapter:
		blog(LOG_WARNING,
		     "[tapeloop] '%s' is encoded by %s, which runs on another graphics card than the one OBS "
		     "renders on, so every frame is read back through memory for it. %s",
		     name, encoder, kCost);
		break;
	case ReadbackReason::NoTextureInput:
		blog(LOG_WARNING,
		     "[tapeloop] '%s' is encoded by %s, which cannot take OBS's textures, so every frame is read "
		     "back through memory for it. %s",
		     name, encoder, kCost);
		break;
	case ReadbackReason::NoTextures:
		blog(LOG_WARNING,
		     "[tapeloop] '%s' is encoded by %s, but OBS cannot hand it textures with this graphics card or "
		     "renderer, so every frame is read back through memory for it. %s",
		     name, encoder, kCost);
		break;
	case ReadbackReason::None:
		blog(LOG_WARNING,
		     "[tapeloop] '%s' is encoded by %s, which takes every frame read back through memory instead "
		     "of OBS's textures. %s",
		     name, encoder, kCost);
		break;
	}
}

int32_t toInt32(uint32_t value)
{
	return static_cast<int32_t>(std::clamp<uint32_t>(value, 1, std::numeric_limits<int32_t>::max()));
}

// The largest view the capture creates. libobs creates the view's textures at the
// source's size, and loses some memory each time that fails; Direct3D 11 at feature
// level 10 allows 8192.
constexpr uint32_t kMaxViewSize = 8192;

ReplayEncoderParams encoderParams(FrameSize outputSize, const obs_video_info &video)
{
	ReplayEncoderParams params;
	params.width = outputSize.width;
	params.height = outputSize.height;
	params.frameDuration = {toInt32(video.fps_den), toInt32(video.fps_num)};
	return params;
}

Nanoseconds bufferFrameDuration(const ReplayEncoderParams &params)
{
	return Nanoseconds{std::max<int64_t>(rescale(1, params.frameDuration, kNanosecondTimebase), 1)};
}

// A buffer can take a new byte budget but not a new length or frame duration.
bool canReuse(const SourceBufferConfig &existing, const SourceBufferConfig &wanted)
{
	return existing.window == wanted.window && existing.frameDuration == wanted.frameDuration;
}

// Whether this thread has the graphics context entered. A view that fails is told by the
// context it leaves entered, which one entered before would hide; and letting go of a view
// takes a lock that the graphics thread can hold while it waits for the context.
bool insideGraphics(const char *name)
{
	if (!gs_get_context()) {
		return false;
	}
	blog(LOG_WARNING, "[tapeloop] Not capturing '%s' yet: the thread that starts it is inside OBS's graphics",
	     name);
	return true;
}

} // namespace

SourceCapture::~SourceCapture()
{
	stop();
}

StartResult SourceCapture::start(obs_source_t *source, const CaptureSettings &settings, bool keepBuffer)
{
	if (output_) {
		return StartResult::AlreadyRunning;
	}

	const char *name = obs_source_get_name(source);
	if (insideGraphics(name)) {
		return StartResult::InsideGraphics;
	}
	obs_video_info video = {};
	if (!obs_get_video_info(&video)) {
		blog(LOG_WARNING, "[tapeloop] OBS has no video, not capturing '%s'", name);
		tearDown();
		return StartResult::ViewFailed;
	}
	const FrameSize sourceSize{obs_source_get_width(source), obs_source_get_height(source)};
	if (sourceSize.width == 0 || sourceSize.height == 0) {
		blog(LOG_INFO, "[tapeloop] '%s' has no size yet; showing it and waiting for a picture", name);
		hold(source);
		return StartResult::NoSourceSize;
	}
	if (tooLarge(sourceSize)) {
		blog(LOG_WARNING, "[tapeloop] '%s' is %ux%u, larger than the %u pixels a capture allows", name,
		     sourceSize.width, sourceSize.height, kMaxViewSize);
		tearDown();
		return StartResult::SourceTooLarge;
	}

	const uint32_t height = targetHeight(settings.resolution, {video.base_width, video.base_height},
					     {video.output_width, video.output_height});
	const std::optional<FrameSize> outputSize = replayOutputSize(sourceSize, height);
	if (!outputSize) {
		blog(LOG_WARNING, "[tapeloop] '%s' is %ux%u, too small to encode at height %u", name, sourceSize.width,
		     sourceSize.height, height);
		tearDown();
		return StartResult::NoOutputSize;
	}

	try {
		const std::vector<EncoderInfo> candidates =
			settings.candidates.empty()
				? replayEncoderCandidates(registeredVideoEncoders(), renderAdapterVendor(),
							  settings.encoderPreferences)
				: settings.candidates;
		if (candidates.empty()) {
			blog(LOG_WARNING, "[tapeloop] No encoder can capture '%s'", name);
			tearDown();
			return StartResult::NoEncoder;
		}

		const ReplayEncoderParams params = encoderParams(*outputSize, video);

		SourceBufferConfig bufferConfig;
		bufferConfig.window = settings.bufferLength;
		// For the first candidate; the one that starts sets the budget for its own codec.
		bufferConfig.maxBytes =
			replayByteBudget(replayBitrateKbps(params, candidates.front().codec), settings.bufferLength);
		bufferConfig.frameDuration = bufferFrameDuration(params);
		// A start that fails leaves the buffer as it was: a new one replaces it only on
		// success, and an existing one is emptied by the output once the encoder runs.
		const bool reuse = buffer_ && canReuse(bufferConfig_, bufferConfig);
		std::unique_ptr<SourceBuffer> replacement;
		if (!reuse) {
			replacement = std::make_unique<SourceBuffer>(bufferConfig);
		}
		target_ = std::make_shared<CaptureTarget>();
		target_->buffer = reuse ? buffer_.get() : replacement.get();
		target_->clearOnStart = reuse && !keepBuffer;

		hold(source);
		// Again: the source's own code has run since.
		if (insideGraphics(name)) {
			target_.reset();
			return StartResult::InsideGraphics;
		}
		if (settings.admitView &&
		    !settings.admitView({sourceSize, *outputSize, candidates.front().passTexture})) {
			target_.reset();
			return StartResult::ViewRefused;
		}
		video.base_width = sourceSize.width;
		video.base_height = sourceSize.height;
		video.output_width = outputSize->width;
		video.output_height = outputSize->height;
		video.output_format = VIDEO_FORMAT_NV12;
		video.gpu_conversion = true;
		video_t *mix = obs_view_add2(view_, &video);
		if (!mix) {
			// OBS 32.x returns with the context entered when the textures of a view
			// fail (fixed in 33.0 by obs-studio #13375), and the graphics thread waits
			// for it from then on. It may wait with the lock obs_view_remove takes, so
			// the context goes back before the view comes down.
			if (gs_get_context()) {
				gs_leave_context();
				blog(LOG_WARNING,
				     "[tapeloop] Could not create a view of '%s' at %ux%u. OBS left its graphics "
				     "locked and Tapeloop unlocked them; the memory the view had taken stays lost "
				     "until OBS closes",
				     name, outputSize->width, outputSize->height);
			} else {
				blog(LOG_WARNING, "[tapeloop] Could not create a view of '%s' at %ux%u", name,
				     outputSize->width, outputSize->height);
			}
			tearDown();
			return StartResult::ViewFailed;
		}

		const std::string label = std::string("tapeloop: ") + name;
		output_ = createCaptureOutput(label.c_str(), target_);
		for (const EncoderInfo &candidate : candidates) {
			obs_data_t *encoderSettings = createEncoderSettings(buildReplaySettings(candidate, params));
			obs_encoder_t *encoder =
				obs_video_encoder_create(candidate.id.c_str(), label.c_str(), encoderSettings, nullptr);
			obs_data_release(encoderSettings);
			if (!encoder) {
				continue;
			}

			obs_encoder_set_video(encoder, mix);
			obs_output_set_video_encoder(output_, encoder);
			if (obs_output_start(output_)) {
				encoder_ = encoder;
				// Set before anything that throws, because stop() reads it. An encoder that
				// failed at once is off the mix already, so what it takes counts as well.
				const bool textures = obs_encoder_video_tex_active(encoder, VIDEO_FORMAT_NV12);
				rawFrames_ = !candidate.passTexture || !textures || video_output_active(mix);
				if (!reuse) {
					buffer_ = std::move(replacement);
				}
				encoderNeed_ = replayByteBudget(replayBitrateKbps(params, candidate.codec),
								settings.bufferLength);
				bufferConfig.maxBytes = encoderNeed_;
				keptNeedUntil_ = Nanoseconds{0};
				// A kept buffer still holds what the previous encoder wrote at its own
				// bitrate, which a smaller budget would cut short; the larger one stays
				// until that has gone, a whole length from now.
				if (reuse && keepBuffer && buffer_->byteBudget() > encoderNeed_) {
					bufferConfig.maxBytes = buffer_->byteBudget();
					keptNeedUntil_ = Nanoseconds{static_cast<int64_t>(os_gettime_ns())} +
							 settings.bufferLength;
				}
				buffer_->setByteBudget(bufferConfig.maxBytes);
				byteNeed_ = bufferConfig.maxBytes;
				bufferConfig_ = bufferConfig;
				encoderLeft_ = false;
				source_ = obs_source_get_weak_source(source);
				sourceSize_ = sourceSize;
				outputSize_ = *outputSize;
				encoderId_ = candidate.id;
				const Vendor renderVendor = renderAdapterVendor();
				encoderPath_ = encoderPathOf(candidate, renderVendor, textures);
				readbackReason_ = readbackReasonOf(candidate, renderVendor, textures);
				blog(LOG_INFO, "[tapeloop] Capturing '%s' at %ux%u with %s", name, outputSize->width,
				     outputSize->height, candidate.id.c_str());
				const std::string &chosen = settings.encoderPreferences.chosen;
				chosenEncoder_ = !chosen.empty() && candidate.id == chosen;
				warnAboutPath(name, candidate.id.c_str(), encoderPath_, readbackReason_,
					      chosenEncoder_);
				choiceSkipped_ = !chosen.empty() && !chosenEncoder_;
				// A choice OBS does not offer, as one of a plugin gone or of a card
				// turned off, is not among the candidates at all.
				const bool tried =
					std::any_of(candidates.begin(), candidates.end(),
						    [&](const EncoderInfo &info) { return info.id == chosen; });
				if (choiceSkipped_ && tried) {
					blog(LOG_WARNING,
					     "[tapeloop] %s, the encoder chosen for replays, could not start for '%s', "
					     "which %s encodes instead, the next encoder in the automatic order",
					     chosen.c_str(), name, candidate.id.c_str());
				} else if (choiceSkipped_) {
					blog(LOG_WARNING,
					     "[tapeloop] %s, the encoder chosen for replays, is not available, so %s "
					     "encodes '%s' instead, the next encoder in the automatic order",
					     chosen.c_str(), candidate.id.c_str(), name);
				}
				return StartResult::Started;
			}

			const char *error = obs_output_get_last_error(output_);
			blog(LOG_INFO, "[tapeloop] %s could not encode '%s'%s%s", candidate.id.c_str(), name,
			     error ? ": " : "", error ? error : "");
			obs_output_set_video_encoder(output_, nullptr);
			obs_encoder_release(encoder);
		}
		blog(LOG_WARNING, "[tapeloop] No encoder could start for '%s'", name);
		tearDown();
		return StartResult::NoEncoder;
	} catch (...) {
		blog(LOG_ERROR, "[tapeloop] Out of memory while starting the capture of '%s'", name);
		stop();
		return StartResult::Error;
	}
}

bool SourceCapture::tooLarge(FrameSize size) noexcept
{
	return size.width > kMaxViewSize || size.height > kMaxViewSize;
}

void SourceCapture::hold(obs_source_t *source)
{
	if (output_) {
		return;
	}
	if (!view_) {
		view_ = obs_view_create();
	}
	// The manager retries every second; the view changes only when the source does.
	OBSSourceAutoRelease shown = obs_view_get_source(view_, 0);
	if (shown != source) {
		obs_view_set_source(view_, 0, source);
	}
}

void SourceCapture::stop()
{
	askToStop();
	finishStop(stopDeadlines());
}

void SourceCapture::askToStop()
{
	if (output_) {
		obs_output_stop(output_);
	}
}

SourceCapture::StopDeadlines SourceCapture::stopDeadlines() noexcept
{
	const auto now = std::chrono::steady_clock::now();
	return {.failedTextures = now + kFailedTextureStopTimeout, .others = now + stopTimeout_};
}

void SourceCapture::finishStop(const StopDeadlines &deadlines)
{
	if (output_) {
		// Encoders stop on a libobs thread. Until they have, the view's mix must stay. One
		// that failed on raw frames is taken off them by the thread that encodes, which goes
		// on using the encoder and the mix after the output has ended. One that failed on
		// textures never goes inactive, and waiting for it would always run out of time.
		while (obs_output_active(output_) || (rawFrames_ && obs_encoder_active(encoder_))) {
			// Asked each time, as an encoder can also fail while it is stopped.
			const bool failedTextures = !rawFrames_ && target_->encoderFailed;
			if (std::chrono::steady_clock::now() >=
			    (failedTextures ? deadlines.failedTextures : deadlines.others)) {
				leaveEncoder();
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
	}
	if (output_ && !rawFrames_ && target_->encoderFailed) {
		std::this_thread::sleep_until(target_->encoderFailedAt + kFailedTextureViewTime);
	}
	tearDown();
}

// After an encoder error libobs can wait on itself for good, on a thread that holds the
// encoder's lock. Releasing the output would wait for that thread, and removing the view
// would free the mix under it. The view's own lock is only held briefly, to draw and to mix
// audio, and a reference to the source kept there would hold up the next scene collection.
void SourceCapture::leaveEncoder()
{
	const OBSSourceAutoRelease source = obs_weak_source_get_source(source_);
	const char *name = source ? obs_source_get_name(source) : obs_output_get_name(output_);
	blog(LOG_WARNING,
	     "[tapeloop] The encoder of '%s' (%s) never stopped and was left as it is. Captured replays are not "
	     "affected and the source can be buffered again, but only restarting OBS frees that encoder. If OBS does "
	     "not close by itself, end it by hand",
	     name, encoderId_.c_str());
	obs_view_set_source(view_, 0, nullptr);
	leaveCaptureOutput(output_, encoder_, view_);
	output_ = nullptr;
	encoder_ = nullptr;
	view_ = nullptr;
	encoderLeft_ = true;
}

void SourceCapture::tearDown()
{
	if (output_) {
		obs_output_release(output_);
		output_ = nullptr;
	}
	if (encoder_) {
		obs_encoder_release(encoder_);
		encoder_ = nullptr;
	}
	if (view_) {
		obs_view_remove(view_);
		obs_view_destroy(view_);
		view_ = nullptr;
	}
	target_.reset();
	source_ = nullptr;
	encoderId_.clear();
	encoderPath_ = EncoderPath::Texture;
	readbackReason_ = ReadbackReason::None;
	rawFrames_ = false;
	byteNeed_ = 0;
	encoderNeed_ = 0;
	keptNeedUntil_ = Nanoseconds{0};
	chosenEncoder_ = false;
	choiceSkipped_ = false;
	outputSize_ = {};
}

bool SourceCapture::sourceSizeMatches() const
{
	OBSSourceAutoRelease source = obs_weak_source_get_source(source_);
	if (!source) {
		return true;
	}
	return obs_source_get_width(source) == sourceSize_.width && obs_source_get_height(source) == sourceSize_.height;
}

size_t SourceCapture::estimateByteNeed(obs_source_t *source, const CaptureSettings &settings)
{
	obs_video_info video = {};
	if (!obs_get_video_info(&video)) {
		return 0;
	}
	FrameSize sourceSize{obs_source_get_width(source), obs_source_get_height(source)};
	if (sourceSize.width == 0 || sourceSize.height == 0) {
		sourceSize = {video.base_width, video.base_height};
	}
	if (sourceSize.width == 0 || sourceSize.height == 0 || tooLarge(sourceSize)) {
		return 0;
	}
	const uint32_t height = targetHeight(settings.resolution, {video.base_width, video.base_height},
					     {video.output_width, video.output_height});
	const std::optional<FrameSize> outputSize = replayOutputSize(sourceSize, height);
	const std::vector<EncoderInfo> candidates =
		settings.candidates.empty() ? replayEncoderCandidates(registeredVideoEncoders(), renderAdapterVendor(),
								      settings.encoderPreferences)
					    : settings.candidates;
	if (!outputSize || candidates.empty()) {
		return 0;
	}
	return replayByteBudget(replayBitrateKbps(encoderParams(*outputSize, video), candidates.front().codec),
				settings.bufferLength);
}

void SourceCapture::limitBytes(size_t bytes)
{
	if (buffer_ && byteNeed_ != 0) {
		buffer_->setByteBudget(std::min(bytes, byteNeed_));
	}
}

void SourceCapture::settleByteNeed(Nanoseconds now) noexcept
{
	if (keptNeedUntil_ != Nanoseconds{0} && now >= keptNeedUntil_) {
		byteNeed_ = encoderNeed_;
		keptNeedUntil_ = Nanoseconds{0};
	}
}

const SourceBuffer *SourceCapture::keepableBuffer() const
{
	obs_video_info video = {};
	if (!buffer_ || buffer_->stats().gopCount == 0 || !obs_get_video_info(&video)) {
		return nullptr;
	}
	const bool sameRate = bufferConfig_.frameDuration == bufferFrameDuration(encoderParams(outputSize_, video));
	return sameRate ? buffer_.get() : nullptr;
}

bool SourceCapture::bufferOutOfWindow(Nanoseconds now) const
{
	if (!buffer_) {
		return false;
	}
	const SourceBufferStats held = buffer_->stats();
	return held.gopCount != 0 && saturatingAdd(held.newestTime, buffer_->window()) <= now;
}

void SourceCapture::expireBuffer(Nanoseconds now)
{
	if (buffer_) {
		buffer_->expire(now);
	}
}

CaptureStats SourceCapture::stats() const
{
	CaptureStats stats;
	if (output_) {
		stats.state = target_->failed || !obs_output_active(output_) ? CaptureState::Failed
									     : CaptureState::Running;
		stats.encoderFailed = target_->encoderFailed;
	} else if (view_) {
		stats.state = CaptureState::Waiting;
	} else if (encoderLeft_) {
		stats.state = CaptureState::Failed;
	}
	stats.encoderId = encoderId_;
	stats.encoderPath = encoderPath_;
	stats.readbackReason = readbackReason_;
	stats.chosenEncoder = chosenEncoder_;
	stats.choiceSkipped = choiceSkipped_;
	stats.outputSize = outputSize_;
	if (buffer_) {
		stats.buffer = buffer_->stats();
		stats.bufferedDuration = stats.buffer.newestTime - stats.buffer.oldestTime;
	}
	return stats;
}

} // namespace tapeloop::obs
