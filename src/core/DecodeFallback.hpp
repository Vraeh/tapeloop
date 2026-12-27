// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

namespace tapeloop {

// Why replays are decoded in memory instead of on the GPU.
enum class DecodeFallback {
	None,
	NoSharedTextures,
	TexturesFailed,
	// The decoder got no device there, or the adapter does not decode the stream.
	NotDecodedOnGpu,
};

} // namespace tapeloop
