// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/FrameDecoder.hpp"
#include "decode/Picture.hpp"

#include <optional>

namespace tapeloop::decode {

// The code that shows the frames knows only this interface, so it builds without FFmpeg.
class PictureDecoder : public FrameDecoder {
public:
	// Empty for a frame this decoder does not hold. Valid until the frame is released
	// or the decoder closed.
	virtual std::optional<Picture> picture(const DecodedFrame &frame) const noexcept = 0;
};

} // namespace tapeloop::decode
