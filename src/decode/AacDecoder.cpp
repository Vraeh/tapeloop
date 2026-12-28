// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "decode/AacDecoder.hpp"
#include "decode/FFmpegHeaders.hpp"

#include "core/AacConfig.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>
}

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <utility>

namespace tapeloop::decode {

namespace {

constexpr uint32_t kPacketSamples = 1024;
// The most a packet of AAC may have, for each channel: 6144 bits.
constexpr size_t kMaxChannelBytes = 768;
constexpr size_t kMaxChannels = 8;

struct ContextDeleter {
	void operator()(AVCodecContext *context) const noexcept { avcodec_free_context(&context); }
};
struct PacketDeleter {
	void operator()(AVPacket *packet) const noexcept { av_packet_free(&packet); }
};
struct FrameDeleter {
	void operator()(AVFrame *frame) const noexcept { av_frame_free(&frame); }
};

AudioDecodeStatus statusOf(int result) noexcept
{
	return result == AVERROR(ENOMEM) ? AudioDecodeStatus::OutOfMemory : AudioDecodeStatus::InvalidData;
}

const float *floatPlane(const AVFrame &frame, size_t channel) noexcept
{
	// NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): FFmpeg declares the planes of every format as bytes.
	return reinterpret_cast<const float *>(frame.data[channel]);
}

// A decoder of FFmpeg's, for packets that follow each other in a run.
class RunDecoder {
public:
	// In place of the one that was open. The format is one aacLcConfig has a configuration
	// for, and this is it.
	AudioDecodeStatus open(const AudioFormat &format, std::span<const uint8_t> config) noexcept;
	bool isOpen() const noexcept { return context_ != nullptr; }

	// Once it is Ok, planes() has the samples of this packet until the next call.
	AudioDecodeStatus decode(std::span<const uint8_t> data) noexcept;
	std::span<const float *const> planes() const noexcept { return std::span(planes_).first(channels_); }

private:
	// Whether the frame is what the configuration says and all its samples are finite. A
	// packet can say otherwise of itself, and can be made to overflow the decoder's filters.
	bool frameIsSound() const noexcept;

	std::unique_ptr<AVCodecContext, ContextDeleter> context_;
	std::unique_ptr<AVPacket, PacketDeleter> packet_;
	std::unique_ptr<AVFrame, FrameDeleter> frame_;
	// For a second frame in a packet, which none of ours has.
	std::unique_ptr<AVFrame, FrameDeleter> extra_;
	size_t channels_ = 0;
	int sampleRate_ = 0;
	AVChannelLayout layout_{};
	std::array<const float *, kMaxChannels> planes_{};
};

AudioDecodeStatus RunDecoder::open(const AudioFormat &format, std::span<const uint8_t> config) noexcept
{
	context_.reset();
	// By name, because FFmpeg's other decoder of AAC gives out integers.
	const AVCodec *codec = avcodec_find_decoder_by_name("aac");
	if (codec == nullptr) {
		return AudioDecodeStatus::Unsupported;
	}
	std::unique_ptr<AVCodecContext, ContextDeleter> context(avcodec_alloc_context3(codec));
	packet_.reset(av_packet_alloc());
	frame_.reset(av_frame_alloc());
	extra_.reset(av_frame_alloc());
	if (!context || !packet_ || !frame_ || !extra_) {
		return AudioDecodeStatus::OutOfMemory;
	}
	// libavcodec frees the extradata with the context and may read past its end.
	context->extradata = static_cast<uint8_t *>(av_mallocz(config.size() + AV_INPUT_BUFFER_PADDING_SIZE));
	if (context->extradata == nullptr) {
		return AudioDecodeStatus::OutOfMemory;
	}
	std::memcpy(context->extradata, config.data(), config.size());
	context->extradata_size = static_cast<int>(config.size());
	// Refuses a packet with a reserved bit set instead of decoding it all the same.
	context->err_recognition |= AV_EF_BITSTREAM;
	const int result = avcodec_open2(context.get(), codec, nullptr);
	if (result < 0) {
		return statusOf(result);
	}
	channels_ = format.channels;
	sampleRate_ = static_cast<int>(format.sampleRate);
	layout_ = context->ch_layout;
	context_ = std::move(context);
	return AudioDecodeStatus::Ok;
}

AudioDecodeStatus RunDecoder::decode(std::span<const uint8_t> data) noexcept
{
	// FFmpeg takes a packet without data for the end of the stream.
	const size_t maxSize = kMaxChannelBytes * channels_;
	if (data.empty() || data.size() > maxSize) {
		return AudioDecodeStatus::InvalidData;
	}
	// Room for the largest packet, whatever the size of this one, and zeros after it.
	int result = av_new_packet(packet_.get(), static_cast<int>(maxSize));
	if (result < 0) {
		return statusOf(result);
	}
	std::memcpy(packet_->data, data.data(), data.size());
	av_shrink_packet(packet_.get(), static_cast<int>(data.size()));

	result = avcodec_send_packet(context_.get(), packet_.get());
	av_packet_unref(packet_.get());
	if (result >= 0) {
		result = avcodec_receive_frame(context_.get(), frame_.get());
	}
	if (result < 0) {
		return statusOf(result);
	}
	result = avcodec_receive_frame(context_.get(), extra_.get());
	if (result != AVERROR(EAGAIN)) {
		return statusOf(result);
	}
	if (!frameIsSound()) {
		return AudioDecodeStatus::InvalidData;
	}
	for (size_t i = 0; i < channels_; ++i) {
		planes_[i] = floatPlane(*frame_, i);
	}
	return AudioDecodeStatus::Ok;
}

bool RunDecoder::frameIsSound() const noexcept
{
	const AVFrame &frame = *frame_;
	if (frame.format != AV_SAMPLE_FMT_FLTP || frame.nb_samples != static_cast<int>(kPacketSamples) ||
	    frame.sample_rate != sampleRate_ || av_channel_layout_compare(&frame.ch_layout, &layout_) != 0) {
		return false;
	}
	for (size_t i = 0; i < channels_; ++i) {
		const std::span samples(floatPlane(frame, i), kPacketSamples);
		if (!std::ranges::all_of(samples, [](float sample) { return std::isfinite(sample); })) {
			return false;
		}
	}
	return true;
}

} // namespace

AudioDecodeStatus AacDecoder::decode(const AudioSlice &slice, DecodedAudioSink &sink) noexcept
{
	if (slice.empty()) {
		return AudioDecodeStatus::Ok;
	}
	const AudioRun *run = slice.run();
	if (run == nullptr || run->codec != AudioCodec::AacLc) {
		return AudioDecodeStatus::Unsupported;
	}
	const auto config = aacLcConfig(run->format);
	if (!config || !std::ranges::equal(run->config, *config)) {
		return AudioDecodeStatus::Unsupported;
	}

	RunDecoder decoder;
	bool heard = false;
	for (const EncodedAudioPacket &packet : slice.packets) {
		// Pre-roll after a packet that was heard does not go on from it: another run starts,
		// or packets are missing.
		if (!decoder.isOpen() || (packet.preroll && heard)) {
			const AudioDecodeStatus status = decoder.open(run->format, *config);
			if (status != AudioDecodeStatus::Ok) {
				return status;
			}
		}
		heard = !packet.preroll;
		if (packet.samples == 0 || packet.samples > kPacketSamples) {
			return AudioDecodeStatus::InvalidData;
		}
		const AudioDecodeStatus status = decoder.decode(packet.data);
		if (status != AudioDecodeStatus::Ok) {
			return status;
		}
		if (heard) {
			sink.take({packet.time, packet.samples, run->format, decoder.planes()});
		}
	}
	return AudioDecodeStatus::Ok;
}

} // namespace tapeloop::decode
