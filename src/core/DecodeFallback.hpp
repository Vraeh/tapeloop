// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

namespace tapeloop {

// Why replays are decoded in memory where they could have stayed on the GPU, for the note
// that says so. None too where there is no such path to miss.
enum class DecodeFallback {
	None,
	// The adapter or OBS's renderer has no NV12 textures to share with the decoder.
	NoSharedTextures,
	// It has them, but making those the pictures need failed.
	TexturesFailed,
	// The decoder was asked for pictures on the GPU and had a device there, but the adapter
	// refused the stream.
	NotDecodedOnGpu,
	// The decoder was asked for pictures on the GPU and got no device there.
	NoGpuDevice,
};

} // namespace tapeloop
