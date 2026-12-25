// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/MediaTime.hpp"

#include <chrono>
#include <cstdint>

namespace tapeloop::decode {

// Takes a line of FFmpeg's log, printable ASCII without its line break, and how many
// others, whatever they said, were left out since the last one given: errors when it is an
// error, warnings when it is a warning. Called from any thread, FFmpeg's own too,
// and from several at once.
using FFmpegLogSink = void (*)(const char *line, uint64_t unsaid) noexcept;

// Sends the errors and the warnings of the FFmpeg linked into the plugin to the sink, one
// of each per interval at most, since a damaged file can give one for every packet. Null
// drops them. FFmpeg writes to stderr until the first call.
void sendFFmpegLog(FFmpegLogSink sink, Nanoseconds interval = std::chrono::minutes{1}) noexcept;

} // namespace tapeloop::decode
