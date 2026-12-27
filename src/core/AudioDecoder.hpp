// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioSlice.hpp"
#include "core/CapturedAudio.hpp"
#include "core/MediaTime.hpp"

#include <cstdint>
#include <span>

namespace tapeloop {

enum class AudioDecodeStatus {
	Ok,
	Unsupported,
	InvalidData,
	OutOfMemory,
};

// The samples are borrowed for the call that receives them.
struct DecodedAudio {
	// Of the first sample, on the OBS clock.
	Nanoseconds time{0};
	uint32_t frames = 0;
	AudioFormat format;
	// In OBS's channel order. The samples are finite, but those of a damaged packet can be far
	// above full scale.
	std::span<const float *const> planes;
};

class DecodedAudioSink {
public:
	DecodedAudioSink() = default;
	virtual ~DecodedAudioSink() = default;

	DecodedAudioSink(const DecodedAudioSink &) = delete;
	DecodedAudioSink &operator=(const DecodedAudioSink &) = delete;
	DecodedAudioSink(DecodedAudioSink &&) = delete;
	DecodedAudioSink &operator=(DecodedAudioSink &&) = delete;

	virtual void take(const DecodedAudio &audio) noexcept = 0;
};

// Used from one thread.
class AudioDecoder {
public:
	AudioDecoder() = default;
	virtual ~AudioDecoder() = default;

	AudioDecoder(const AudioDecoder &) = delete;
	AudioDecoder &operator=(const AudioDecoder &) = delete;
	AudioDecoder(AudioDecoder &&) = delete;
	AudioDecoder &operator=(AudioDecoder &&) = delete;

	// The sink gets the packets that are heard one by one and whole, so the first can start
	// before the span of the slice and the last end after it. After a failure it has those
	// before the packet that failed.
	virtual AudioDecodeStatus decode(const AudioSlice &slice, DecodedAudioSink &sink) noexcept = 0;
};

} // namespace tapeloop
