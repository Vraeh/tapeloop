// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "decode/AacEncoder.hpp"
#include "decode/FFmpegHeaders.hpp"

#include "core/EncoderPolicy.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/samplefmt.h>
}

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <new>
#include <span>

namespace tapeloop::decode {

namespace {

// How loud a sample can be when it gets to FFmpeg, 24 dB over full scale. FFmpeg codes a frame
// again and again until it fits in the largest packet AAC allows, and noise a million times over
// full scale never does.
constexpr float kLoudestSample = 16.0f;

// Samples that are not finite stay as they are, for FFmpeg to refuse.
float bounded(float sample) noexcept
{
	return std::isfinite(sample) ? std::clamp(sample, -kLoudestSample, kLoudestSample) : sample;
}

AudioEncodeStatus statusOf(int result) noexcept
{
	return result == AVERROR(ENOMEM) ? AudioEncodeStatus::OutOfMemory : AudioEncodeStatus::Failed;
}

// The layout to encode one of OBS's as, whose channels are in the same order. AAC has no
// number for 2.1 or 4.1, so they go as its layouts of three and five full channels, as OBS
// encodes 2.1. FFmpeg could describe them in the configuration instead, but it would code
// the LFE of 2.1 as one, which keeps nothing above some 280 Hz, and that of 4.1 as a side
// channel.
AVChannelLayout layoutToEncode(uint32_t layout) noexcept
{
	switch (layout) {
	case 1:
		return AV_CHANNEL_LAYOUT_MONO;
	case 2:
		return AV_CHANNEL_LAYOUT_STEREO;
	case 3: // 2.1
		return AV_CHANNEL_LAYOUT_SURROUND;
	case 4:
		return AV_CHANNEL_LAYOUT_4POINT0;
	case 5: // 4.1
		return AV_CHANNEL_LAYOUT_5POINT0_BACK;
	case 6:
		return AV_CHANNEL_LAYOUT_5POINT1_BACK;
	case 8:
		return AV_CHANNEL_LAYOUT_7POINT1;
	default:
		return {};
	}
}

} // namespace

void AacEncoder::ContextDeleter::operator()(AVCodecContext *context) const noexcept
{
	avcodec_free_context(&context);
}

void AacEncoder::PacketDeleter::operator()(AVPacket *packet) const noexcept
{
	av_packet_free(&packet);
}

void AacEncoder::FrameDeleter::operator()(AVFrame *frame) const noexcept
{
	av_frame_free(&frame);
}

AacEncoder::AacEncoder() = default;
AacEncoder::~AacEncoder() = default;

AudioEncodeStatus AacEncoder::start(const AudioFormat &format, Nanoseconds time) noexcept
{
	close();
	if (!format.valid()) {
		return AudioEncodeStatus::Unsupported;
	}
	const AudioEncodeStatus status = open(format, time);
	if (status != AudioEncodeStatus::Ok) {
		close();
	}
	return status;
}

AudioEncodeStatus AacEncoder::open(const AudioFormat &format, Nanoseconds time) noexcept
{
	// By name, because the first encoder of AAC-LC FFmpeg has need not be this one.
	const AVCodec *codec = avcodec_find_encoder_by_name("aac");
	if (codec == nullptr) {
		return AudioEncodeStatus::Unsupported;
	}
	context_.reset(avcodec_alloc_context3(codec));
	packet_.reset(av_packet_alloc());
	frame_.reset(av_frame_alloc());
	if (!context_ || !packet_ || !frame_) {
		return AudioEncodeStatus::OutOfMemory;
	}
	const auto sampleRate = static_cast<int>(format.sampleRate);
	context_->sample_fmt = AV_SAMPLE_FMT_FLTP;
	context_->sample_rate = sampleRate;
	context_->ch_layout = layoutToEncode(format.layout);
	context_->time_base = {1, sampleRate};
	context_->bit_rate = replayAudioBitrateKbps(format.channels) * 1000;
	// Asks for the AudioSpecificConfig in extradata.
	context_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
	// Keeps a line with the average quantizer at the end of every run off stderr. What FFmpeg
	// has to say at warning or above still gets there.
	context_->log_level_offset = AV_LOG_VERBOSE - AV_LOG_INFO;
	int result = avcodec_open2(context_.get(), codec, nullptr);
	if (result == AVERROR(EINVAL)) {
		// The rate is all FFmpeg can have against the format.
		return AudioEncodeStatus::Unsupported;
	}
	if (result < 0) {
		return statusOf(result);
	}

	frame_->format = context_->sample_fmt;
	frame_->sample_rate = sampleRate;
	frame_->ch_layout = context_->ch_layout;
	frame_->nb_samples = context_->frame_size;
	result = av_frame_get_buffer(frame_.get(), 0);
	if (result < 0) {
		return statusOf(result);
	}

	const std::span<const uint8_t> config(context_->extradata, static_cast<size_t>(context_->extradata_size));
	try {
		run_ = std::make_shared<const AudioRun>(
			AudioRun{AudioCodec::AacLc, format, {config.begin(), config.end()}, time});
	} catch (const std::bad_alloc &) {
		return AudioEncodeStatus::OutOfMemory;
	}
	return AudioEncodeStatus::Ok;
}

AudioEncodeStatus AacEncoder::encode(std::span<const float *const> planes, uint32_t frames,
				     AudioPacketSink &sink) noexcept
{
	if (!run_ || planes.size() != run_->format.channels) {
		close();
		return AudioEncodeStatus::Failed;
	}
	const auto frameSize = static_cast<uint32_t>(context_->frame_size);
	uint32_t taken = 0;
	while (taken < frames) {
		// An encoder may keep the buffers of a frame it was sent.
		if (const int result = av_frame_make_writable(frame_.get()); result < 0) {
			close();
			return statusOf(result);
		}
		const uint32_t count = std::min(frames - taken, frameSize - filled_);
		for (size_t i = 0; i < planes.size(); ++i) {
			const std::span<const float> from = std::span(planes[i], frames).subspan(taken, count);
			// NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): FFmpeg declares the planes of every format as bytes.
			const std::span<float> to(reinterpret_cast<float *>(frame_->data[i]), frameSize);
			std::ranges::transform(from, to.subspan(filled_).begin(), bounded);
		}
		taken += count;
		filled_ += count;
		if (filled_ == frameSize) {
			const AudioEncodeStatus status = sendFilled(sink);
			if (status != AudioEncodeStatus::Ok) {
				close();
				return status;
			}
		}
	}
	return AudioEncodeStatus::Ok;
}

AudioEncodeStatus AacEncoder::finish(AudioPacketSink &sink) noexcept
{
	if (!run_) {
		return AudioEncodeStatus::Failed;
	}
	AudioEncodeStatus status = AudioEncodeStatus::Ok;
	if (filled_ > 0) {
		// The last frame of a run may be short, and FFmpeg says so in its last packet.
		frame_->nb_samples = static_cast<int>(filled_);
		status = sendFilled(sink);
	}
	if (status == AudioEncodeStatus::Ok) {
		status = send(nullptr, sink);
	}
	close();
	return status;
}

AudioEncodeStatus AacEncoder::sendFilled(AudioPacketSink &sink) noexcept
{
	frame_->pts = sent_;
	sent_ += filled_;
	filled_ = 0;
	return send(frame_.get(), sink);
}

AudioEncodeStatus AacEncoder::send(const AVFrame *frame, AudioPacketSink &sink) noexcept
{
	int result = avcodec_send_frame(context_.get(), frame);
	if (result < 0) {
		return statusOf(result);
	}
	while ((result = avcodec_receive_packet(context_.get(), packet_.get())) >= 0) {
		// FFmpeg counts the priming in: the first packet is that many samples before zero.
		sink.take({{packet_->data, static_cast<size_t>(packet_->size)},
			   run_->timeOf(packet_->pts),
			   static_cast<uint32_t>(packet_->duration),
			   packet_->pts < 0});
	}
	return result == AVERROR(EAGAIN) || result == AVERROR_EOF ? AudioEncodeStatus::Ok : statusOf(result);
}

void AacEncoder::close() noexcept
{
	run_.reset();
	context_.reset();
	packet_.reset();
	frame_.reset();
	filled_ = 0;
	sent_ = 0;
}

} // namespace tapeloop::decode
