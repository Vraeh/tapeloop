// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "HeldStops.hpp"

#include "ObsFixture.hpp"

#include "obs/CaptureOutput.hpp"
#include "obs/SourceCapture.hpp"

#include <catch2/catch_test_macros.hpp>
#include <obs-module.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <utility>

#ifdef __linux__
#include <dlfcn.h>
#endif

namespace tapeloop::test {
namespace {

std::mutex heldMutex;
std::function<void()> held;
std::function<void()> beforeDisconnect;
std::atomic<bool> startsRefused{false};
std::atomic<bool> endHeld{false};

bool start(void *data) noexcept
{
	return !startsRefused && tapeloop::obs::captureOutputInfo().start(data);
}

void stop(void *data, uint64_t ts) noexcept
{
	std::function<void()> instead;
	{
		const std::lock_guard lock(heldMutex);
		instead = held;
	}
	if (instead) {
		instead();
	} else {
		tapeloop::obs::captureOutputInfo().stop(data, ts);
	}
}

void hold(std::function<void()> onStop)
{
	const std::lock_guard lock(heldMutex);
	held = std::move(onStop);
}

void waitInEnd(void *, calldata_t *) noexcept
{
	endHeld.wait(true);
}

bool addCaptureOutput(void *param, obs_output_t *output) noexcept
{
	if (std::strcmp(obs_output_get_id(output), tapeloop::obs::kCaptureOutputId) == 0) {
		static_cast<std::vector<OBSOutputAutoRelease> *>(param)->emplace_back(obs_output_get_ref(output));
	}
	return true;
}

} // namespace

void registerHeldCaptureOutput()
{
	startsRefused = false;
	obs_output_info info = tapeloop::obs::captureOutputInfo();
	info.start = start;
	info.stop = stop;
	obs_register_output(&info);
}

void refuseCaptureStarts(bool refuse)
{
	startsRefused = refuse;
}

void onNextDisconnect(std::function<void()> action)
{
	const std::lock_guard lock(heldMutex);
	beforeDisconnect = std::move(action);
}

HeldStops::HeldStops(std::function<void()> onStop)
{
	hold(std::move(onStop));
	tapeloop::obs::SourceCapture::setStopTimeout(std::chrono::milliseconds(200));
}

HeldStops::~HeldStops()
{
	letGo();
	endOutputs();
	tapeloop::obs::SourceCapture::setStopTimeout(tapeloop::obs::SourceCapture::kStopTimeout);
}

void HeldStops::letGo()
{
	hold(nullptr);
	endHeld = false;
	endHeld.notify_all();
}

void HeldStops::holdEnd(obs_output_t *output)
{
	endHeld = true;
	signal_handler_connect(obs_output_get_signal_handler(output), "deactivate", waitInEnd, nullptr);
}

std::vector<OBSOutputAutoRelease> HeldStops::outputs()
{
	std::vector<OBSOutputAutoRelease> outputs;
	obs_enum_outputs(addCaptureOutput, &outputs);
	return outputs;
}

size_t HeldStops::endOutputs()
{
	const std::vector<OBSOutputAutoRelease> left = outputs();
	for (const OBSOutputAutoRelease &output : left) {
		obs_output_end_data_capture(output);
		CHECK(waitFor([&] { return !obs_output_active(output); }, std::chrono::seconds(30)));
		// The reference the capture left.
		obs_output_release(output);
	}
	return left.size();
}

} // namespace tapeloop::test

#ifdef __linux__
// In place of libobs's own, which it goes on to.
bool video_output_disconnect2(video_t *video, void (*callback)(void *param, video_data *frame), void *param)
{
	std::function<void()> action;
	{
		const std::lock_guard lock(tapeloop::test::heldMutex);
		action.swap(tapeloop::test::beforeDisconnect);
	}
	if (action) {
		action();
	}
	static const auto real =
		reinterpret_cast<decltype(&video_output_disconnect2)>(dlsym(RTLD_NEXT, "video_output_disconnect2"));
	return real(video, callback, param);
}
#endif
