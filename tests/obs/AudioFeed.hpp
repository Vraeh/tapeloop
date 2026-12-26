// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/CapturedAudio.hpp"
#include "core/MediaTime.hpp"

#include <obs.hpp>
#include <util/platform.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace tapeloop::test {

// Gives a source audio as a thread of its own would: packets of 10 ms in the format of the
// mix, each stamped where the one before ends.
class AudioFeed {
public:
	// libobs takes a stamp within 2 s of its clock for one of that clock. The first is by
	// default far enough ahead that no tick reaches the audio in the time a busy machine
	// takes to deliver it, with room for a second and a half of packets.
	explicit AudioFeed(obs_source_t *source, AudioFormat format = {48000, 2, 2},
			   Nanoseconds ahead = std::chrono::milliseconds(400))
		: source_(source),
		  format_(format),
		  stamp_(os_gettime_ns() + static_cast<uint64_t>(ahead.count())),
		  samples_(format.sampleRate / 100)
	{
	}

	uint32_t frames() const noexcept { return static_cast<uint32_t>(samples_.size()); }
	uint64_t stamp() const noexcept { return stamp_; }
	void setStamp(uint64_t stamp) noexcept { stamp_ = stamp; }
	// Of the next packets, the same on every channel.
	std::span<float> samples() noexcept { return samples_; }

	void push(int packets = 1) noexcept
	{
		for (int i = 0; i < packets; ++i) {
			output(frames());
			stamp_ += static_cast<uint64_t>(framesToTime(frames(), format_.sampleRate).count());
		}
	}
	// Only once the source has had audio: until then libobs has no buffers for it, and hands
	// memcpy the null pointers even with nothing to copy.
	void pushEmpty() noexcept { output(0); }

private:
	void output(uint32_t frames) noexcept
	{
		obs_source_audio audio = {};
		for (uint32_t channel = 0; channel < format_.channels; ++channel) {
			audio.data[channel] = reinterpret_cast<const uint8_t *>(samples_.data());
		}
		audio.frames = frames;
		audio.speakers = static_cast<speaker_layout>(format_.layout);
		audio.format = AUDIO_FORMAT_FLOAT_PLANAR;
		audio.samples_per_sec = format_.sampleRate;
		audio.timestamp = stamp_;
		obs_source_output_audio(source_, &audio);
	}

	obs_source_t *source_;
	AudioFormat format_;
	uint64_t stamp_;
	std::vector<float> samples_;
};

} // namespace tapeloop::test
