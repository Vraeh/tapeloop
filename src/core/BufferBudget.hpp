// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace tapeloop {

// For every buffer together. A setting of zero means automatic, a quarter of the
// computer's memory, with no limit when that is unknown.
uint64_t bufferBudget(int64_t settingMiB, uint64_t physicalMemory) noexcept;
uint64_t automaticBufferBudget(uint64_t physicalMemory) noexcept;

// Leaves the buffers at least half, as a replay from another computer may have GOPs of
// any size.
uint64_t budgetBesidePlayback(uint64_t budget, uint64_t playback) noexcept;

// Above half of the computer's memory, which leaves OBS and everything else running
// short.
bool budgetAboveSafeShare(uint64_t budget, uint64_t physicalMemory) noexcept;

// In proportion to the needs when they do not fit, so that each buffer holds about the
// same part of its length.
std::vector<size_t> shareBudget(std::span<const size_t> needs, uint64_t budget);

} // namespace tapeloop
