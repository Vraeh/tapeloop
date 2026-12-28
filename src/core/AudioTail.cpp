// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioTail.hpp"

namespace tapeloop {

bool audioTailOver(const AudioReach &reach, Nanoseconds end, Nanoseconds asked, Nanoseconds now) noexcept
{
	// A time before the request is from another clock, and could take any time to get there.
	return !reach.more || reach.until >= end || now < asked || saturatingSub(now, asked) >= kAudioTailLimit;
}

} // namespace tapeloop
