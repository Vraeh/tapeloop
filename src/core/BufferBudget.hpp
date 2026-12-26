// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/MediaTime.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace tapeloop {

// The memory every buffer may hold together: a quarter of the computer's memory unless
// the user sets another amount, in whole MiB, zero meaning automatic. With the computer's
// memory unknown, the automatic budget sets no limit.
uint64_t bufferBudget(int64_t settingMiB, uint64_t physicalMemory) noexcept;
uint64_t automaticBufferBudget(uint64_t physicalMemory) noexcept;

// What the buffers may share of a budget while playing a replay may hold playback bytes: at
// least half, as a replay from another computer may have GOPs of any size. Without a limit
// there is none after it either.
uint64_t budgetBesidePlayback(uint64_t budget, uint64_t playback) noexcept;

// What the audio of replays needs at this bitrate while the video goes on, for as long as the
// longest buffer and with the margin replayByteBudget gives video. It is no limit: a buffer
// whose video stops keeps its GOPs until they are too old, and the audio that goes on
// meanwhile comes on top. Without a bitrate, as when no source is chosen for the audio, it
// needs nothing.
size_t audioByteNeed(int64_t bitrateKbps, Nanoseconds longestBuffer);
// What the buffers may share of a budget once the audio has what it needs, nothing if it
// needs all of it: audio is never let go of to save bytes. Without a limit there is none
// after it either.
uint64_t budgetBesideAudio(uint64_t budget, uint64_t audio) noexcept;

// Above half of the computer's memory a budget leaves OBS and everything else running
// short, and the setting says so.
bool budgetAboveSafeShare(uint64_t budget, uint64_t physicalMemory) noexcept;

// What each buffer may hold: all it needs while the buffers need no more than the budget
// together, and otherwise a share of the budget in proportion to its need, so that each
// holds about the same part of its length.
std::vector<size_t> shareBudget(std::span<const size_t> needs, uint64_t budget);

} // namespace tapeloop
