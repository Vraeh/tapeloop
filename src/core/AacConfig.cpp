// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AacConfig.hpp"

#include <algorithm>

namespace tapeloop {

namespace {

// In the order of their samplingFrequencyIndex.
constexpr std::array<uint32_t, 13> kSampleRates{96000, 88200, 64000, 48000, 44100, 32000, 24000,
						22050, 16000, 12000, 11025, 8000,  7350};

} // namespace

std::optional<std::array<uint8_t, 5>> aacLcConfig(const AudioFormat &format) noexcept
{
	const auto rateIndex = static_cast<uint32_t>(
		std::find(kSampleRates.begin(), kSampleRates.end(), format.sampleRate) - kSampleRates.begin());
	if (!format.valid() || rateIndex == kSampleRates.size()) {
		return std::nullopt;
	}
	constexpr uint32_t kAacLc = 2;
	// The channelConfiguration is the number of channels, except that 7 is 7.1.
	const uint32_t channels = format.channels == 8 ? 7 : format.channels;
	// 5 bits, 4 and 4. The three left say 1024 samples, no core coder and no extension.
	const uint32_t bits = kAacLc << 11 | rateIndex << 7 | channels << 3;
	// The sync word 0x2b7 in 11 bits, the 5 of SBR and a zero, which says it is absent.
	return std::array<uint8_t, 5>{static_cast<uint8_t>(bits >> 8), static_cast<uint8_t>(bits & 0xff), 0x56, 0xe5,
				      0x00};
}

} // namespace tapeloop
