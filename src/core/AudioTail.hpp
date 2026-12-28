// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioRing.hpp"
#include "core/MediaTime.hpp"

#include <chrono>

namespace tapeloop {

// The most a replay waits for its last sound. The encoder holds up to 64 ms of it, and a source
// with a clock of its own can be hundreds behind the pictures after some hours.
inline constexpr Nanoseconds kAudioTailLimit = std::chrono::milliseconds{1100};

// Whether a replay asked for at `asked`, whose last picture ends at `end`, has waited enough
// for its last sound: it is there, or no more will come, or the limit has passed.
bool audioTailOver(const AudioReach &reach, Nanoseconds end, Nanoseconds asked, Nanoseconds now) noexcept;

} // namespace tapeloop
