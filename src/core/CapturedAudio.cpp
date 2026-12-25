// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/CapturedAudio.hpp"

#include <limits>
#include <utility>

namespace tapeloop {

uint32_t layoutChannels(uint32_t layout) noexcept
{
	switch (layout) {
	case 1: // Mono
	case 2: // Stereo
	case 3: // 2.1
	case 4: // 4.0
	case 5: // 4.1
	case 6: // 5.1
	case 8: // 7.1
		return layout;
	default:
		return 0;
	}
}

bool AudioFormat::valid() const noexcept
{
	return sampleRate != 0 && std::in_range<int32_t>(sampleRate) && channels != 0 &&
	       channels == layoutChannels(layout);
}

bool CapturedAudio::valid() const noexcept
{
	return format.valid() && frames != 0 && arrival >= Nanoseconds{0};
}

Nanoseconds framesToTime(uint64_t frames, uint32_t sampleRate) noexcept
{
	constexpr uint64_t kPerSecond = 1'000'000'000;
	constexpr uint64_t kMaxSeconds = std::numeric_limits<int64_t>::max() / kPerSecond;
	if (sampleRate == 0) {
		return Nanoseconds{0};
	}
	const uint64_t seconds = frames / sampleRate;
	if (seconds > kMaxSeconds) {
		return Nanoseconds::max();
	}
	const uint64_t rest = (frames % sampleRate) * kPerSecond / sampleRate;
	return saturatingAdd(Nanoseconds{static_cast<int64_t>(seconds * kPerSecond)},
			     Nanoseconds{static_cast<int64_t>(rest)});
}

} // namespace tapeloop
