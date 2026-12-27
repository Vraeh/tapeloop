// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/FrameDecoder.hpp"
#include "core/ParameterSets.hpp"
#include "decode/Picture.hpp"
#include "decode/PictureDecoder.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

struct AVBufferPool;
struct AVCodec;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;

namespace tapeloop::decode {

struct FFmpegDecoderConfig {
	// Windows only: decode on this adapter and keep the pictures on the GPU. Without
	// it, or for a stream the adapter cannot decode, FFmpeg decodes on the CPU. The
	// LUID's HighPart goes in the upper 32 bits.
	std::optional<uint64_t> adapterLuid;
	// Frame threads for decoding without a device, at least one, as zero lets FFmpeg
	// choose. Encoders write H.264 pictures as one slice, so only decoding several
	// pictures at once uses a second core. Each thread past the first delays output
	// by a frame and holds pictures of its own, and every replay has a decoder of its
	// own, hence no more than two.
	int threads = 2;
};

// Pictures on the CPU stay in FFmpeg's buffers until released. Pictures decoded on the
// GPU are copied out of FFmpeg's fixed pool of surfaces into textures of the decoder's
// own, which later pictures of the same size reuse and close() frees.
class FFmpegDecoder final : public PictureDecoder {
public:
	explicit FFmpegDecoder(FFmpegDecoderConfig config = {});
	~FFmpegDecoder() override;

	FFmpegDecoder(const FFmpegDecoder &) = delete;
	FFmpegDecoder &operator=(const FFmpegDecoder &) = delete;
	FFmpegDecoder(FFmpegDecoder &&) = delete;
	FFmpegDecoder &operator=(FFmpegDecoder &&) = delete;

	// Not every damaged configuration is rejected here: some open, and the frames
	// that need them never come out.
	DecodeStatus open(VideoCodec codec, std::span<const uint8_t> config) noexcept override;
	// Receive every frame before the next send: FFmpeg takes no more packets while it
	// holds frames, and this then gives InvalidData. Unsupported for pictures of more
	// pixels than 8192x4320, refused before a hardware decoder makes its surfaces for
	// them; receive and flush can return that too. With frame threads what is wrong
	// with a packet is told by a later call, after the frames before it.
	DecodeStatus send(std::span<const uint8_t> data, int64_t pts, int64_t dts) noexcept override;
	// Unsupported for a picture in a format other than 8-bit 4:2:0. A picture decoded
	// on the GPU is cropped at the right and the bottom only, which is all the
	// encoders of a capture crop.
	DecodeStatus receive(DecodedFrame &frame) noexcept override;
	DecodeStatus flush() noexcept override;
	// After a picture refused for its size, opens the run again, since FFmpeg may not
	// hold the parameter sets of its configuration. When that fails, send, receive
	// and flush return why.
	void reset() noexcept override;
	void release(const DecodedFrame &frame) noexcept override;
	void close() noexcept override;

	std::optional<Picture> picture(const DecodedFrame &frame) const noexcept override;
	bool hasDevice() const noexcept;
	// Zero without frame threads or an open run.
	int frameThreads() const noexcept;
	size_t heldFrames() const noexcept;
	// Parameter sets left out of the packets, as the configuration had already given
	// them.
	uint64_t skippedBytes() const noexcept { return skippedBytes_; }

private:
	// Whether the next reset opens the run again.
	enum class Reopen {
		No,
		// A picture was refused.
		Yes,
		// The last reset did, and no frame has come out yet to show it worked.
		UntilFrame,
	};

	struct Slot;
	struct Device;
	struct ContextDeleter {
		void operator()(AVCodecContext *context) const noexcept;
	};
	struct PacketDeleter {
		void operator()(AVPacket *packet) const noexcept;
	};
	struct FrameDeleter {
		void operator()(AVFrame *frame) const noexcept;
	};
	struct PoolDeleter {
		void operator()(AVBufferPool *pool) const noexcept;
	};

	// Windows only. Null on failure.
	static std::unique_ptr<Device> createDevice(uint64_t luid) noexcept;
	// The context in use stays when this fails, and the configuration may be its own.
	DecodeStatus openContext(const AVCodec &decoder, std::span<const uint8_t> config) noexcept;
	// Whether chooseFormat refused the size of the pictures, in the call just made
	// or, with frame threads, in the earlier one whose error it returned. Clears that
	// for the next call.
	bool refusedSize(int result) noexcept;
	DecodeStatus statusOf(int result) const noexcept;
	std::optional<size_t> heldSlot(const DecodedFrame &frame) const noexcept;
	Slot *slotOf(const DecodedFrame &frame) noexcept;
	const Slot *slotOf(const DecodedFrame &frame) const noexcept;
	// Null when memory runs out.
	Slot *takeSlot(uint32_t &index) noexcept;
	DecodeStatus keepPicture(Slot &slot) noexcept;
	void dropSlot(Slot &slot, uint32_t index) noexcept;

	FFmpegDecoderConfig config_;
	std::unique_ptr<Device> device_;
	std::unique_ptr<AVCodecContext, ContextDeleter> context_;
	std::unique_ptr<AVPacket, PacketDeleter> packet_;
	std::unique_ptr<AVFrame, FrameDeleter> received_;
	std::unique_ptr<AVBufferPool, PoolDeleter> packetPool_;
	size_t packetBufferSize_ = 0;
	KnownParameterSets knownSets_;
	uint64_t skippedBytes_ = 0;
	// Set by chooseFormat, through the context's opaque pointer, on FFmpeg's threads.
	std::atomic<bool> sizeRefused_ = false;
	Reopen reopen_ = Reopen::No;
	// Not Ok when the last reset had to open the run again and could not.
	DecodeStatus reopened_ = DecodeStatus::Ok;
	std::vector<Slot> slots_;
	std::vector<uint32_t> freeSlots_;
};

} // namespace tapeloop::decode
