// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <cstdint>

namespace tapeloop::obs {

// Writes a line of the decoder's FFmpeg to OBS's log, with how many were left out before
// it. A decode::FFmpegLogSink.
void logFFmpegLine(const char *line, uint64_t unsaid) noexcept;

} // namespace tapeloop::obs
