// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace tapeloop::bench {

inline constexpr int kSampleRate = 48'000;
// Where 7.1 has its LFE channel, both in OBS's order and in FFmpeg's.
inline constexpr size_t kLfeChannel = 3;

// Float planar audio that repeats without end, different in each channel and the same on
// every run. A minute is kept: ten of 7.1 would take 922 MB. It holds 2812.5 AAC frames,
// so the frames fall differently in every other pass.
class Signal {
public:
	size_t channels() const noexcept { return channels_.size(); }
	void read(size_t channel, int64_t position, std::span<float> out) const noexcept;

	// What a match sounds like to an encoder: a crowd whose level drifts, speech and a few
	// tones, with only low frequencies in the LFE channel of 7.1.
	static Signal match(size_t channels);
	// Full-band white noise in every channel, which leaves the encoder nothing to save on.
	static Signal whiteNoise(size_t channels);

private:
	explicit Signal(size_t channels);

	std::vector<std::vector<float>> channels_;
};

} // namespace tapeloop::bench
