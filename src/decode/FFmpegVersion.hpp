// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

namespace tapeloop::decode {

// Of the FFmpeg linked into the plugin.
const char *ffmpegVersion() noexcept;

// For the fuzzers, which feed FFmpeg broken bitstreams on purpose and include none of its
// headers.
void quietFFmpegLog() noexcept;

} // namespace tapeloop::decode
