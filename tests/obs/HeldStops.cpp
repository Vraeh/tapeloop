// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "HeldStops.hpp"

#include "ObsFixture.hpp"

#include "obs/CaptureOutput.hpp"
#include "obs/SourceCapture.hpp"

#include <catch2/catch_test_macros.hpp>
#include <obs-module.h>

#include <chrono>
#include <cstring>
#include <mutex>
#include <utility>

namespace tapeloop::test {
namespace {

std::mutex heldMutex;
std::function<void()> held;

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
	obs_output_info info = tapeloop::obs::captureOutputInfo();
	info.stop = stop;
	obs_register_output(&info);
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
