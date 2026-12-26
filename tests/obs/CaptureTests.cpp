// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "ClipDecoder.hpp"
#include "HeldStops.hpp"
#include "LogCounter.hpp"
#include "ObsFixture.hpp"
#include "TestEncoders.hpp"
#include "TestPattern.hpp"

#include "obs/CaptureOutput.hpp"
#include "obs/ObsEncoders.hpp"
#include "obs/SourceCapture.hpp"

#include <catch2/catch_test_macros.hpp>
#include <obs.hpp>
#include <util/platform.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::Clip;
using tapeloop::EncoderInfo;
using tapeloop::FrameSize;
using tapeloop::Nanoseconds;
using tapeloop::ReadbackReason;
using tapeloop::Vendor;
using tapeloop::obs::CaptureSettings;
using tapeloop::obs::CaptureState;
using tapeloop::obs::SourceCapture;
using tapeloop::obs::StartResult;
using tapeloop::test::createTestPattern;
using tapeloop::test::HeldStops;
using tapeloop::test::LogCounter;
using tapeloop::test::ObsFixture;
using tapeloop::test::waitFor;

namespace {

// The canvas of ObsFixture runs at 30 fps.
constexpr Nanoseconds kFrameInterval{33'333'333};

EncoderInfo testEncoder(const char *id, const char *codec = "h264")
{
	return {id, codec, Vendor::Software};
}

Clip everything(const SourceCapture &capture)
{
	return capture.buffer()->clip(Nanoseconds::min(), Nanoseconds::max());
}

bool hasGops(const SourceCapture &capture, size_t count)
{
	return capture.buffer() && capture.buffer()->stats().gopCount >= count;
}

// The time of each frame number in the clip, as the decoder reads it back.
std::map<uint32_t, Nanoseconds> frameTimes(const Clip &clip)
{
	std::map<uint32_t, Nanoseconds> times;
	const auto decoded = tapeloop::test::decodeGops(clip);
	for (size_t gop = 0; gop < decoded.size(); ++gop) {
		const auto packets = clip.gops()[gop]->packets();
		for (size_t i = 0; i < decoded[gop].size() && i < packets.size(); ++i) {
			if (decoded[gop][i].frameNumber) {
				times.emplace(*decoded[gop][i].frameNumber, packets[i].time);
			}
		}
	}
	return times;
}

} // namespace

TEST_CASE_METHOD(ObsFixture, "a capture encodes its source into GOPs that decode alone", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	SourceCapture capture;
	REQUIRE(capture.start(pattern, {}) == StartResult::Started);
	CHECK(capture.start(pattern, {}) == StartResult::AlreadyRunning);
	REQUIRE(waitFor([&] { return hasGops(capture, 4); }, 60s));

	const tapeloop::obs::CaptureStats running = capture.stats();
	CHECK(running.state == CaptureState::Running);
	CHECK(running.encoderId == "obs_x264");
	CHECK(running.outputSize == FrameSize{640, 360});
	CHECK(running.buffer.bytes > 0);
	CHECK(running.buffer.configBytes > 0);
	CHECK(running.bufferedDuration > Nanoseconds{0});

	capture.stop();
	CHECK_FALSE(capture.active());
	const tapeloop::obs::CaptureStats stopped = capture.stats();
	CHECK(stopped.state == CaptureState::Stopped);
	CHECK(stopped.buffer.gopCount >= 4);
	CHECK(stopped.buffer.droppedBeforeKeyframe == 0);
	CHECK(stopped.buffer.discontinuities == 0);

	const Clip clip = everything(capture);
	// x264 encodes H.264, and the output read that from the encoder.
	for (const auto &gop : clip.gops()) {
		CHECK(gop->codec() == tapeloop::VideoCodec::H264);
	}
	const auto decoded = tapeloop::test::decodeGops(clip);
	REQUIRE(decoded.size() == clip.gops().size());
	for (size_t gop = 0; gop < decoded.size(); ++gop) {
		CAPTURE(gop);
		REQUIRE(decoded[gop].size() == clip.gops()[gop]->packets().size());
		for (const tapeloop::test::DecodedFrame &frame : decoded[gop]) {
			CHECK(frame.width == 640);
			CHECK(frame.height == 360);
			CHECK(frame.frameNumber);
		}
	}
}

TEST_CASE_METHOD(ObsFixture, "capture times increase on the shared clock", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	SourceCapture capture;
	REQUIRE(capture.start(pattern, {}) == StartResult::Started);
	REQUIRE(waitFor([&] { return hasGops(capture, 3); }, 60s));
	const Nanoseconds now{static_cast<int64_t>(os_gettime_ns())};
	capture.stop();

	std::vector<Nanoseconds> times;
	const Clip clip = everything(capture);
	for (const auto &gop : clip.gops()) {
		for (const tapeloop::PacketRecord &packet : gop->packets()) {
			times.push_back(packet.time);
		}
	}
	REQUIRE(times.size() > 2);
	CHECK(times.back() <= now + 1s);
	CHECK(times.back() >= now - 5s);
	for (size_t i = 1; i < times.size(); ++i) {
		CAPTURE(i);
		const Nanoseconds step = times[i] - times[i - 1];
		REQUIRE(step > Nanoseconds{0});
		// Frames the renderer skipped leave whole intervals out; packet times carry
		// microseconds.
		const int64_t frames = (step + kFrameInterval / 2) / kFrameInterval;
		CHECK(std::llabs((step - frames * kFrameInterval).count()) <= 2'000);
	}
}

TEST_CASE_METHOD(ObsFixture, "two captures of one source line up on the same frames", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	SourceCapture first;
	SourceCapture second;
	REQUIRE(first.start(pattern, {}) == StartResult::Started);
	std::this_thread::sleep_for(500ms);
	REQUIRE(second.start(pattern, {}) == StartResult::Started);
	REQUIRE(waitFor([&] { return hasGops(second, 3); }, 60s));
	first.stop();
	second.stop();

	const auto firstTimes = frameTimes(everything(first));
	const auto secondTimes = frameTimes(everything(second));
	size_t common = 0;
	for (const auto &[frame, time] : secondTimes) {
		const auto found = firstTimes.find(frame);
		if (found == firstTimes.end()) {
			continue;
		}
		++common;
		CAPTURE(frame);
		CHECK(std::llabs((found->second - time).count()) <= kFrameInterval.count());
	}
	CHECK(common >= 10);
	CHECK(firstTimes.begin()->first < secondTimes.begin()->first);
}

TEST_CASE_METHOD(ObsFixture, "a hundred start and stop cycles leave nothing behind", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180);
	SourceCapture capture;
	for (int cycle = 0; cycle < 100; ++cycle) {
		CAPTURE(cycle);
		REQUIRE(capture.start(pattern, {}) == StartResult::Started);
		REQUIRE(waitFor([&] { return capture.buffer()->stats().bytes > 0; }, 30s));
		capture.stop();
		REQUIRE_FALSE(capture.active());
	}
}

TEST_CASE_METHOD(ObsFixture, "a capture stops after its source was removed", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	SourceCapture capture;
	REQUIRE(capture.start(pattern, {}) == StartResult::Started);
	REQUIRE(waitFor([&] { return hasGops(capture, 1); }, 60s));
	obs_source_remove(pattern);
	std::this_thread::sleep_for(200ms);
	capture.stop();
	CHECK(capture.stats().state == CaptureState::Stopped);
}

TEST_CASE_METHOD(ObsFixture, "a capture still running at shutdown stops from the module unload", "[obs][capture]")
{
	obs_module_t *module = nullptr;
	REQUIRE(obs_open_module(&module, TAPELOOP_TEST_UNLOAD_MODULE, "") == MODULE_SUCCESS);
	REQUIRE(obs_init_module(module));
	using SetHook = void (*)(void (*)(void *), void *);
	const auto setHook =
		reinterpret_cast<SetHook>(os_dlsym(obs_get_module_lib(module), "tapeloop_test_set_unload_hook"));
	REQUIRE(setHook);

	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	auto capture = std::make_unique<SourceCapture>();
	REQUIRE(capture->start(pattern, {}) == StartResult::Started);
	REQUIRE(waitFor([&] { return hasGops(*capture, 1); }, 60s));

	// obs_shutdown, when the fixture ends, unloads the module after the graphics thread
	// has stopped, as it does with the plugin.
	setHook([](void *param) { delete static_cast<SourceCapture *>(param); }, capture.release());
}

TEST_CASE_METHOD(ObsFixture, "OBS refuses a video reset while a capture runs", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	SourceCapture capture;
	REQUIRE(capture.start(pattern, {}) == StartResult::Started);
	REQUIRE(waitFor([&] { return hasGops(capture, 1); }, 60s));
	CHECK(ObsFixture::resetCanvas({1280, 720, 30}) == OBS_VIDEO_CURRENTLY_ACTIVE);

	capture.stop();
	CHECK(ObsFixture::resetCanvas({1280, 720, 30}) == OBS_VIDEO_SUCCESS);
	REQUIRE(capture.start(pattern, {}) == StartResult::Started);
	REQUIRE(waitFor([&] { return hasGops(capture, 1); }, 60s));
	CHECK(capture.stats().outputSize == FrameSize{640, 360});
	capture.stop();
}

TEST_CASE_METHOD(ObsFixture, "an odd source size is encoded at an even size", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(641, 359);
	SourceCapture capture;
	REQUIRE(capture.start(pattern, {}) == StartResult::Started);
	CHECK(capture.stats().outputSize == FrameSize{638, 358});
	REQUIRE(waitFor([&] { return hasGops(capture, 2); }, 60s));
	capture.stop();

	for (const auto &frames : tapeloop::test::decodeGops(everything(capture))) {
		for (const tapeloop::test::DecodedFrame &frame : frames) {
			CHECK(frame.width == 638);
			CHECK(frame.height == 358);
		}
	}
}

TEST_CASE_METHOD(ObsFixture, "a capture falls through to the next encoder candidate", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	SourceCapture capture;

	CaptureSettings onlyFailing;
	onlyFailing.candidates = {testEncoder(tapeloop::test::kFailingEncoderId)};
	CHECK(capture.start(pattern, onlyFailing) == StartResult::NoEncoder);
	CHECK_FALSE(capture.active());

	CaptureSettings settings;
	settings.candidates = {testEncoder(tapeloop::test::kFailingEncoderId), testEncoder("obs_x264")};
	REQUIRE(capture.start(pattern, settings) == StartResult::Started);
	CHECK(capture.stats().encoderId == "obs_x264");
	REQUIRE(waitFor([&] { return hasGops(capture, 1); }, 60s));
	capture.stop();
}

TEST_CASE_METHOD(ObsFixture, "a capture records the codec its encoder makes", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	SourceCapture capture;
	CaptureSettings settings;
	settings.candidates = {testEncoder(tapeloop::test::kHevcEncoderId, "hevc")};
	REQUIRE(capture.start(pattern, settings) == StartResult::Started);
	REQUIRE(waitFor([&] { return hasGops(capture, 3); }, 30s));
	capture.stop();

	const Clip clip = everything(capture);
	REQUIRE(clip.gops().size() >= 3);
	for (const auto &gop : clip.gops()) {
		CHECK(gop->codec() == tapeloop::VideoCodec::Hevc);
	}
}

TEST_CASE_METHOD(ObsFixture, "the capture output refuses another codec before its encoder opens", "[obs][capture]")
{
	tapeloop::SourceBuffer buffer({1s, 1 << 20, kFrameInterval});
	auto target = std::make_shared<tapeloop::obs::CaptureTarget>();
	target->buffer = &buffer;
	OBSOutputAutoRelease output = tapeloop::obs::createCaptureOutput("refusing", target);
	REQUIRE(output);
	OBSEncoderAutoRelease encoder =
		obs_video_encoder_create(tapeloop::test::kAv1EncoderId, "refused", nullptr, nullptr);
	REQUIRE(encoder);
	obs_encoder_set_video(encoder, obs_get_video());
	obs_output_set_video_encoder(output, encoder);

	CHECK_FALSE(obs_output_start(output));
	// SourceCapture logs this after the encoder's name and the source's.
	const char *error = obs_output_get_last_error(output);
	REQUIRE(error);
	CHECK(std::string(error) == "A replay cannot hold av1");
	CHECK(tapeloop::test::av1EncoderInitializations() == 0);
	obs_output_set_video_encoder(output, nullptr);
}

TEST_CASE_METHOD(ObsFixture, "a capture sizes its buffer for the codec of the encoder that starts", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	tapeloop::ReplayEncoderParams params;
	params.width = 640;
	params.height = 360;
	params.frameDuration = {1, 30};
	const auto budgetFor = [&params](const char *codec) {
		return tapeloop::replayByteBudget(tapeloop::replayBitrateKbps(params, codec), 30s);
	};
	REQUIRE(budgetFor("hevc") < budgetFor("h264"));

	CaptureSettings hevc;
	hevc.bufferLength = 30s;
	hevc.candidates = {testEncoder(tapeloop::test::kHevcEncoderId, "hevc")};
	CaptureSettings h264 = hevc;
	h264.candidates = {testEncoder("obs_x264")};

	SECTION("the encoder that starts sets it")
	{
		SourceCapture capture;
		REQUIRE(capture.start(pattern, hevc) == StartResult::Started);
		CHECK(capture.buffer()->byteBudget() == budgetFor("hevc"));
		capture.stop();
	}
	SECTION("not the first candidate, when it does not start")
	{
		SourceCapture capture;
		CaptureSettings settings = hevc;
		settings.candidates = {testEncoder(tapeloop::test::kAv1EncoderId, "hevc"), testEncoder("obs_x264")};
		REQUIRE(capture.start(pattern, settings) == StartResult::Started);
		CHECK(capture.stats().encoderId == "obs_x264");
		CHECK(capture.buffer()->byteBudget() == budgetFor("h264"));
		capture.stop();
	}
	SECTION("a kept buffer keeps the larger budget until it is emptied")
	{
		SourceCapture capture;
		REQUIRE(capture.start(pattern, h264) == StartResult::Started);
		capture.stop();
		REQUIRE(capture.start(pattern, hevc, true) == StartResult::Started);
		CHECK(capture.buffer()->byteBudget() == budgetFor("h264"));
		capture.stop();
		REQUIRE(capture.start(pattern, hevc) == StartResult::Started);
		CHECK(capture.buffer()->byteBudget() == budgetFor("hevc"));
		capture.stop();
		REQUIRE(capture.start(pattern, h264, true) == StartResult::Started);
		CHECK(capture.buffer()->byteBudget() == budgetFor("h264"));
		capture.stop();
	}
}

TEST_CASE_METHOD(ObsFixture, "a capture reports the path its encoder takes the frames by", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	SourceCapture capture;
	CaptureSettings settings;
	// The path of the encoder that started, not of the first one tried.
	EncoderInfo failing = testEncoder(tapeloop::test::kFailingEncoderId);
	failing.vendor = Vendor::Intel;
	failing.passTexture = true;
	settings.candidates = {failing, testEncoder("obs_x264")};
	REQUIRE(capture.start(pattern, settings) == StartResult::Started);
	CHECK(capture.stats().encoderPath == tapeloop::EncoderPath::Software);
	CHECK(capture.stats().readbackReason == ReadbackReason::None);
	capture.stop();
	CHECK(capture.stats().encoderPath == tapeloop::EncoderPath::Texture);

	// A texture encoder on the adapter OBS renders on: the optimal path where OBS hands it
	// NV12 textures, as OpenGL does; WARP, the Windows CI's renderer, has none.
	obs_enter_graphics();
	const bool nv12 = gs_nv12_available();
	obs_leave_graphics();
	EncoderInfo texture = testEncoder(tapeloop::test::kHevcTextureEncoderId, "hevc");
	texture.vendor = Vendor::Nvidia;
	texture.passTexture = true;
	settings.candidates = {texture};
	LogCounter noTextures("but OBS cannot hand it textures with this graphics card or renderer");
	REQUIRE(capture.start(pattern, settings) == StartResult::Started);
	CHECK(capture.stats().encoderPath == (nv12 ? tapeloop::EncoderPath::Texture : tapeloop::EncoderPath::Readback));
	CHECK(capture.stats().readbackReason == (nv12 ? ReadbackReason::None : ReadbackReason::NoTextures));
	CHECK(noTextures.lines == (nv12 ? 0 : 1));
	REQUIRE(waitFor([&] { return hasGops(capture, 2); }, 60s));
	capture.stop();
	CHECK(capture.stats().readbackReason == ReadbackReason::None);

	// As QuickSync on another adapter than the one OBS renders on, or without its texture
	// path; which of the two, the render adapter decides.
	EncoderInfo readback = testEncoder(tapeloop::test::kHevcEncoderId, "hevc");
	readback.vendor = Vendor::Intel;
	settings.candidates = {readback};
	const ReadbackReason expected =
		tapeloop::readbackReasonOf(readback, tapeloop::obs::renderAdapterVendor(), false);
	REQUIRE(expected != ReadbackReason::None);
	LogCounter said(expected == ReadbackReason::OtherAdapter ? "which runs on another graphics card"
								 : "which cannot take OBS's textures");
	REQUIRE(capture.start(pattern, settings) == StartResult::Started);
	CHECK(capture.stats().encoderPath == tapeloop::EncoderPath::Readback);
	CHECK(capture.stats().readbackReason == expected);
	CHECK(said.lines == 1);
	capture.stop();
}

TEST_CASE_METHOD(ObsFixture, "a capture says when the encoder chosen for it could not start", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	SourceCapture capture;
	CaptureSettings settings;
	settings.encoderPreferences.chosen = tapeloop::test::kFailingEncoderId;
	settings.candidates = {testEncoder(tapeloop::test::kFailingEncoderId), testEncoder("obs_x264")};
	LogCounter said("the encoder chosen for replays, could not start");
	REQUIRE(capture.start(pattern, settings) == StartResult::Started);
	CHECK(capture.stats().encoderId == "obs_x264");
	CHECK(capture.stats().choiceSkipped);
	CHECK_FALSE(capture.stats().chosenEncoder);
	CHECK(said.lines == 1);
	capture.stop();
	CHECK_FALSE(capture.stats().choiceSkipped);

	settings.encoderPreferences.chosen = "obs_x264";
	settings.candidates = {testEncoder("obs_x264")};
	LogCounter chosenX264("on the CPU, the encoder chosen for replays");
	LogCounter noHardware("because no hardware encoder could take it");
	REQUIRE(capture.start(pattern, settings) == StartResult::Started);
	CHECK(capture.stats().chosenEncoder);
	CHECK(chosenX264.lines == 1);
	CHECK(noHardware.lines == 0);
	CHECK_FALSE(capture.stats().choiceSkipped);
	capture.stop();
	CHECK_FALSE(capture.stats().chosenEncoder);

	// A choice the candidates leave out, as one OBS does not offer, was not tried, and
	// says so.
	LogCounter unavailable("the encoder chosen for replays, is not available");
	settings.encoderPreferences.chosen = tapeloop::test::kNvencHevcId;
	REQUIRE(capture.start(pattern, settings) == StartResult::Started);
	CHECK(capture.stats().choiceSkipped);
	CHECK_FALSE(capture.stats().chosenEncoder);
	CHECK(said.lines == 1);
	CHECK(unavailable.lines == 1);
	capture.stop();
}

TEST_CASE_METHOD(ObsFixture, "a capture reports an encoder that fails while running", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	SourceCapture capture;
	CaptureSettings settings;
	settings.candidates = {testEncoder(tapeloop::test::kBrokenEncoderId)};
	REQUIRE(capture.start(pattern, settings) == StartResult::Started);
	CHECK(waitFor([&] { return capture.stats().state == CaptureState::Failed; }, 30s));
	CHECK(capture.active());
	capture.stop();
	CHECK(capture.stats().state == CaptureState::Stopped);
}

TEST_CASE_METHOD(ObsFixture, "a stop waits until libobs is done with an encoder that failed", "[obs][capture]")
{
	if (!tapeloop::test::kDisconnectsSeen) {
		SKIP("what libobs does with an encoder that failed is only seen on Linux");
	}
	EncoderInfo encoder = testEncoder(tapeloop::test::kNvencH264Id);
	tapeloop::EncoderPath path = tapeloop::EncoderPath::Software;
	SECTION("one that takes no textures") {}
	SECTION("one that takes textures and handed over to one that does not")
	{
		encoder = {tapeloop::test::kReroutedEncoderId, "h264", Vendor::Nvidia, true};
		path = tapeloop::EncoderPath::Texture;
	}
	tapeloop::test::enableTestNvenc();
	OBSSourceAutoRelease pattern = createTestPattern(320, 180);
	SourceCapture capture;
	CaptureSettings settings;
	settings.candidates = {encoder};
	REQUIRE(capture.start(pattern, settings) == StartResult::Started);
	CHECK(capture.stats().encoderPath == path);
	REQUIRE(waitFor([&] { return hasGops(capture, 1); }, 60s));

	const OBSWeakEncoderAutoRelease failed =
		obs_encoder_get_weak_encoder(obs_output_get_video_encoder(HeldStops::outputs().at(0)));
	const auto released = std::make_shared<std::promise<bool>>();
	std::future<bool> releasedEarly = released->get_future();
	tapeloop::test::onNextDisconnect([released, &failed] {
		released->set_value(
			waitFor([&] { return !OBSEncoderAutoRelease(obs_weak_encoder_get_encoder(failed)); }, 300ms));
	});
	tapeloop::test::failTestNvenc(true);
	REQUIRE(waitFor([&] { return capture.stats().state == CaptureState::Failed; }, 60s));
	capture.stop();
	REQUIRE(releasedEarly.wait_for(60s) == std::future_status::ready);
	CHECK_FALSE(releasedEarly.get());
	CHECK(waitFor([&] { return !OBSEncoderAutoRelease(obs_weak_encoder_get_encoder(failed)); }, 5s));
}

TEST_CASE_METHOD(ObsFixture, "a texture encoder that fails while it is stopped is not waited for longer",
		 "[obs][capture][texture-failure]")
{
	if (!tapeloop::test::kDisconnectsSeen) {
		SKIP("a texture encoder that failed can only be let go on Linux");
	}
	allowLostAllocations(tapeloop::test::kLostByTextureFailure);
	tapeloop::test::registerTestTextureNvenc();
	tapeloop::test::enableTestNvenc();
	CaptureSettings settings;
	settings.candidates = {{tapeloop::test::kNvencTextureId, "h264", Vendor::Nvidia, true}};
	OBSSourceAutoRelease pattern = createTestPattern(320, 180);
	// The stop asked for is lost, and the one that follows the failure is libobs's own.
	HeldStops stops([] {
		HeldStops::letGo();
		HeldStops::holdFailures();
		tapeloop::test::failTestNvenc(true);
	});
	SourceCapture::setStopTimeout(SourceCapture::kStopTimeout);
	SourceCapture capture;
	REQUIRE(capture.start(pattern, settings) == StartResult::Started);
	REQUIRE(waitFor([&] { return hasGops(capture, 1); }, 60s));

	LogCounter left("never stopped and was left as it is");
	const auto began = std::chrono::steady_clock::now();
	capture.stop();
	CHECK(std::chrono::steady_clock::now() - began < 1s);
	CHECK(capture.stats().state == CaptureState::Failed);
	CHECK(left.lines == 1);
	HeldStops::letGo();
	CHECK(HeldStops::endOutputs() == 1);
}

TEST_CASE_METHOD(ObsFixture, "a stop leaves libobs the view of a texture encoder that failed until it is done",
		 "[obs][capture][texture-failure]")
{
	if (!tapeloop::test::kDisconnectsSeen) {
		SKIP("the thread of a texture encoder that failed can only be held on Linux");
	}
	allowLostAllocations(tapeloop::test::kLostWithMix);
	tapeloop::test::registerTestTextureNvenc();
	tapeloop::test::enableTestNvenc();
	CaptureSettings settings;
	settings.candidates = {{tapeloop::test::kNvencTextureId, "h264", Vendor::Nvidia, true}};
	OBSSourceAutoRelease pattern = createTestPattern(320, 180);
	const auto fail = [] {
		HeldStops::letGo();
		HeldStops::holdMixLookup(50ms);
		tapeloop::test::failTestNvenc(true);
	};
	HeldStops stops(fail);
	SourceCapture::setStopTimeout(SourceCapture::kStopTimeout);
	SourceCapture capture;
	REQUIRE(capture.start(pattern, settings) == StartResult::Started);
	REQUIRE(waitFor([&] { return hasGops(capture, 1); }, 60s));
	LogCounter left("never stopped and was left as it is");

	SECTION("one that fails while it is stopped")
	{
		capture.stop();
	}
	SECTION("one whose output has ended when the wait for it is over")
	{
		const OBSOutputAutoRelease output = std::move(HeldStops::outputs().at(0));
		fail();
		REQUIRE(waitFor([&] { return capture.stats().state == CaptureState::Failed; }, 60s));
		REQUIRE(waitFor([&] { return !obs_output_active(output); }, 5s));
		capture.finishStop({});
	}
	CHECK(waitFor([] { return HeldStops::doneWithMix() == 1; }, 5s));
	CHECK(capture.stats().state == CaptureState::Stopped);
	CHECK(left.lines == 0);
}

TEST_CASE_METHOD(ObsFixture, "a texture encoder that failed a while ago is stopped without a wait",
		 "[obs][capture][texture-failure]")
{
	if (!tapeloop::test::kDisconnectsSeen) {
		SKIP("a texture encoder that failed can only be let go on Linux");
	}
	allowLostAllocations(tapeloop::test::kLostWithMix);
	tapeloop::test::registerTestTextureNvenc();
	tapeloop::test::enableTestNvenc();
	CaptureSettings settings;
	settings.candidates = {{tapeloop::test::kNvencTextureId, "h264", Vendor::Nvidia, true}};
	OBSSourceAutoRelease pattern = createTestPattern(320, 180);
	SourceCapture capture;
	REQUIRE(capture.start(pattern, settings) == StartResult::Started);
	REQUIRE(waitFor([&] { return hasGops(capture, 1); }, 60s));
	tapeloop::test::failTestNvenc(true);
	REQUIRE(waitFor([&] { return capture.stats().state == CaptureState::Failed; }, 60s));
	std::this_thread::sleep_for(SourceCapture::kFailedTextureViewTime);

	const auto began = std::chrono::steady_clock::now();
	capture.stop();
	CHECK(std::chrono::steady_clock::now() - began < SourceCapture::kFailedTextureViewTime);
	CHECK(capture.stats().state == CaptureState::Stopped);
}

TEST_CASE_METHOD(ObsFixture, "a capture gives up on an encoder that never stops", "[obs][capture]")
{
	// What it waits outside the tests, which shorten it.
	STATIC_CHECK(SourceCapture::kStopTimeout == 5s);
	STATIC_CHECK(SourceCapture::kFailedTextureStopTimeout == 250ms);
	tapeloop::test::enableTestNvenc();
	CaptureSettings settings;
	settings.candidates = {testEncoder(tapeloop::test::kNvencH264Id)};
	OBSSourceAutoRelease pattern = createTestPattern(320, 180);
	HeldStops stops;
	auto capture = std::make_unique<SourceCapture>();
	REQUIRE(capture->start(pattern, settings) == StartResult::Started);
	REQUIRE(waitFor([&] { return hasGops(*capture, 2); }, 60s));

	LogCounter said("never stopped and was left as it is");
	const auto before = std::chrono::steady_clock::now();
	capture->stop();
	const auto waited = std::chrono::steady_clock::now() - before;
	CHECK(waited >= 200ms);
	CHECK(waited < 3s);
	CHECK(said.lines == 1);

	// The source is let go of and the buffer keeps what it held. The encoder goes on, but
	// nothing it makes is stored any more.
	CHECK_FALSE(capture->active());
	CHECK_FALSE(capture->waiting());
	CHECK_FALSE(obs_source_showing(pattern));
	const tapeloop::obs::CaptureStats left = capture->stats();
	CHECK(left.state == CaptureState::Failed);
	CHECK_FALSE(left.encoderFailed);
	CHECK(left.buffer.gopCount >= 2);
	CHECK(capture->byteNeed() == 0);
	const auto frames = [] {
		const auto outputs = HeldStops::outputs();
		REQUIRE(outputs.size() == 1);
		CHECK(obs_output_active(outputs.front()));
		return obs_output_get_total_frames(outputs.front());
	};
	const int framesLeft = frames();
	REQUIRE(waitFor([&] { return frames() > framesLeft + 40; }, 30s));
	CHECK(capture->stats().buffer.newestTime == left.buffer.newestTime);
	CHECK(capture->stats().buffer.gopCount == left.buffer.gopCount);

	// Another stop has nothing left to wait for.
	capture->stop();
	CHECK(said.lines == 1);
	CHECK(capture->stats().state == CaptureState::Failed);

	// The capture starts again beside what it left, on the same buffer.
	HeldStops::letGo();
	REQUIRE(capture->start(pattern, settings) == StartResult::Started);
	CHECK(HeldStops::outputs().size() == 2);
	REQUIRE(waitFor([&] { return hasGops(*capture, 2); }, 60s));
	CHECK(capture->stats().state == CaptureState::Running);
	capture->stop();
	CHECK(capture->stats().state == CaptureState::Stopped);
	CHECK(HeldStops::outputs().size() == 1);
	const Clip clip = everything(*capture);
	Nanoseconds last = Nanoseconds::min();
	for (const auto &gop : clip.gops()) {
		for (const tapeloop::PacketRecord &packet : gop->packets()) {
			CHECK(packet.time > last);
			last = packet.time;
		}
	}

	// Nor does what the encoder says reach a capture that is gone, its failure included.
	capture.reset();
	const int framesGone = frames();
	REQUIRE(waitFor([&] { return frames() > framesGone + 5; }, 30s));
	OBSEncoderAutoRelease encoder = obs_encoder_get_ref(obs_output_get_video_encoder(HeldStops::outputs().front()));
	REQUIRE(obs_encoder_active(encoder));
	// libobs stops the output itself before it says so; with that held, the output going on
	// shows that it ignored the failure.
	const HeldStops again;
	tapeloop::test::failTestNvenc(true);
	CHECK(waitFor([&] { return !obs_encoder_active(encoder); }, 30s));
	encoder = nullptr;
	CHECK_FALSE(waitFor([] { return !obs_output_active(HeldStops::outputs().front()); }, 300ms));

	// Nothing else holds the source, which would close OBS at the next scene collection.
	OBSWeakSourceAutoRelease weak = obs_source_get_weak_source(pattern);
	pattern = nullptr;
	CHECK(waitFor([&] { return obs_weak_source_expired(weak); }, 5s));
	CHECK(HeldStops::endOutputs() == 1);
}

TEST_CASE_METHOD(ObsFixture, "a capture gives up while libobs holds its encoder's lock", "[obs][capture]")
{
	tapeloop::test::enableTestNvenc();
	CaptureSettings settings;
	settings.candidates = {testEncoder(tapeloop::test::kNvencH264Id)};
	OBSSourceAutoRelease pattern = createTestPattern(320, 180);
	HeldStops stops;
	HeldStops::letGo();
	SourceCapture capture;
	REQUIRE(capture.start(pattern, settings) == StartResult::Started);
	REQUIRE(waitFor([&] { return hasGops(capture, 1); }, 60s));

	// The thread of libobs that ends the output stays in the encoder's shutdown.
	tapeloop::test::holdTestNvencDestroy(true);
	capture.stop();
	CHECK(capture.stats().state == CaptureState::Failed);
	CHECK_FALSE(obs_source_showing(pattern));
	REQUIRE(capture.start(pattern, settings) == StartResult::Started);
	CHECK(waitFor([&] { return hasGops(capture, 1); }, 60s));

	tapeloop::test::holdTestNvencDestroy(false);
	capture.stop();
	CHECK(capture.stats().state == CaptureState::Stopped);
	CHECK(HeldStops::endOutputs() == 1);
}

TEST_CASE_METHOD(ObsFixture, "a capture output stores nothing more once it was left", "[obs][capture]")
{
	const uint8_t data[] = {0, 0, 0, 1, 0x65};
	for (int round = 0; round < 20; ++round) {
		CAPTURE(round);
		auto buffer = std::make_unique<tapeloop::SourceBuffer>(
			tapeloop::SourceBufferConfig{1s, 1 << 20, kFrameInterval});
		buffer->setCodecConfig(tapeloop::VideoCodec::H264, {});
		auto target = std::make_shared<tapeloop::obs::CaptureTarget>();
		target->buffer = buffer.get();
		obs_output_t *output = tapeloop::obs::createCaptureOutput("left", target);
		REQUIRE(output);

		std::atomic<int> packets{0};
		std::atomic<bool> done{false};
		std::thread encoder([&] {
			const obs_output_info info = tapeloop::obs::captureOutputInfo();
			encoder_packet packet = {};
			packet.data = const_cast<uint8_t *>(data);
			packet.size = sizeof(data);
			packet.keyframe = true;
			while (!done) {
				packet.pts = packet.dts = packets;
				packet.sys_dts_usec = packets * 33'333LL;
				info.encoded_packet(obs_obj_get_data(output), &packet);
				++packets;
			}
		});
		const bool storing = waitFor([&] { return packets > 100; }, 30s);
		tapeloop::obs::leaveCaptureOutput(output, nullptr, nullptr);
		buffer.reset();
		const int left = packets;
		const bool dropping = waitFor([&] { return packets > left + 100; }, 30s);
		done = true;
		encoder.join();
		CHECK(storing);
		CHECK(dropping);
		obs_output_release(output);
	}
}

TEST_CASE_METHOD(ObsFixture, "a capture notices when its source changes size", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	SourceCapture capture;
	REQUIRE(capture.start(pattern, {}) == StartResult::Started);
	CHECK(capture.sourceSizeMatches());

	OBSDataAutoRelease larger = obs_data_create();
	obs_data_set_int(larger, "width", 800);
	obs_data_set_int(larger, "height", 360);
	// Video sources apply settings on the next tick.
	obs_source_update(pattern, larger);
	CHECK(waitFor([&] { return !capture.sourceSizeMatches(); }, 5s));
	capture.stop();
	CHECK(capture.sourceSizeMatches());
}

TEST_CASE_METHOD(ObsFixture, "a source without a size is shown and waited for", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(0, 0);
	SourceCapture capture;
	CHECK(capture.start(pattern, {}) == StartResult::NoSourceSize);
	CHECK_FALSE(capture.active());
	CHECK(capture.waiting());
	CHECK(capture.stats().state == CaptureState::Waiting);
	CHECK(obs_source_showing(pattern));
	CHECK(capture.buffer() == nullptr);

	// A second try while waiting holds the source once, not twice.
	CHECK(capture.start(pattern, {}) == StartResult::NoSourceSize);
	capture.stop();
	CHECK_FALSE(obs_source_showing(pattern));
	CHECK(capture.stats().state == CaptureState::Stopped);
}

TEST_CASE_METHOD(ObsFixture, "a capture waiting for a size starts on the view it already has", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(0, 0);
	SourceCapture capture;
	REQUIRE(capture.start(pattern, {}) == StartResult::NoSourceSize);

	OBSDataAutoRelease sized = obs_data_create();
	obs_data_set_int(sized, "width", 640);
	obs_data_set_int(sized, "height", 360);
	obs_source_update(pattern, sized);
	REQUIRE(waitFor([&] { return obs_source_get_width(pattern) == 640; }, 5s));
	REQUIRE(capture.start(pattern, {}) == StartResult::Started);
	CHECK_FALSE(capture.waiting());
	CHECK(waitFor([&] { return hasGops(capture, 1); }, 60s));
	capture.stop();
	CHECK_FALSE(obs_source_showing(pattern));
}

TEST_CASE_METHOD(ObsFixture, "a waiting capture lets go of its source when it cannot start", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(0, 0);
	SourceCapture capture;
	REQUIRE(capture.start(pattern, {}) == StartResult::NoSourceSize);

	OBSDataAutoRelease huge = obs_data_create();
	obs_data_set_int(huge, "width", 20000);
	obs_data_set_int(huge, "height", 360);
	obs_source_update(pattern, huge);
	REQUIRE(waitFor([&] { return obs_source_get_width(pattern) == 20000; }, 5s));
	CHECK(capture.start(pattern, {}) == StartResult::SourceTooLarge);
	CHECK_FALSE(capture.waiting());
	CHECK_FALSE(obs_source_showing(pattern));
}

TEST_CASE_METHOD(ObsFixture, "a restart keeps the buffer only when asked", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	SourceCapture capture;
	REQUIRE(capture.start(pattern, {}) == StartResult::Started);
	REQUIRE(waitFor([&] { return hasGops(capture, 2); }, 60s));
	capture.stop();
	const tapeloop::SourceBufferStats before = capture.stats().buffer;
	const tapeloop::SourceBuffer *buffer = capture.buffer();

	// A new size changes the output size and the byte budget; the buffer stays.
	OBSDataAutoRelease smaller = obs_data_create();
	obs_data_set_int(smaller, "width", 320);
	obs_data_set_int(smaller, "height", 180);
	obs_source_update(pattern, smaller);
	REQUIRE(waitFor([&] { return obs_source_get_width(pattern) == 320; }, 5s));

	REQUIRE(capture.start(pattern, {}, true) == StartResult::Started);
	CHECK(capture.buffer() == buffer);
	CHECK(capture.stats().outputSize == FrameSize{320, 180});
	REQUIRE(waitFor([&] { return capture.stats().buffer.newestTime > before.newestTime + 1s; }, 60s));
	capture.stop();
	const tapeloop::SourceBufferStats kept = capture.stats().buffer;
	CHECK(kept.oldestTime == before.oldestTime);
	CHECK(kept.discontinuities == 1);

	REQUIRE(capture.start(pattern, {}) == StartResult::Started);
	REQUIRE(waitFor([&] { return hasGops(capture, 1); }, 60s));
	capture.stop();
	CHECK(capture.stats().buffer.oldestTime > kept.newestTime);
	CHECK(capture.stats().buffer.discontinuities == 0);
}

TEST_CASE_METHOD(ObsFixture, "a source larger than a view allows is refused and OBS keeps working", "[obs][capture]")
{
	OBSSourceAutoRelease huge = createTestPattern(20000, 360);
	SourceCapture refused;
	CHECK(refused.start(huge, {}) == StartResult::SourceTooLarge);
	CHECK_FALSE(refused.active());

	OBSSourceAutoRelease pattern = createTestPattern(320, 180);
	SourceCapture capture;
	REQUIRE(capture.start(pattern, {}) == StartResult::Started);
	CHECK(waitFor([&] { return hasGops(capture, 1); }, 30s));
	capture.stop();
}

TEST_CASE_METHOD(ObsFixture, "a start that fails leaves the buffer as it was", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	SourceCapture capture;
	REQUIRE(capture.start(pattern, {}) == StartResult::Started);
	REQUIRE(waitFor([&] { return hasGops(capture, 2); }, 60s));
	capture.stop();
	const tapeloop::SourceBufferStats before = capture.stats().buffer;

	CaptureSettings failing;
	failing.candidates = {testEncoder(tapeloop::test::kFailingEncoderId)};
	CHECK(capture.start(pattern, failing) == StartResult::NoEncoder);
	CHECK(capture.stats().buffer.gopCount == before.gopCount);
	CHECK(capture.stats().buffer.newestTime == before.newestTime);

	CaptureSettings longer;
	longer.bufferLength = 120s;
	longer.candidates = failing.candidates;
	const tapeloop::SourceBuffer *buffer = capture.buffer();
	CHECK(capture.start(pattern, longer) == StartResult::NoEncoder);
	CHECK(capture.buffer() == buffer);
	CHECK(capture.stats().buffer.gopCount == before.gopCount);
}

TEST_CASE_METHOD(ObsFixture, "a new buffer length needs a new buffer even when keeping it", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	SourceCapture capture;
	REQUIRE(capture.start(pattern, {}) == StartResult::Started);
	REQUIRE(waitFor([&] { return hasGops(capture, 1); }, 60s));
	capture.stop();
	const tapeloop::SourceBuffer *buffer = capture.buffer();

	CaptureSettings longer;
	longer.bufferLength = 120s;
	REQUIRE(capture.start(pattern, longer, true) == StartResult::Started);
	CHECK(capture.buffer() != buffer);
	CHECK(capture.stats().buffer.gopCount <= 1);
	capture.stop();
}

TEST_CASE_METHOD(ObsFixture, "a capture outlives the reference to a removed source", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	OBSWeakSourceAutoRelease weak = obs_source_get_weak_source(pattern);
	SourceCapture capture;
	REQUIRE(capture.start(pattern, {}) == StartResult::Started);
	pattern = nullptr;

	// The view lets go of a removed source when it next renders.
	{
		OBSSourceAutoRelease strong = obs_weak_source_get_source(weak);
		obs_source_remove(strong);
	}
	REQUIRE(waitFor([&] { return obs_weak_source_expired(weak); }, 5s));
	CHECK(capture.sourceSizeMatches());
	capture.stop();
}

TEST_CASE_METHOD(ObsFixture, "a waiting capture lets go of its source when it is too small to encode", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(0, 0);
	SourceCapture capture;
	REQUIRE(capture.start(pattern, {}) == StartResult::NoSourceSize);

	OBSDataAutoRelease tiny = obs_data_create();
	obs_data_set_int(tiny, "width", 1);
	obs_data_set_int(tiny, "height", 1);
	obs_source_update(pattern, tiny);
	REQUIRE(waitFor([&] { return obs_source_get_width(pattern) == 1; }, 5s));
	CHECK(capture.start(pattern, {}) == StartResult::NoOutputSize);
	CHECK_FALSE(capture.waiting());
	CHECK_FALSE(obs_source_showing(pattern));
}
