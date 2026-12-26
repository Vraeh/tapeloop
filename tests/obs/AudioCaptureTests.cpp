// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "AllocationCounter.hpp"
#include "AudioFeed.hpp"
#include "LogCounter.hpp"
#ifdef __linux__
#include "NoNewThreads.hpp"
#endif
#include "ObsFixture.hpp"
#include "TestPattern.hpp"

#include "core/AudioIntake.hpp"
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
#include <future>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AudioFormat;
using tapeloop::AudioIntakeStats;
using tapeloop::Nanoseconds;
using tapeloop::RawAudioPacket;
using tapeloop::RawAudioRing;
using tapeloop::obs::AudioCapture;
using tapeloop::obs::captureAudio;
using tapeloop::obs::mixFormat;
using tapeloop::test::AudioFeed;
using tapeloop::test::LogCounter;
using tapeloop::test::ObsFixture;
using tapeloop::test::waitFor;

namespace {

constexpr AudioFormat kStereo{48000, 2, 2};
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

// Holds up the thread libobs destroys sources on, so that one that lost its last reference
// stays on its way out.
class HeldDestruction {
public:
	HeldDestruction()
	{
		obs_queue_task(
			OBS_TASK_DESTROY,
			[](void *param) { static_cast<HeldDestruction *>(param)->released_.get_future().wait(); }, this,
			false);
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
		if (!done_) {
			done_ = true;
			released_.set_value();
		}
	}

private:
	std::promise<void> released_;
	bool done_ = false;
};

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
		CHECK(obs_weak_source_expired(weak));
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

TEST_CASE_METHOD(ObsFixture, "the audio capture waits for a source on its way out", "[obs][audio]")
{
	OBSSourceAutoRelease mic = createMic();
	OBSSourceAutoRelease next = createMic("Next");
	const LogCounter started(kStarted);
	AudioCapture capture;
	capture.follow(mic);
	HeldDestruction held;
	mic = nullptr;

	SECTION("the next one is left for a later call")
	{
		capture.follow(next);
		CHECK(started.lines == 1);
		held.release();
		obs_wait_for_destroy_queue();
		capture.follow(next);
		CHECK(started.lines == 2);
		AudioFeed(next).push();
		CHECK(counts(capture, 1));
	}
	SECTION("stopping ends once it is gone")
	{
		std::atomic<bool> released{false};
		std::thread releaser([&] {
			os_sleep_ms(50);
			released = true;
			held.release();
		});
		capture.stop();
		CHECK(released.load());
		CHECK_FALSE(capture.stats());
		releaser.join();
	}
}

TEST_CASE_METHOD(ObsFixture, "an audio capture that cannot start says so once and tries again", "[obs][audio]")
{
	OBSSourceAutoRelease mic = createMic();
	AudioFeed feed(mic);
	const LogCounter started(kStarted);
	const LogCounter failed(kFailed);
	AudioCapture capture;

	const auto follow = [&](int times) {
		for (int i = 0; i < times; ++i) {
			capture.follow(mic);
			CHECK_FALSE(capture.stats());
		}
	};
	SECTION("without audio in OBS")
	{
		REQUIRE(obs_reset_audio2(nullptr));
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
		for (int i = 0; i < 3; ++i) {
			const tapeloop::test::AllocationFailure failure;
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
	REQUIRE(obs_reset_audio2(nullptr));
	follow(2);
	CHECK(failed.lines == 2);
	capture.stop();
	follow(2);
	CHECK(failed.lines == 3);
}
