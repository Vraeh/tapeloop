// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "AllocationCounter.hpp"
#include "LogCounter.hpp"
#ifdef __linux__
#include "NoNewThreads.hpp"
#endif
#include "ObsFixture.hpp"

#include "core/AudioIntake.hpp"
#include "core/CapturedAudio.hpp"
#include "core/RawAudioRing.hpp"
#include "obs/AudioThread.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>

using namespace std::chrono_literals;
using tapeloop::AudioFormat;
using tapeloop::AudioIntakeStats;
using tapeloop::CapturedAudio;
using tapeloop::Nanoseconds;
using tapeloop::RawAudioRing;
using tapeloop::obs::AudioThread;
using tapeloop::test::LogCounter;
using tapeloop::test::waitFor;

namespace {

constexpr AudioFormat kStereo{48000, 2, 2};
constexpr uint32_t kFrames = 480;

// Stands in for the callback of a source whose packets of 10 ms follow each other.
class Callback {
public:
	explicit Callback(AudioThread &thread) : ring_(thread.ring()) {}

	void deliver(bool withSamples = true) noexcept
	{
		CapturedAudio packet;
		packet.frames = kFrames;
		packet.rawTime = static_cast<uint64_t>(now_.count());
		packet.arrival = now_;
		const auto *samples = reinterpret_cast<const uint8_t *>(samples_.data());
		const std::array planes{samples, samples};
		ring_.push(packet,
			   withSamples ? std::span<const uint8_t *const>(planes) : std::span<const uint8_t *const>());
		lastArrival_ = now_;
		now_ += 10ms;
	}

	std::optional<Nanoseconds> lastArrival() const { return lastArrival_; }

private:
	RawAudioRing &ring_;
	std::array<float, kFrames> samples_{};
	Nanoseconds now_ = 100s;
	std::optional<Nanoseconds> lastArrival_;
};

} // namespace

TEST_CASE("The audio thread takes what the callback leaves without being told", "[obs][audio]")
{
	const auto started = std::chrono::steady_clock::now();
	AudioThread thread(kStereo);
	Callback callback(thread);
	CHECK_FALSE(thread.stats().lastArrival);
	for (uint64_t round = 1; round <= 3; ++round) {
		callback.deliver();
		callback.deliver();
		REQUIRE(waitFor([&] { return thread.stats().packets == 2 * round; }, 10s));
	}
	// Each round takes another look at the ring, and the thread sleeps before every one.
	CHECK(std::chrono::steady_clock::now() - started > 2 * AudioThread::kPollPeriod);
	thread.stop();
	const AudioIntakeStats stats = thread.stats();
	CHECK(stats.frames == 6 * kFrames);
	CHECK(stats.runs == 1);
	CHECK(stats.discontinuities == 1);
	CHECK(stats.lastArrival == callback.lastArrival());
}

TEST_CASE("Stopping the audio thread leaves nothing in the ring", "[obs][audio]")
{
	for (int i = 0; i < 20; ++i) {
		AudioThread thread(kStereo);
		Callback callback(thread);
		for (int packet = 0; packet < 5; ++packet) {
			callback.deliver();
		}
		thread.stop();
		CHECK(thread.ring().front() == nullptr);
		CHECK(thread.stats().packets == 5);
		CHECK(thread.stats().frames == 5 * kFrames);
	}
}

TEST_CASE("Stopping the audio thread does not wait for its next look at the ring", "[obs][audio]")
{
	// The fastest of several, each asked for as a wait begins, so that a busy machine has to
	// hold up every one of them to fail this.
	auto fastest = std::chrono::steady_clock::duration::max();
	for (int i = 0; i < 20; ++i) {
		AudioThread thread(kStereo);
		Callback callback(thread);
		callback.deliver();
		const auto deadline = std::chrono::steady_clock::now() + 10s;
		while (thread.stats().packets == 0 && std::chrono::steady_clock::now() < deadline) {
			std::this_thread::yield();
		}
		REQUIRE(thread.stats().packets == 1);
		const auto asked = std::chrono::steady_clock::now();
		thread.stop();
		fastest = std::min(fastest, std::chrono::steady_clock::now() - asked);
	}
	CHECK(fastest < AudioThread::kPollPeriod / 2);
}

TEST_CASE("The audio thread stops while packets keep pouring in", "[obs][audio]")
{
	for (int i = 0; i < 10; ++i) {
		AudioThread thread(kStereo);
		std::atomic<bool> pouring{false};
		std::atomic<bool> stopped{false};
		std::atomic<bool> gaveUp{false};
		std::thread writer([&] {
			Callback callback(thread);
			const auto deadline = std::chrono::steady_clock::now() + 20s;
			while (!stopped.load()) {
				callback.deliver();
				pouring.store(true);
				if (std::chrono::steady_clock::now() > deadline) {
					gaveUp.store(true);
					break;
				}
			}
			// The ring is still there for a callback that comes late.
			callback.deliver();
		});
		while (!pouring.load()) {
			std::this_thread::yield();
		}
		thread.stop();
		const uint64_t packets = thread.stats().packets;
		stopped.store(true);
		writer.join();
		CHECK_FALSE(gaveUp.load());
		CHECK(packets > 0);
		CHECK(thread.stats().packets == packets);
	}
}

TEST_CASE("The audio thread marks the audio after lost samples and logs the loss once", "[obs][audio]")
{
	const LogCounter gaps("The replay audio has gaps");
	{
		AudioThread thread(kStereo);
		Callback callback(thread);
		callback.deliver();
		callback.deliver(false);
		callback.deliver(false);
		callback.deliver();
		callback.deliver();
		REQUIRE(waitFor([&] { return thread.stats().packets == 5; }, 10s));
		const AudioIntakeStats stats = thread.stats();
		CHECK(stats.frames == 3 * kFrames);
		CHECK(stats.runs == 1);
		CHECK(stats.discontinuities == 2);
		CHECK(stats.losses.samples == 2);
		CHECK(gaps.lines == 0);
		thread.stop();
		CHECK(gaps.lines == 1);
		CHECK(gaps.lastHolds("2 packets"));
		thread.stop();
	}
	CHECK(gaps.lines == 1);
}

TEST_CASE("The audio thread logs the packets of which nothing was left", "[obs][audio]")
{
	const LogCounter gaps("The replay audio has gaps");
	AudioThread thread(kStereo);
	Callback callback(thread);
	// Far faster than the thread looks, so the ring runs out of packets.
	const auto deadline = std::chrono::steady_clock::now() + 20s;
	while (thread.stats().losses.packets == 0 && std::chrono::steady_clock::now() < deadline) {
		callback.deliver(false);
	}
	thread.stop();
	const AudioIntakeStats stats = thread.stats();
	REQUIRE(stats.losses.packets == 1);
	CHECK(gaps.lines == 1);
	CHECK(gaps.lastHolds((std::to_string(stats.losses.samples + 1) + " packets").c_str()));
}

TEST_CASE("The audio thread logs nothing when no audio was lost", "[obs][audio]")
{
	const LogCounter lines("[tapeloop]");
	{
		AudioThread thread(kStereo);
		Callback(thread).deliver();
	}
	CHECK(lines.lines == 0);
}

TEST_CASE("An audio thread that cannot start leaves nothing behind", "[obs][audio]")
{
	CHECK_THROWS_AS(AudioThread(AudioFormat{}), std::invalid_argument);
	if (tapeloop::test::kAllocationFailures) {
		size_t failures = 0;
		for (bool failed = true; failed;) {
			// Only for the starts that fail: a thread that runs frees what it was given itself.
			const tapeloop::test::LiveBytes live;
			const tapeloop::test::AllocationFailure failure(failures);
			try {
				const AudioThread thread(kStereo);
			} catch (const std::bad_alloc &) {
				++failures;
				CHECK(live.bytes() == 0);
			}
			failed = failure.triggered();
		}
		// At least the packets and the samples of the ring.
		CHECK(failures >= 2);
	}
#ifdef __linux__
	{
		const tapeloop::test::LiveBytes live;
		const tapeloop::test::NoNewThreads none;
		CHECK_THROWS_AS(AudioThread(kStereo), std::system_error);
		CHECK(live.bytes() == 0);
	}
#endif

	AudioThread thread(kStereo);
	Callback(thread).deliver();
	thread.stop();
	CHECK(thread.stats().packets == 1);
}
