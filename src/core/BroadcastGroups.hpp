// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/ReplayLibrary.hpp"

#include <cstddef>
#include <string_view>
#include <vector>

namespace tapeloop {

// Newest first within a broadcast, and the broadcast with the newest replay first.
// Replays without a broadcast name count as one broadcast. The pointers are valid until
// the library next changes.
std::vector<const Replay *> replaysByBroadcast(const ReplayLibrary &library, std::string_view tag = {});

#ifdef TAPELOOP_COUNT_COMPARISONS
size_t broadcastComparisons() noexcept;
#endif

} // namespace tapeloop
