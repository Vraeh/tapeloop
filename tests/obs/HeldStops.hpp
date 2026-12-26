// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <obs.hpp>

#include <chrono>
#include <functional>
#include <vector>

namespace tapeloop::test {

// Registers the capture output of the plugin, whose stop a HeldStops can hold.
void registerHeldCaptureOutput();
// While set, no capture output starts, as when every encoder refuses to open.
void refuseCaptureStarts(bool refuse);

// Whether onNextDisconnect works, and failed texture encoders can be let go: only on Linux
// does libobs call a function of its own that the executable defines too in the executable.
#ifdef __linux__
inline constexpr bool kDisconnectsSeen = true;
#else
inline constexpr bool kDisconnectsSeen = false;
#endif
// Runs action once, on the thread that next takes an encoder off its raw frames, before it
// does. After an encoder error that is the thread that was encoding.
void onNextDisconnect(std::function<void()> action);
// What libobs loses to the end of the thread of a texture encoder that failed: the list of
// the encoders it was encoding with, and the two textures of the frame it had taken from
// the queue, each with its framebuffer.
inline constexpr long kLostByTextureFailure = 5;
// The same when the output has ended and the mix goes too: the list, all ten frames of the
// mix, their two queues, and the semaphore and the event of the thread.
inline constexpr long kLostWithMix = 45;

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

	// Outputs told to stop from now on do so, and those of holdEnd and holdFailures go
	// inactive.
	static void letGo();
	// Once the output ends, even by itself, it does not go inactive until letGo: libobs's
	// thread that ends it stays in there.
	static void holdEnd(obs_output_t *output);
	// An encoder that fails from now on tells its output so and then stays in there until
	// letGo, before libobs takes it off its frames. The output of one on textures, whose
	// end waits for that, never goes inactive. libobs would have the two wait for each
	// other for good, so the thread that encoded ends instead once let go.
	static void holdFailures();
	// The thread of a texture encoder that fails from now on waits this long before it looks
	// up the mix to take the encoder off, when its output can already have ended.
	static void holdMixLookup(std::chrono::milliseconds time);
	// How many of those threads are done with the mix since the last holdMixLookup.
	static int doneWithMix();
	// Every capture output libobs has.
	static std::vector<OBSOutputAutoRelease> outputs();
	// Ends and releases every capture output, for when the captures left all of them, and
	// says how many there were.
	static size_t endOutputs();
};

} // namespace tapeloop::test
