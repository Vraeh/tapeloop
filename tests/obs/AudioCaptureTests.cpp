// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "AacAudio.hpp"
#include "AllocationCounter.hpp"
#include "AudioFeed.hpp"
#include "BusyAudio.hpp"
#include "LogCounter.hpp"
#ifdef __linux__
#include "NoNewThreads.hpp"
#endif
#include "ObsFixture.hpp"
#include "TestPattern.hpp"

#include "core/AudioIntake.hpp"
#include "core/AudioRing.hpp"
#include "core/CapturedAudio.hpp"
#include "core/RawAudioRing.hpp"
#include "obs/AudioCapture.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <obs.hpp>
#include <util/platform.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AudioFormat;
using tapeloop::AudioIntakeStats;
using tapeloop::AudioRing;
using tapeloop::Nanoseconds;
using tapeloop::RawAudioPacket;
using tapeloop::RawAudioRing;
using tapeloop::obs::captureAudio;
using tapeloop::obs::mixFormat;
using tapeloop::test::AudioFeed;
using tapeloop::test::createBusyAudio;
using tapeloop::test::LiveBytes;
using tapeloop::test::LogCounter;
using tapeloop::test::ObsFixture;
using tapeloop::test::waitFor;

namespace {

constexpr AudioFormat kStereo{48000, 2, 2};

// Where the audio of the capture is kept, which goes after it.
struct Kept {
	AudioRing kept;
};
class AudioCapture : public Kept, public tapeloop::obs::AudioCapture {
public:
	AudioCapture() : tapeloop::obs::AudioCapture(kept, tapeloop::test::makeAacEncoder) {}
};

constexpr const char *kStarted = "Capturing the audio of";
constexpr const char *kFailed = "Could not start capturing the audio of";

Nanoseconds obsClock() noexcept
{
	return Nanoseconds(static_cast<int64_t>(os_gettime_ns()));
}

OBSSourceAutoRelease createMic(const char *name = "Mic")
{
	return obs_source_create(tapeloop::test::kSilenceId, name, nullptr, nullptr);
}

// Whether the capture has counted this many packets, and no more.
bool counts(const AudioCapture &capture, uint64_t packets)
{
	const bool reached = waitFor(
		[&] {
			const std::optional<AudioIntakeStats> stats = capture.stats();
			return stats && stats->packets >= packets;
		},
		20s);
	return reached && capture.stats()->packets == packets;
}

// A source on its way out whose own destroy does not come back, as a capture card's that is
// slow to close, or one that waits for the UI thread. libobs destroys one source after
// another, so those let go of after it stay on their way out.
class HeldDestruction {
public:
	HeldDestruction()
	{
		obs_source_info info = {};
		info.id = "tapeloop_test_held";
		info.type = OBS_SOURCE_TYPE_INPUT;
		info.output_flags = OBS_SOURCE_AUDIO;
		info.get_name = [](void *) {
			return "Tapeloop test held";
		};
		info.create = [](obs_data_t *, obs_source_t *) -> void * {
			return creating_;
		};
		info.destroy = [](void *data) {
			static_cast<HeldDestruction *>(data)->wait();
		};
		obs_register_source(&info);
		creating_ = this;
		OBSSourceAutoRelease held = obs_source_create(info.id, "Held", nullptr, nullptr);
		held = nullptr;
		if (!waitFor([this] { return started_.load(); }, 20s)) {
			throw std::runtime_error("libobs does not destroy the source");
		}
	}
	~HeldDestruction()
	{
		release();
		obs_wait_for_destroy_queue();
	}

	HeldDestruction(const HeldDestruction &) = delete;
	HeldDestruction &operator=(const HeldDestruction &) = delete;

	void release()
	{
		if (!released_) {
			released_ = true;
			release_.set_value();
		}
	}
	// Whether nothing waited for it so far.
	bool holding() const { return !released_ && !gaveUp_; }

private:
	// With a limit, so that what waits for it fails its test and does not hang.
	void wait()
	{
		started_ = true;
		gaveUp_ = release_.get_future().wait_for(60s) == std::future_status::timeout;
	}

	static inline HeldDestruction *creating_ = nullptr;
	std::promise<void> release_;
	bool released_ = false;
	std::atomic<bool> started_{false};
	std::atomic<bool> gaveUp_{false};
};

// A capture callback that holds up the thread it runs on, with every callback of the source
// that was there before it still to run.
class HeldCallback {
public:
	explicit HeldCallback(obs_source_t *source) { obs_source_add_audio_capture_callback(source, hold, this); }

	HeldCallback(const HeldCallback &) = delete;
	HeldCallback &operator=(const HeldCallback &) = delete;

	bool running() const { return running_; }
	void release() { release_.set_value(); }

private:
	static void hold(void *param, obs_source_t *, const audio_data *, bool)
	{
		auto *held = static_cast<HeldCallback *>(param);
		held->running_ = true;
		held->release_.get_future().wait();
	}

	std::promise<void> release_;
	std::atomic<bool> running_{false};
};

// Makes a call on a thread of its own, and returns once that thread is about to make it.
std::future<void> startCall(std::function<void()> call)
{
	std::promise<void> starting;
	const std::future<void> started = starting.get_future();
	std::future<void> ended =
		std::async(std::launch::async, [call = std::move(call), starting = std::move(starting)]() mutable {
			starting.set_value();
			call();
		});
	started.wait();
	return ended;
}

// Sends what libobs does when it destroys the source, which here is still alive.
void signalDestroy(obs_source_t *source)
{
	calldata_t params = {};
	calldata_set_ptr(&params, "source", source);
	signal_handler_signal(obs_source_get_signal_handler(source), "destroy", &params);
	calldata_free(&params);
}

// On the thread libobs destroys sources on, after those already on their way out.
void runWhereSourcesEnd(std::function<void()> task)
{
	obs_queue_task(
		OBS_TASK_DESTROY, [](void *param) { (*static_cast<std::function<void()> *>(param))(); }, &task, true);
}

// The graphics thread holds every source while it ticks them, for up to a frame.
bool expires(obs_weak_source_t *weak)
{
	return waitFor([&] { return obs_weak_source_expired(weak); }, 20s);
}

bool capturesSome(const AudioCapture &capture)
{
	return waitFor(
		[&] {
			const std::optional<AudioIntakeStats> stats = capture.stats();
			return stats && stats->packets > 0;
		},
		20s);
}

// Another moment of the sending thread and of the audio thread's 20 ms for each round.
void pauseFor(int round)
{
	std::this_thread::sleep_for(std::chrono::microseconds(round * 379 % 23000));
}

// Runs both at once, the second on a thread of its own, one or the other ahead.
void race(int round, const std::function<void()> &here, const std::function<void()> &there)
{
	std::atomic<bool> ready{false};
	std::thread other([&] {
		ready = true;
		std::this_thread::sleep_for(std::chrono::microseconds(round % 3 * 20));
		there();
	});
	while (!ready) {
		std::this_thread::yield();
	}
	std::this_thread::sleep_for(std::chrono::microseconds(round / 3 % 3 * 20));
	here();
	other.join();
}

} // namespace

TEST_CASE_METHOD(ObsFixture, "the audio callback hands over each packet as the source gave it", "[obs][audio]")
{
	OBSSourceAutoRelease mic = createMic();
	const Nanoseconds offset = GENERATE(0ms, 120ms, -80ms);
	obs_source_set_sync_offset(mic, offset.count());
	// The samples come whole from a muted source too.
	obs_source_set_muted(mic, GENERATE(false, true));
	RawAudioRing ring(kStereo);
	obs_source_add_audio_capture_callback(mic, captureAudio, &ring);

	AudioFeed feed(mic, kStereo, 1s);
	std::vector<uint64_t> stamps;
	std::vector<Nanoseconds> clock{obsClock()};
	for (int i = 0; i < 3; ++i) {
		std::fill(feed.samples().begin(), feed.samples().end(), static_cast<float>(i + 1) / 8);
		stamps.push_back(feed.stamp());
		// The second has no frames, and what it says about the buffer is still true.
		if (i == 1) {
			feed.pushEmpty();
		} else {
			feed.push();
		}
		clock.push_back(obsClock());
	}
	obs_source_remove_audio_capture_callback(mic, captureAudio, &ring);

	for (size_t i = 0; i < stamps.size(); ++i) {
		CAPTURE(i);
		const RawAudioPacket *packet = ring.front();
		REQUIRE(packet);
		CHECK(packet->captured.format == kStereo);
		CHECK(packet->captured.frames == (i == 1 ? 0 : feed.frames()));
		CHECK(packet->captured.rawTime == stamps[i]);
		CHECK(packet->captured.arrival >= clock[i]);
		CHECK(packet->captured.arrival <= clock[i + 1]);
		CHECK(packet->captured.syncOffset == offset);
		// No tick has got to the audio, so the buffer still starts with the first packet.
		CHECK(packet->captured.bufferStart == Nanoseconds(static_cast<int64_t>(stamps[0])) + offset);
		CHECK_FALSE(packet->samplesLost);
		for (uint32_t channel = 0; channel < kStereo.channels; ++channel) {
			std::vector<float> samples(feed.frames());
			CHECK(ring.copySamples(channel, 0, samples) == packet->captured.frames);
			CHECK(std::count(samples.begin(), samples.end(), static_cast<float>(i + 1) / 8) ==
			      packet->captured.frames);
		}
		ring.pop();
	}
	CHECK_FALSE(ring.front());
}

TEST_CASE_METHOD(ObsFixture, "the audio callback allocates nothing", "[obs][audio]")
{
	if (!tapeloop::test::kAllocationHooks) {
		SKIP("allocations cannot be counted in this build");
	}
	OBSSourceAutoRelease mic = createMic();
	RawAudioRing ring(kStereo);
	obs_source_add_audio_capture_callback(mic, captureAudio, &ring);
	AudioFeed feed(mic);
	feed.push();
	size_t allocations = 0;
	{
		const tapeloop::test::AllocationCounter counter;
		feed.pushEmpty();
		// Past what the ring holds, so also while it has no room.
		feed.push(static_cast<int>(ring.frameCapacity() / feed.frames()) + 10);
		allocations = counter.count();
	}
	obs_source_remove_audio_capture_callback(mic, captureAudio, &ring);
	CHECK(allocations == 0);
	CHECK(ring.losses().samples > 0);
}

TEST_CASE_METHOD(ObsFixture, "the audio is captured in the format of the mix", "[obs][audio]")
{
	const AudioFormat format = GENERATE(kStereo, AudioFormat{44100, 2, 2}, AudioFormat{48000, 8, 8});
	obs_audio_info audio = {format.sampleRate, static_cast<speaker_layout>(format.layout)};
	REQUIRE(obs_reset_audio(&audio));
	CHECK(mixFormat() == format);

	OBSSourceAutoRelease mic = createMic();
	AudioCapture capture;
	capture.follow(mic);
	// At another rate the packets would end a millisecond off where the next begins, which
	// adds up to a new place in the program within a second.
	AudioFeed feed(mic, format);
	feed.push(120);
	REQUIRE(counts(capture, 120));
	CHECK(capture.stats()->frames == uint64_t{120} * feed.frames());
	CHECK(capture.stats()->runs == 1);
	CHECK(capture.stats()->discontinuities == 1);
	CHECK(capture.stats()->losses.samples == 0);
}

TEST_CASE_METHOD(ObsFixture, "the audio capture moves from source to source", "[obs][audio]")
{
	OBSSourceAutoRelease mic = createMic("Mic");
	OBSSourceAutoRelease desktop = createMic("Desktop");
	AudioFeed fromMic(mic);
	AudioFeed fromDesktop(desktop);
	const LogCounter started(kStarted);
	AudioCapture capture;
	capture.setBuffersRunning(true);
	CHECK_FALSE(capture.stats());
	capture.follow(nullptr);
	CHECK_FALSE(capture.stats());
	CHECK(started.lines == 0);

	capture.follow(mic);
	CHECK(started.lines == 1);
	CHECK(started.lastHolds("'Mic'"));
	fromMic.push(2);
	fromDesktop.push();
	REQUIRE(counts(capture, 2));

	// Asked for again it stays as it is: a second callback would count each packet twice.
	capture.follow(mic);
	CHECK(started.lines == 1);
	fromMic.push(2);
	REQUIRE(counts(capture, 4));
	CHECK(capture.stats()->runs == 1);

	capture.follow(desktop);
	CHECK(started.lines == 2);
	CHECK(started.lastHolds("'Desktop'"));
	fromMic.push(5);
	fromDesktop.push();
	REQUIRE(counts(capture, 5));
	CHECK(capture.stats()->runs == 2);

	// None for now, with what was counted kept.
	capture.follow(nullptr);
	fromMic.push(5);
	fromDesktop.push(5);
	capture.follow(mic);
	fromMic.push();
	REQUIRE(counts(capture, 6));
	CHECK(capture.stats()->runs == 3);

	capture.stop();
	CHECK_FALSE(capture.stats());
	fromMic.push();
	fromDesktop.push();
	capture.stop();

	// From nothing again.
	capture.follow(mic);
	fromMic.push();
	REQUIRE(counts(capture, 1));
	CHECK(capture.stats()->runs == 1);
}

TEST_CASE_METHOD(ObsFixture, "the end of a source left before does not touch the next", "[obs][audio]")
{
	OBSSourceAutoRelease before = createMic("Before");
	OBSSourceAutoRelease mic = createMic();
	const LogCounter started(kStarted);
	AudioCapture capture;
	capture.setBuffersRunning(true);
	capture.follow(before);
	capture.follow(mic);
	before = nullptr;
	obs_wait_for_destroy_queue();

	capture.follow(mic);
	CHECK(started.lines == 2);
	AudioFeed(mic).push(2);
	CHECK(counts(capture, 2));
	CHECK(capture.stats()->runs == 1);
}

TEST_CASE_METHOD(ObsFixture, "a removed source is captured no longer while something holds it", "[obs][audio]")
{
	OBSSourceAutoRelease mic = createMic();
	AudioFeed feed(mic);
	AudioCapture capture;
	capture.follow(mic);
	feed.push();
	REQUIRE(counts(capture, 1));

	obs_source_remove(mic);
	capture.follow(mic);
	feed.push(3);
	OBSSourceAutoRelease next = createMic("Next");
	capture.follow(next);
	AudioFeed(next).push();
	CHECK(counts(capture, 2));
	capture.stop();
	capture.follow(mic);
	CHECK_FALSE(capture.stats());
}

TEST_CASE_METHOD(ObsFixture, "the audio capture keeps no source alive", "[obs][audio]")
{
	AudioCapture capture;
	// Often enough that a source gets the address of one before it, which must not pass for
	// the one the callback is on.
	for (uint64_t i = 1; i <= 20; ++i) {
		OBSSourceAutoRelease mic = createMic();
		OBSWeakSourceAutoRelease weak = obs_source_get_weak_source(mic);
		capture.follow(mic);
		AudioFeed(mic).push();
		REQUIRE(counts(capture, i));
		CHECK(capture.stats()->runs == i);
		mic = nullptr;
		CHECK(expires(weak));
		obs_wait_for_destroy_queue();
		if (i % 2 == 0) {
			capture.follow(nullptr);
		}
	}
	CHECK(capture.stats()->losses.packets == 0);
	// The last one is gone by now.
	capture.stop();
	CHECK_FALSE(capture.stats());
}

TEST_CASE_METHOD(ObsFixture, "the audio capture does not wait for a source on its way out", "[obs][audio]")
{
	OBSSourceAutoRelease mic = createMic();
	OBSSourceAutoRelease next = createMic("Next");
	HeldDestruction held;
	auto capture = std::make_unique<AudioCapture>();
	capture->follow(mic);
	AudioFeed(mic).push();
	REQUIRE(counts(*capture, 1));
	mic = nullptr;

	SECTION("to stop")
	{
		capture->stop();
		CHECK_FALSE(capture->stats());
		// Nor does what is left of it get in the way of the next run.
		capture->follow(next);
		AudioFeed(next).push();
		CHECK(counts(*capture, 1));
	}
	SECTION("to go")
	{
		capture.reset();
	}
	SECTION("to move to the next")
	{
		capture->follow(next);
		AudioFeed(next).push(2);
		CHECK(counts(*capture, 3));
		CHECK(capture->stats()->runs == 2);
	}
	SECTION("to be on none")
	{
		capture->follow(nullptr);
		CHECK(capture->stats()->packets == 1);
	}
	CHECK(held.holding());

	// The end of the source, when it comes, does not reach the capture either.
	held.release();
	obs_wait_for_destroy_queue();
	if (capture) {
		const uint64_t before = capture->stats() ? capture->stats()->packets : 0;
		capture->follow(next);
		AudioFeed(next).push();
		CHECK(counts(*capture, before + 1));
	}
}

TEST_CASE_METHOD(ObsFixture, "a callback under way on a source on its way out ends before the capture stops",
		 "[obs][audio]")
{
	OBSSourceAutoRelease mic = createMic();
	OBSWeakSourceAutoRelease weak = obs_source_get_weak_source(mic);
	HeldDestruction destruction;
	AudioCapture capture;
	capture.follow(mic);
	HeldCallback callback(mic);
	std::thread sending([source = mic.Get()] { AudioFeed(source).push(); });
	REQUIRE(waitFor([&] { return callback.running(); }, 20s));
	// Nothing left to ask a reference of, and libobs cannot get to the callbacks either.
	std::thread releasing([&] { mic = nullptr; });
	REQUIRE(expires(weak));

	std::atomic<bool> released{false};
	std::thread releaser([&] {
		os_sleep_ms(50);
		released = true;
		callback.release();
	});
	capture.stop();
	CHECK(released);
	CHECK(destruction.holding());
	releaser.join();
	sending.join();
	releasing.join();
}

TEST_CASE_METHOD(ObsFixture, "a source is not destroyed while the capture takes its callback off", "[obs][audio]")
{
	bool early = true;
	for (int round = 0; early && round < 20; ++round) {
		OBSSourceAutoRelease mic = createMic();
		AudioCapture capture;
		capture.follow(mic);
		HeldCallback callback(mic);
		std::thread sending([source = mic.Get()] { AudioFeed(source).push(); });
		REQUIRE(waitFor([&] { return callback.running(); }, 20s));

		// The callback under way keeps stop() inside libobs, which is using the source.
		std::future<void> stopped = startCall([&] { capture.stop(); });
		os_sleep_ms(20);
		std::future<void> ended = startCall([source = mic.Get()] { signalDestroy(source); });
		const bool waited = ended.wait_for(200ms) == std::future_status::timeout;
		// One that came before stop() got that far left it nothing to wait for, and says
		// nothing about this.
		early = !waited && stopped.wait_for(20s) == std::future_status::ready;
		CHECK((waited || early));
		callback.release();
		sending.join();
		stopped.get();
		ended.get();

		// The real one, which the capture no longer listens to.
		mic = nullptr;
		obs_wait_for_destroy_queue();
	}
	CHECK_FALSE(early);
}

TEST_CASE_METHOD(ObsFixture, "nothing is kept for a source left once it is destroyed", "[obs][audio]")
{
	if (!tapeloop::test::kAllocationHooks) {
		SKIP("allocations cannot be counted in this build");
	}
	OBSSourceAutoRelease mic = createMic();
	AudioCapture capture;
	// The thread is there from the first source on.
	capture.follow(mic);
	capture.follow(nullptr);

	std::function<void()> comeAndGo;
	SECTION("before its end")
	{
		comeAndGo = [&] {
			capture.follow(mic);
			capture.follow(nullptr);
			mic = nullptr;
		};
	}
	SECTION("on its way out")
	{
		comeAndGo = [&] {
			const HeldDestruction held;
			capture.follow(mic);
			mic = nullptr;
			capture.follow(nullptr);
		};
	}
	SECTION("after its end")
	{
		comeAndGo = [&] {
			capture.follow(mic);
			mic = nullptr;
			obs_wait_for_destroy_queue();
			capture.follow(nullptr);
		};
	}

	// What is allocated on this thread may be freed on the other.
	std::optional<LiveBytes> there;
	runWhereSourcesEnd([&] { there.emplace(); });
	int64_t kept = 0;
	{
		const LiveBytes here;
		comeAndGo();
		kept = here.bytes();
	}
	CHECK(waitFor(
		[&] {
			int64_t bytes = 0;
			runWhereSourcesEnd([&] { bytes = there->bytes(); });
			return kept + bytes == 0;
		},
		20s));
	runWhereSourcesEnd([&] { there.reset(); });
}

TEST_CASE_METHOD(ObsFixture, "the audio capture leaves a source that never stops sending", "[obs][audio]")
{
	tapeloop::test::registerBusyAudio();
	OBSSourceAutoRelease next = createBusyAudio("Next");
	AudioCapture capture;

	SECTION("to stop and start again")
	{
		OBSSourceAutoRelease mic = createBusyAudio("Busy");
		for (int round = 0; round < 60; ++round) {
			capture.follow(mic);
			pauseFor(round);
			capture.stop();
			CHECK_FALSE(capture.stats());
		}
		capture.follow(mic);
		CHECK(capturesSome(capture));
	}
	SECTION("for another and back")
	{
		OBSSourceAutoRelease mic = createBusyAudio("Busy");
		for (int round = 0; round < 60; ++round) {
			capture.follow(round % 2 == 0 ? mic.Get() : next.Get());
			pauseFor(round);
		}
		CHECK(capturesSome(capture));
	}
	SECTION("for none and back")
	{
		OBSSourceAutoRelease mic = createBusyAudio("Busy");
		for (int round = 0; round < 60; ++round) {
			capture.follow(mic);
			pauseFor(round);
			capture.follow(nullptr);
		}
		capture.follow(mic);
		CHECK(capturesSome(capture));
	}
	SECTION("because it is removed")
	{
		for (int round = 0; round < 40; ++round) {
			OBSSourceAutoRelease mic = createBusyAudio("Busy");
			capture.follow(mic);
			pauseFor(round);
			race(round, [&] { capture.follow(mic); }, [&] { obs_source_remove(mic); });
			capture.follow(round % 2 == 0 ? next.Get() : nullptr);
		}
	}
	SECTION("while its last reference goes")
	{
		for (int round = 0; round < 120; ++round) {
			OBSSourceAutoRelease mic = createBusyAudio("Busy");
			OBSWeakSourceAutoRelease weak = obs_source_get_weak_source(mic);
			capture.follow(mic);
			pauseFor(round);
			const auto leave = [&] {
				if (round % 3 == 0) {
					capture.stop();
				} else {
					capture.follow(round % 3 == 1 ? next.Get() : nullptr);
				}
			};
			race(round, leave, [&] { mic = nullptr; });
			CHECK(expires(weak));
		}
		capture.stop();
		capture.follow(next);
		CHECK(capturesSome(capture));
	}
	capture.stop();
	CHECK_FALSE(capture.stats());
}

TEST_CASE_METHOD(ObsFixture, "an audio capture that cannot start says so once and tries again", "[obs][audio]")
{
	OBSSourceAutoRelease mic = createMic();
	AudioFeed feed(mic);
	const LogCounter started(kStarted);
	const LogCounter failed(kFailed);
	AudioCapture capture;
	capture.setBuffersRunning(true);

	const auto follow = [&](int times) {
		for (int i = 0; i < times; ++i) {
			capture.follow(mic);
			CHECK_FALSE(capture.stats());
		}
	};
	SECTION("without audio in OBS")
	{
		REQUIRE(removeAudio());
		CHECK_FALSE(mixFormat().valid());
		follow(3);
		obs_audio_info audio = {48000, SPEAKERS_STEREO};
		REQUIRE(obs_reset_audio(&audio));
	}
	SECTION("without memory")
	{
		if (!tapeloop::test::kAllocationFailures) {
			SKIP("allocations cannot be made to fail in this build");
		}
		for (size_t i = 0; i < 3; ++i) {
			const tapeloop::test::AllocationFailure failure(i);
			follow(1);
			CHECK(failure.triggered());
		}
	}
#ifdef __linux__
	SECTION("without threads")
	{
		const tapeloop::test::NoNewThreads none;
		follow(3);
	}
#endif
	CHECK(started.lines == 0);
	CHECK(failed.lines == 1);
	CHECK(failed.lastHolds("'Mic'"));

	capture.follow(mic);
	CHECK(started.lines == 1);
	feed.push();
	CHECK(counts(capture, 1));

	// It is news again in the next run of the buffers.
	capture.stop();
	REQUIRE(removeAudio());
	follow(2);
	CHECK(failed.lines == 1);
	capture.setBuffersRunning(true);
	follow(2);
	CHECK(failed.lines == 2);
	capture.setBuffersRunning(false);
	follow(2);
	capture.setBuffersRunning(true);
	follow(2);
	CHECK(failed.lines == 3);

	AudioCapture early;
	early.follow(mic);
	CHECK_FALSE(early.stats());
	CHECK(failed.lines == 3);
}

TEST_CASE_METHOD(ObsFixture, "the captured source is logged only while the buffers run", "[obs][audio]")
{
	OBSSourceAutoRelease mic = createMic();
	OBSSourceAutoRelease desktop = createMic("Desktop");
	const LogCounter started(kStarted);
	AudioCapture capture;
	capture.follow(mic);
	capture.follow(desktop);
	capture.follow(mic);
	CHECK(started.lines == 0);

	// The capture that was there before the buffers is said as they start.
	for (int run = 1; run <= 2; ++run) {
		capture.setBuffersRunning(true);
		capture.follow(mic);
		CHECK(started.lines == run);
		CHECK(started.lastHolds("'Mic'"));
		capture.setBuffersRunning(true);
		capture.follow(mic);
		capture.setBuffersRunning(false);
		capture.follow(mic);
		CHECK(started.lines == run);
	}
	AudioFeed(mic).push();
	CHECK(counts(capture, 1));
	CHECK(capture.stats()->runs == 1);
}

TEST_CASE_METHOD(ObsFixture, "audio lost while the buffers run is logged once, after their end", "[obs][audio]")
{
	OBSSourceAutoRelease mic = createMic();
	AudioFeed feed(mic);
	const LogCounter gaps("The replay audio has gaps");
	const LogCounter notKept("could not be kept");
	auto capture = std::make_unique<AudioCapture>();
	capture->follow(mic);
	const auto lost = [&] {
		return capture->stats()->losses.total();
	};
	// More at once than the ring holds, until the thread is too late for some of it.
	const auto lose = [&] {
		const uint64_t before = lost();
		REQUIRE(waitFor(
			[&] {
				feed.push(300);
				return lost() != before;
			},
			20s));
		return lost() - before;
	};

	lose();
	capture->setBuffersRunning(true);
	capture->setBuffersRunning(false);
	lose();
	CHECK(gaps.lines == 0);

	capture->setBuffersRunning(true);
	const std::string packets = ": " + std::to_string(lose()) + " packets";
	CHECK(gaps.lines == 0);
	const auto logged = [&] {
		capture->follow(mic);
		return gaps.lines != 0;
	};
	SECTION("the buffers stop")
	{
		capture->setBuffersRunning(false);
		// Not part of the run, though it comes before the line.
		lose();
		CHECK(waitFor(logged, 20s));
	}
	SECTION("the buffers stop and start again")
	{
		capture->setBuffersRunning(false);
		capture->setBuffersRunning(true);
		capture->follow(mic);
		capture->setBuffersRunning(false);
		CHECK(waitFor(logged, 20s));
	}
	SECTION("the buffers start again a moment later")
	{
		CHECK(waitFor(
			[&] {
				capture->setBuffersRunning(false);
				std::this_thread::sleep_for(50ms);
				capture->setBuffersRunning(true);
				return gaps.lines != 0;
			},
			20s));
	}
	SECTION("the capture stops")
	{
		capture->stop();
	}
	SECTION("the capture goes")
	{
		capture.reset();
	}
	CHECK(gaps.lines == 1);
	CHECK(gaps.lastHolds(packets.c_str()));
	if (capture) {
		capture->setBuffersRunning(true);
		capture->follow(mic);
	}
	capture.reset();
	CHECK(gaps.lines == 1);
	// They were lost before anything could be kept of them.
	CHECK(notKept.lines == 0);
}
