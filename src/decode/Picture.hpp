// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <array>
#include <cstdint>

namespace tapeloop::decode {

// 8-bit 4:2:0, the only formats the capture produces.
enum class PixelLayout { I420, Nv12 };

enum class ColorMatrix { Unspecified, Bt601, Bt709 };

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

// Where a decoded picture is and how to read it, without the decoder's own types. A
// picture is either in memory, with its planes, or on the GPU, as an NV12 texture.
struct Picture {
	uint32_t width = 0;
	uint32_t height = 0;
	bool fullRange = false;
	ColorMatrix matrix = ColorMatrix::Unspecified;

	PixelLayout layout = PixelLayout::I420;
	// In memory: Y, U and V for I420; Y and the interleaved UV for NV12.
	std::array<const uint8_t *, 3> planes{};
	std::array<uint32_t, 3> strides{};

	// On the GPU (Windows): an ID3D11Texture2D of the decoder's device, in NV12, and the
	// subresource that holds the picture. Null for a picture in memory.
	void *texture = nullptr;
	uint32_t subresource = 0;

	// Why this picture is in memory. The decoder may have opened another stream since it
	// decoded this one, so its state now does not tell.
	GpuRefusal refusal;
};

} // namespace tapeloop::decode
