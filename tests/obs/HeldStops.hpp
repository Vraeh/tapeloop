// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <obs.hpp>

#include <functional>
#include <vector>

namespace tapeloop::test {

// Registers the capture output of the plugin, whose stop a HeldStops can hold.
void registerHeldCaptureOutput();
// While set, no capture output starts, as when every encoder refuses to open.
void refuseCaptureStarts(bool refuse);

// Whether onNextDisconnect works: only on Linux does libobs call a function of its own that
// the executable defines too in the executable.
#ifdef __linux__
inline constexpr bool kDisconnectsSeen = true;
#else
inline constexpr bool kDisconnectsSeen = false;
#endif
// Runs action once, on the thread that next takes an encoder off its raw frames, before it
// does. After an encoder error that is the thread that was encoding.
void onNextDisconnect(std::function<void()> action);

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

	// Outputs told to stop from now on do so, and those of holdEnd go inactive.
	static void letGo();
	// Once the output ends, even by itself, it does not go inactive until letGo: libobs's
	// thread that ends it stays in there.
	static void holdEnd(obs_output_t *output);
	// Every capture output libobs has.
	static std::vector<OBSOutputAutoRelease> outputs();
	// Ends and releases every capture output, for when the captures left all of them, and
	// says how many there were.
	static size_t endOutputs();
};

} // namespace tapeloop::test
