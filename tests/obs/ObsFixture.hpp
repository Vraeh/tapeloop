// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <chrono>
#include <cstdint>
#include <functional>

namespace tapeloop::test {

struct CanvasFormat {
	uint32_t width = 640;
	uint32_t height = 360;
	uint32_t fps = 30;
};

// Which stand-in of OBS's media source a test has: the test pattern, which draws at once, or
// an AsyncMedia.
enum class MediaKind { Pattern, Async };

// Starts libobs for one test case, on Linux with the OpenGL renderer of whatever X
// display DISPLAY names and on Windows with the Direct3D 11 one, with the obs-x264
// plugin, the test pattern source, the test encoders, the buffer output and the capture
// output loaded, and shuts it down when the test case ends. The test case fails if
// libobs still counts allocations of its own after the shutdown, or reports objects or
// views it had to free itself.
class ObsFixture {
public:
	explicit ObsFixture(MediaKind media = MediaKind::Pattern);
	~ObsFixture();

	ObsFixture(const ObsFixture &) = delete;
	ObsFixture &operator=(const ObsFixture &) = delete;

	// Resets the main canvas and returns what obs_reset_video returned.
	static int resetCanvas(CanvasFormat format);

protected:
	// For a test case that has libobs lose allocations of its own, up to this many.
	void allowLostAllocations(long count) noexcept { allocationsLost_ = count; }

private:
	long allocationsBefore_ = 0;
	long allocationsLost_ = 0;
};

class AsyncMediaFixture : public ObsFixture {
public:
	AsyncMediaFixture() : ObsFixture(MediaKind::Async) {}
	~AsyncMediaFixture();

	AsyncMediaFixture(const AsyncMediaFixture &) = delete;
	AsyncMediaFixture &operator=(const AsyncMediaFixture &) = delete;
	AsyncMediaFixture(AsyncMediaFixture &&) = delete;
	AsyncMediaFixture &operator=(AsyncMediaFixture &&) = delete;
};

// Polls condition every few milliseconds until it holds or timeout passes.
bool waitFor(const std::function<bool()> &condition, std::chrono::milliseconds timeout);

} // namespace tapeloop::test
