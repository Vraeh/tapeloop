// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/FrameDecoder.hpp"
#include "decode/Picture.hpp"

#include <cstdint>
#include <optional>

namespace tapeloop::decode {

// Why a decoder that was to keep its pictures on the GPU gives them in memory.
struct GpuRefusal {
	enum class Kind {
		// It does not, or was given no adapter to decode on.
		None,
		// It got no device of the adapter.
		NoDevice,
		// It has a device, but the adapter refused the stream.
		Stream,
	};
	Kind kind = Kind::None;
	// With NoDevice, the call that failed and the error it gave: an HRESULT, or FFmpeg's
	// own from a function of FFmpeg.
	const char *call = "";
	int32_t error = 0;
};

// A FrameDecoder whose frames can be looked at. The code that shows the frames knows
// only this interface, so it builds without the library that decodes them.
class PictureDecoder : public FrameDecoder {
public:
	// The picture of a frame this decoder returned and has not taken back; empty for any
	// other frame. Valid until that frame is released or the decoder closed.
	virtual std::optional<Picture> picture(const DecodedFrame &frame) const noexcept = 0;
	// Why the frame received last is not on the GPU.
	virtual GpuRefusal gpuRefusal() const noexcept { return {}; }
};

} // namespace tapeloop::decode
