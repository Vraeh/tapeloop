// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

namespace tapeloop {

enum class ReplayState {
	Writing,
	Stored,
	// Plays only while the buffers still hold its GOPs.
	NotSaved,
	// The manifest is damaged or a segment is gone: it cannot play.
	Damaged,
};

} // namespace tapeloop
