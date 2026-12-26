// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "HeldStops.hpp"

#include "ObsFixture.hpp"
#include "TestEncoders.hpp"

#include "obs/CaptureOutput.hpp"
#include "obs/SourceCapture.hpp"

#include <catch2/catch_test_macros.hpp>
#include <obs-module.h>
#include <util/threading.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>

#ifdef __linux__
#include <dlfcn.h>
#include <pthread.h>
#endif

namespace tapeloop::test {
namespace {

std::mutex heldMutex;
std::function<void()> held;
std::function<void()> beforeDisconnect;
std::atomic<bool> startsRefused{false};
std::atomic<bool> endHeld{false};
std::atomic<bool> failuresHeld{false};
std::atomic<std::chrono::milliseconds> mixLookupHeld{std::chrono::milliseconds(0)};
std::atomic<int> mixesDone{0};
// Counts down the locks that the thread of a failed texture encoder takes until the one of
// the list of mixes.
thread_local int locksToMixes = 0;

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

void encodedPacket(void *data, encoder_packet *packet) noexcept
{
	tapeloop::obs::captureOutputInfo().encoded_packet(data, packet);
	if (!packet) {
		failuresHeld.wait(true);
		// The one of the encoder's callbacks comes first.
		locksToMixes = failedOnTextures() ? 2 : 0;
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
	info.encoded_packet = encodedPacket;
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
	failuresHeld = false;
	failuresHeld.notify_all();
	mixLookupHeld = std::chrono::milliseconds(0);
}

void HeldStops::holdEnd(obs_output_t *output)
{
	endHeld = true;
	signal_handler_connect(obs_output_get_signal_handler(output), "deactivate", waitInEnd, nullptr);
}

void HeldStops::holdFailures()
{
	failuresHeld = true;
}

void HeldStops::holdMixLookup(std::chrono::milliseconds time)
{
	mixesDone = 0;
	mixLookupHeld = time;
}

int HeldStops::doneWithMix()
{
	return mixesDone;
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

// The same. After its encoder failed, libobs's thread that encodes textures waits here for
// itself, with the one that ends the output waiting beside it and then to join it.
int os_event_wait(os_event_t *event)
{
	if (obs_encoder_t *encoder = tapeloop::test::failedOnTextures()) {
		// The reference it held while it encoded.
		obs_encoder_release(encoder);
		os_event_signal(event);
		++tapeloop::test::mixesDone;
		pthread_exit(nullptr);
	}
	static const auto real = reinterpret_cast<decltype(&os_event_wait)>(dlsym(RTLD_NEXT, "os_event_wait"));
	return real(event);
}

// The same, for the C library's.
int pthread_mutex_lock(pthread_mutex_t *mutex) noexcept
{
	if (tapeloop::test::locksToMixes > 0 && --tapeloop::test::locksToMixes == 0) {
		std::this_thread::sleep_for(tapeloop::test::mixLookupHeld.load());
	}
	static const auto real =
		reinterpret_cast<decltype(&pthread_mutex_lock)>(dlsym(RTLD_NEXT, "pthread_mutex_lock"));
	return real(mutex);
}
#endif
