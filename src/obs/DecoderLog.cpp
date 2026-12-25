// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/DecoderLog.hpp"

#include <util/base.h>

namespace tapeloop::obs {

void logFFmpegLine(const char *line, uint64_t unsaid) noexcept
{
	if (unsaid == 0) {
		blog(LOG_WARNING, "[tapeloop] FFmpeg: %s", line);
	} else {
		blog(LOG_WARNING, "[tapeloop] FFmpeg: %s (%llu more lines from FFmpeg not said)", line,
		     static_cast<unsigned long long>(unsaid));
	}
}

} // namespace tapeloop::obs
