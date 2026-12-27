// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioEncoder.hpp"
#include "core/AudioRun.hpp"
#include "core/CapturedAudio.hpp"
#include "core/MediaTime.hpp"

#include <cstdint>
#include <memory>
#include <span>

struct AVCodecContext;
struct AVFrame;
struct AVPacket;

namespace tapeloop::decode {

// The AudioEncoder of FFmpeg's own AAC encoder, for AAC-LC at replayAudioBitrateKbps(). It
// takes every layout of OBS, with the planes in OBS's order, and a decoder gives them back in
// that order. FFmpeg cannot reuse an encoder, so every start() opens one.
class AacEncoder final : public AudioEncoder {
public:
	AacEncoder();
	~AacEncoder() override;

	AacEncoder(const AacEncoder &) = delete;
	AacEncoder &operator=(const AacEncoder &) = delete;
	AacEncoder(AacEncoder &&) = delete;
	AacEncoder &operator=(AacEncoder &&) = delete;

	// Unsupported for a format that is not valid(), and for a rate AAC does not have; it has
	// both of those OBS offers.
	AudioEncodeStatus start(const AudioFormat &format, Nanoseconds time) noexcept override;
	std::shared_ptr<const AudioRun> run() const noexcept override { return run_; }
	// Failed too for samples that are not finite. FFmpeg may find them a call later, or only
	// in finish(). Finite ones can be of any size: far over full scale they are cut down.
	AudioEncodeStatus encode(std::span<const float *const> planes, uint32_t frames,
				 AudioPacketSink &sink) noexcept override;
	AudioEncodeStatus finish(AudioPacketSink &sink) noexcept override;

private:
	struct ContextDeleter {
		void operator()(AVCodecContext *context) const noexcept;
	};
	struct PacketDeleter {
		void operator()(AVPacket *packet) const noexcept;
	};
	struct FrameDeleter {
		void operator()(AVFrame *frame) const noexcept;
	};

	AudioEncodeStatus open(const AudioFormat &format, Nanoseconds time) noexcept;
	// Gives FFmpeg a frame, or null after the last one, and the sink the packets that come
	// out.
	AudioEncodeStatus send(const AVFrame *frame, AudioPacketSink &sink) noexcept;
	// Sends the samples in frame_, as a frame that starts where the last one ended.
	AudioEncodeStatus sendFilled(AudioPacketSink &sink) noexcept;
	void close() noexcept;

	std::shared_ptr<const AudioRun> run_;
	// These are there as long as a run is open.
	std::unique_ptr<AVCodecContext, ContextDeleter> context_;
	std::unique_ptr<AVPacket, PacketDeleter> packet_;
	// Where the samples wait until there are enough for a packet, and how many do.
	std::unique_ptr<AVFrame, FrameDeleter> frame_;
	uint32_t filled_ = 0;
	// The samples of the run that FFmpeg has.
	int64_t sent_ = 0;
};

} // namespace tapeloop::decode
