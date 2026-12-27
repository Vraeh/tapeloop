// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioDecoder.hpp"

namespace tapeloop::decode {

// Takes only the configuration aacLcConfig gives. It opens a decoder of FFmpeg's for every
// slice, and for every run or hole inside one, because flushing keeps the state of the noise
// generator.
class AacDecoder final : public AudioDecoder {
public:
	AudioDecodeStatus decode(const AudioSlice &slice, DecodedAudioSink &sink) noexcept override;
};

} // namespace tapeloop::decode
