// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/CapturedAudio.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace tapeloop {

// The AudioSpecificConfig FFmpeg's encoder writes for AAC-LC, which also says that there is no
// SBR: without that, a decoder may look for it. Empty if the format is not valid() or AAC has
// no number for its rate.
//
// Audio from a file is decoded only with these bytes, because any others can change the rate,
// the channels or the packet length.
std::optional<std::array<uint8_t, 5>> aacLcConfig(const AudioFormat &format) noexcept;

// A packet of 1024 samples of silence for a run with the configuration aacLcConfig() gives.
// What the packet before it left to add to the next one is still heard in it, so a sound that
// stops ends with a short fade.
std::vector<uint8_t> silentAacPacket(const AudioFormat &format);

} // namespace tapeloop
