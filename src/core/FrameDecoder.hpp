// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/Gop.hpp"

#include <cstdint>
#include <span>

namespace tapeloop {

// A decoder sits in front of C libraries and device drivers, so failures are values,
// never exceptions.
enum class DecodeStatus {
	Ok,
	NeedMore,
	Drained,
	Unsupported,
	InvalidData,
	OutOfMemory,
	// The decoder has to be opened again.
	DeviceLost,
	// From DecodePlanner::frameAt() on an empty clip.
	NoFrame,
};

// Owned by the decoder that made it, and valid until release() or close(), also across
// open() for another run.
struct DecodedFrame {
	uint64_t id = 0;
	int64_t pts = 0;
	// On the shared clock. Filled in by the planner, not the decoder.
	Nanoseconds time{0};
	size_t bytes = 0;
};

// Packets go in decode order, from a keyframe after open() or reset(); frames come out in
// presentation order. Each replay has its own decoder, used from one thread. Replacing
// FFmpeg replaces only the implementations of this interface.
class FrameDecoder {
public:
	FrameDecoder() = default;
	virtual ~FrameDecoder() = default;

	FrameDecoder(const FrameDecoder &) = delete;
	FrameDecoder &operator=(const FrameDecoder &) = delete;
	FrameDecoder(FrameDecoder &&) = delete;
	FrameDecoder &operator=(FrameDecoder &&) = delete;

	// The configuration is empty when the stream carries it. Frames already received
	// stay valid.
	virtual DecodeStatus open(VideoCodec codec, std::span<const uint8_t> config) noexcept = 0;
	// The data is only borrowed for the call.
	virtual DecodeStatus send(std::span<const uint8_t> data, int64_t pts, int64_t dts) noexcept = 0;
	virtual DecodeStatus receive(DecodedFrame &frame) noexcept = 0;
	// The next packet needs a reset() first.
	virtual DecodeStatus flush() noexcept = 0;
	// Frames already received stay valid.
	virtual void reset() noexcept = 0;
	virtual void release(const DecodedFrame &frame) noexcept = 0;
	// Releases every frame it still holds.
	virtual void close() noexcept = 0;
};

} // namespace tapeloop
