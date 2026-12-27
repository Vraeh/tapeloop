// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "ObsFixture.hpp"

#include "BufferOutput.hpp"
#include "HeldStops.hpp"
#include "TestEncoders.hpp"
#include "TestPattern.hpp"

#include <catch2/catch_test_macros.hpp>
#include <obs.h>
#include <util/bmem.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>

namespace tapeloop::test {
namespace {

// libobs only logs the objects and views it frees at shutdown because nobody else did.
// The format strings are matched, not the messages, so that names in a message cannot
// match.
std::atomic<int> leftovers{0};

void logHandler(int level, const char *format, va_list args, void *) noexcept
{
	if (std::strstr(format, "(s) were remaining") || std::strstr(format, "Number of remaining views")) {
		++leftovers;
	}
	char message[4096];
	std::vsnprintf(message, sizeof(message), format, args);
	std::fprintf(level <= LOG_WARNING ? stderr : stdout, "%s\n", message);
}

void loadModule(const std::string &name)
{
	const std::string binary = std::string(TAPELOOP_OBS_PLUGIN_DIR) + "/" + name + TAPELOOP_OBS_MODULE_SUFFIX;
	const std::string data = std::string(TAPELOOP_OBS_PLUGIN_DATA_DIR) + "/" + name;
	obs_module_t *module = nullptr;
	if (obs_open_module(&module, binary.c_str(), data.c_str()) != MODULE_SUCCESS || !obs_init_module(module)) {
		throw std::runtime_error("Could not load " + binary);
	}
}

} // namespace

ObsFixture::ObsFixture() : allocationsBefore_(bnum_allocs())
{
	leftovers = 0;
	base_set_log_handler(logHandler, nullptr);
	if (!obs_startup("en-US", nullptr, nullptr)) {
		throw std::runtime_error("obs_startup failed");
	}

	// The destructor does not run when the constructor throws.
	try {
		const int reset = resetCanvas({});
		if (reset != OBS_VIDEO_SUCCESS) {
			throw std::runtime_error("obs_reset_video failed with " + std::to_string(reset));
		}
		obs_audio_info audio = {48000, SPEAKERS_STEREO};
		if (!obs_reset_audio(&audio)) {
			throw std::runtime_error("obs_reset_audio failed");
		}
		loadModule("obs-x264");
		registerTestPattern();
		registerSilence();
		registerTone();
		registerTestEncoders();
		registerBufferOutput();
		registerHeldCaptureOutput();
	} catch (...) {
		obs_shutdown();
		throw;
	}
}

ObsFixture::~ObsFixture()
{
	obs_shutdown();
	const long left = bnum_allocs() - allocationsBefore_;
	CHECK(left >= 0);
	CHECK(left <= allocationsLost_);
	CHECK(leftovers == 0);
}

bool waitFor(const std::function<bool()> &condition, std::chrono::milliseconds timeout)
{
	const auto deadline = std::chrono::steady_clock::now() + timeout;
	while (!condition()) {
		if (std::chrono::steady_clock::now() > deadline) {
			return false;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	return true;
}

int ObsFixture::resetCanvas(CanvasFormat format)
{
	obs_video_info video = {};
	video.graphics_module = TAPELOOP_OBS_GRAPHICS_MODULE;
	video.fps_num = format.fps;
	video.fps_den = 1;
	video.base_width = format.width;
	video.base_height = format.height;
	video.output_width = format.width;
	video.output_height = format.height;
	video.output_format = VIDEO_FORMAT_NV12;
	video.adapter = 0;
	video.gpu_conversion = true;
	video.colorspace = VIDEO_CS_709;
	video.range = VIDEO_RANGE_PARTIAL;
	video.scale_type = OBS_SCALE_BICUBIC;

	return obs_reset_video(&video);
}

bool ObsFixture::removeAudio()
{
	// Without settings obs_reset_audio2 also leaves its mutexes zeroed, and the next reset or
	// the shutdown destroys them again, which crashes on Windows. Settings that it refuses
	// leave new ones.
	const obs_audio_info refused = {48000, SPEAKERS_UNKNOWN};
	return !obs_reset_audio(&refused) && !obs_get_audio();
}

} // namespace tapeloop::test
