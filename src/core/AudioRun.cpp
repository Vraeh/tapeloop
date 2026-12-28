// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioRun.hpp"

namespace tapeloop {

Nanoseconds AudioRun::timeOf(int64_t sample) const noexcept
{
	if (sample < 0) {
		return saturatingSub(start, framesToTime(0 - static_cast<uint64_t>(sample), format.sampleRate));
	}
	return saturatingAdd(start, framesToTime(static_cast<uint64_t>(sample), format.sampleRate));
}

} // namespace tapeloop
