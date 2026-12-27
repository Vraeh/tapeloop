// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <array>
#include <cstdint>

namespace tapeloop::decode {

// 8-bit 4:2:0, the only formats the capture produces.
enum class PixelLayout { I420, Nv12 };

enum class ColorMatrix { Unspecified, Bt601, Bt709 };

// Either in memory, with its planes, or on the GPU, as a texture.
struct Picture {
	uint32_t width = 0;
	uint32_t height = 0;
	bool fullRange = false;
	ColorMatrix matrix = ColorMatrix::Unspecified;

	PixelLayout layout = PixelLayout::I420;
	// Y, U and V for I420; Y and the interleaved UV for NV12.
	std::array<const uint8_t *, 3> planes{};
	std::array<uint32_t, 3> strides{};

	// Windows only: an NV12 ID3D11Texture2D of the decoder's device. Null for a
	// picture in memory.
	void *texture = nullptr;
	uint32_t subresource = 0;
};

} // namespace tapeloop::decode
