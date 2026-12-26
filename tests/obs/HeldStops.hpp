// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <obs.hpp>

#include <functional>
#include <vector>

namespace tapeloop::test {

// Registers the capture output of the plugin, whose stop a HeldStops can hold.
void registerHeldCaptureOutput();

// While holding, a capture output told to stop goes on, as if libobs never got its encoder
// to stop, and captures give up on it after a moment. The destructor ends the outputs that
// captures left, which libobs would otherwise wait for at shutdown; it belongs before the
// captures, so that they go first.
class HeldStops {
public:
	// onStop is called instead of the output's own stop, on the thread that stops it.
	explicit HeldStops(std::function<void()> onStop = [] {});
	~HeldStops();

	HeldStops(const HeldStops &) = delete;
	HeldStops &operator=(const HeldStops &) = delete;

	// Outputs told to stop from now on do so.
	static void letGo();
	// Every capture output libobs has.
	static std::vector<OBSOutputAutoRelease> outputs();
	// Ends and releases every capture output, for when the captures left all of them, and
	// says how many there were.
	static size_t endOutputs();
};

} // namespace tapeloop::test
