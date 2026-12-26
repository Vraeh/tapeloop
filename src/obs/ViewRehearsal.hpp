// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/ReplaySize.hpp"

namespace tapeloop::obs {

// The view a capture is about to create.
struct ViewPlan {
	FrameSize source;
	FrameSize output;
	// The encoder tried first takes OBS's textures, for which libobs makes a queue of them.
	bool encoderTextures = false;
};

// Creates the textures libobs would create for this view and its encoder, all of them at
// once, and lets go of them. False when one could not be created. Unlike a view that
// fails, this loses no memory and starts no thread. Enters the graphics context itself.
bool rehearseView(const ViewPlan &view) noexcept;

} // namespace tapeloop::obs
