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
	// Windows: decode on a D3D11 device of the adapter with this LUID, and keep the
	// pictures on the GPU. Without it, elsewhere, or for a stream that adapter cannot
	// decode, FFmpeg decodes on the CPU. The LUID's HighPart goes in the upper 32 bits
	// and its LowPart in the lower ones.
	std::optional<uint64_t> adapterLuid;
	// Frame threads for decoding without a device, at least one. Encoders write H.264
	// pictures as one slice, so only decoding several pictures at once uses a second
	// core. Each thread past the first delays output by a frame and holds pictures of its
	// own, and every replay has a decoder of its own, hence no more than two. With a
	// device one thread decodes without delay, also a stream the adapter cannot decode.
	int threads = 2;
};

// The FrameDecoder of FFmpeg, for H.264 and HEVC. The configuration given to open() and
// parameter sets inside the packets are both accepted; the parameter sets a packet
// repeats from the configuration are not passed on, until the stream brings others.
//
// Pictures on the CPU stay in FFmpeg's buffers until released. Pictures decoded on the
// GPU are copied out of FFmpeg's fixed pool of surfaces into textures of the decoder's
// own. A released frame leaves its texture for a later picture, and only close() frees
// them, so there are as many as the most frames held at once since the last close(),
// which the planner's budget bounds.
class FFmpegDecoder final : public PictureDecoder {
public:
	explicit FFmpegDecoder(FFmpegDecoderConfig config = {});
	~FFmpegDecoder() override;

	FFmpegDecoder(const FFmpegDecoder &) = delete;
	FFmpegDecoder &operator=(const FFmpegDecoder &) = delete;
	FFmpegDecoder(FFmpegDecoder &&) = delete;
	FFmpegDecoder &operator=(FFmpegDecoder &&) = delete;

	// Unsupported when FFmpeg has no decoder for the codec or cannot open it, and
	// InvalidData for a configuration it rejects. Not every damaged configuration is
	// rejected: H.264's, and HEVC's in Annex B form as OBS writes it, open, and the
	// frames that need them never come out.
	DecodeStatus open(VideoCodec codec, std::span<const uint8_t> config) noexcept override;
	// A packet of no bytes is Ok and gives no frame. So is one of H.264 in Annex B without
	// a slice, unless it has a parameter set the configuration lacks, or has any after the
	// stream brought such a set: FFmpeg takes the sets, and the packet is InvalidData.
	// Without a slice in the form of MP4 it is InvalidData too.
	// InvalidData also when FFmpeg holds frames not yet received and takes no more
	// packets until they are: receive every frame before the next send. Unsupported for
	// pictures of more pixels than 8192x4320, refused before a hardware decoder makes
	// its surfaces for them; receive and flush can return that too. With frame threads
	// what is wrong with a packet is told by a later call, after the frames before it.
	DecodeStatus send(std::span<const uint8_t> data, int64_t pts, int64_t dts) noexcept override;
	// Unsupported for a picture in a format other than 8-bit 4:2:0. A picture decoded on
	// the GPU is cropped at the right and the bottom only, which is all the encoders of
	// a capture crop.
	DecodeStatus receive(DecodedFrame &frame) noexcept override;
	DecodeStatus flush() noexcept override;
	// After a picture refused for its size, whether a call has told of it or not, opens the
	// run again with the configuration given to open(), and so does every later reset until
	// a frame comes out. When that fails, send, receive and flush return why, as open()
	// would have, until a reset or an open succeeds.
	void reset() noexcept override;
	void release(const DecodedFrame &frame) noexcept override;
	void close() noexcept override;

	std::optional<Picture> picture(const DecodedFrame &frame) const noexcept override;
	// Whether a D3D11 device was created for the adapter of the configuration.
	bool hasDevice() const noexcept;
	// How many frame threads decode the run that is open; zero without them.
	int frameThreads() const noexcept;
	size_t heldFrames() const noexcept;
	// The bytes of parameter sets left out of the packets sent so far, those the
	// configuration had already given.
	uint64_t skippedBytes() const noexcept { return skippedBytes_; }

private:
	// Whether the next reset opens the run again, because FFmpeg may not hold the parameter
	// sets of its configuration.
	enum class Reopen {
		No,
		// A picture was refused; a frame that comes out before the reset changes nothing.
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

	// Windows only: a D3D11 device of that adapter, handed to FFmpeg; null on failure,
	// with the reason in refusal, which is None otherwise.
	static std::unique_ptr<Device> createDevice(uint64_t luid, GpuRefusal &refusal) noexcept;
	// Puts a new context for this configuration, on the device there is, in place of the
	// one in use. That one stays when this fails, and the configuration may be its own.
	DecodeStatus openContext(const AVCodec &decoder, std::span<const uint8_t> config) noexcept;
	// Whether chooseFormat refused the size of the pictures in the call to FFmpeg just
	// made, or with frame threads that of the picture whose error it returned; clears that
	// for the next call, and has the next reset open the run again.
	bool refusedSize(int result) noexcept;
	DecodeStatus statusOf(int result) const noexcept;
	// Where the slot of frame is, while the frame is held.
	std::optional<size_t> heldSlot(const DecodedFrame &frame) const noexcept;
	Slot *slotOf(const DecodedFrame &frame) noexcept;
	const Slot *slotOf(const DecodedFrame &frame) const noexcept;
	// A free slot, or a new one; null when memory runs out.
	Slot *takeSlot(uint32_t &index) noexcept;
	DecodeStatus keepPicture(Slot &slot) noexcept;
	void dropSlot(Slot &slot, uint32_t index) noexcept;

	FFmpegDecoderConfig config_;
	std::unique_ptr<Device> device_;
	// Why there is no device.
	GpuRefusal refusal_;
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
