// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "../core/HeldFiles.hpp"
#include "AacAudio.hpp"
#include "AudioFeed.hpp"
#include "BusyAudio.hpp"
#include "LogCounter.hpp"
#include "ObsFixture.hpp"
#include "TestPattern.hpp"
#include "ViewComputer.hpp"

#include "core/AudioEncoder.hpp"
#include "core/AudioFeed.hpp"
#include "core/AudioIntake.hpp"
#include "core/AudioRing.hpp"
#include "core/AudioSlice.hpp"
#include "core/BufferBudget.hpp"
#include "core/EncoderPolicy.hpp"
#include "core/MomentCutter.hpp"
#include "obs/AudioCapture.hpp"
#include "obs/CaptureManager.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <obs.hpp>
#include <util/platform.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AudioBlock;
using tapeloop::AudioEncoder;
using tapeloop::AudioEncodeStatus;
using tapeloop::AudioFeedStats;
using tapeloop::AudioFormat;
using tapeloop::AudioIntakeStats;
using tapeloop::AudioRing;
using tapeloop::AudioSlice;
using tapeloop::BufferSettings;
using tapeloop::EncodedAudioPacket;
using tapeloop::MomentCut;
using tapeloop::MomentSource;
using tapeloop::Nanoseconds;
using tapeloop::SourceBuffer;
using tapeloop::obs::AudioCapture;
using tapeloop::obs::CaptureManager;
using tapeloop::obs::CaptureState;
using tapeloop::test::AudioFeed;
using tapeloop::test::collectionWithAudio;
using tapeloop::test::createBusyAudio;
using tapeloop::test::createTestPattern;
using tapeloop::test::DecodedPart;
using tapeloop::test::DecodedSamples;
using tapeloop::test::decodeSlice;
using tapeloop::test::HeldWrites;
using tapeloop::test::IdleHost;
using tapeloop::test::LogCounter;
using tapeloop::test::makeAacEncoder;
using tapeloop::test::ObsFixture;
using tapeloop::test::sliceOf;
using tapeloop::test::tone;
using tapeloop::test::waitFor;

namespace {

constexpr AudioFormat kStereo{48000, 2, 2};
constexpr uint64_t kPacketFrames = 480;

struct ReplayAudio : ObsFixture {
	IdleHost host;
	CaptureManager manager{host, {}, {}, makeAacEncoder};

	const AudioRing &ring() const { return manager.replayAudio(); }
	uint64_t received() const { return manager.replayAudioStats().value_or(AudioIntakeStats{}).packets; }
};

Nanoseconds obsClock()
{
	return Nanoseconds(static_cast<int64_t>(os_gettime_ns()));
}

std::string uuidOf(obs_source_t *source)
{
	return obs_source_get_uuid(source);
}

OBSSourceAutoRelease createSilence(const char *name)
{
	return obs_source_create(tapeloop::test::kSilenceId, name, nullptr, nullptr);
}

void choose(CaptureManager &manager, obs_source_t *source)
{
	BufferSettings settings = manager.settings();
	settings.replayAudio = {};
	if (source) {
		settings.replayAudio = {uuidOf(source), obs_source_get_name(source)};
	}
	manager.setSettings(settings);
}

void select(CaptureManager &manager, obs_source_t *source, Nanoseconds length)
{
	BufferSettings settings = manager.settings();
	settings.sources[uuidOf(source)].selected = true;
	settings.sources[uuidOf(source)].length = length;
	manager.setSettings(settings);
}

uint64_t heardFrames(const AudioRing &ring)
{
	const AudioSlice slice = sliceOf(ring);
	uint64_t frames = 0;
	for (const EncodedAudioPacket &packet : slice.packets) {
		frames += packet.preroll ? 0 : packet.samples;
	}
	return frames;
}

// The audio of a run ends a moment after the buffers do, and what was lost is logged then.
bool waitForLines(CaptureManager &manager, const LogCounter &counter, int lines)
{
	return waitFor(
		       [&] {
			       manager.poll();
			       return counter.lines >= lines;
		       },
		       20s) &&
	       counter.lines == lines;
}

// The thread that encodes takes a moment to get to the last of it.
bool waitForPackets(const AudioRing &ring, uint64_t packets)
{
	return waitFor([&] { return heardFrames(ring) >= packets * kPacketFrames; }, 60s) &&
	       heardFrames(ring) == packets * kPacketFrames;
}

double power(std::span<const float> samples)
{
	double sum = 0.0;
	for (const float sample : samples) {
		sum += double{sample} * sample;
	}
	return samples.empty() ? 0.0 : sum / static_cast<double>(samples.size());
}

// What is left of the power of the program once what was decoded is taken away, each sample
// where its time puts it, and then all of them this many samples later.
double errorPower(const std::vector<float> &program, Nanoseconds start, const DecodedSamples &decoded, size_t channel,
		  int64_t shift)
{
	std::vector<float> left = program;
	size_t next = 0;
	for (const DecodedPart &part : decoded.parts) {
		const double offset = std::chrono::duration<double>(part.time - start).count();
		const int64_t first = std::llround(offset * part.format.sampleRate) + shift;
		for (int64_t i = 0; i < part.frames; ++i, ++next) {
			if (first + i >= 0 && first + i < static_cast<int64_t>(left.size())) {
				left[static_cast<size_t>(first + i)] -= decoded.planes[channel][next];
			}
		}
	}
	return power(left);
}

// A device that sends a steady tone on the OBS clock.
class PacedTone {
public:
	static constexpr double kAmplitude = 0.5;

	explicit PacedTone(obs_source_t *source) : thread_([this, source] { send(source); }) {}
	~PacedTone()
	{
		done_ = true;
		thread_.join();
	}
	PacedTone(const PacedTone &) = delete;
	PacedTone &operator=(const PacedTone &) = delete;

private:
	// Each packet comes this long before its time. One that libobs still lacks when it needs
	// it leaves a gap in the program.
	static constexpr Nanoseconds kAhead = 400ms;

	void send(obs_source_t *source)
	{
		AudioFeed feed(source, kStereo, kAhead);
		// Whole cycles, so that the packets are all alike.
		const std::vector<float> samples = tone(1000.0, kAmplitude, kStereo.sampleRate, feed.frames());
		std::copy(samples.begin(), samples.end(), feed.samples().begin());
		while (!done_) {
			feed.push();
			os_sleepto_ns(feed.stamp() - static_cast<uint64_t>(kAhead.count()));
		}
	}

	std::atomic<bool> done_{false};
	std::thread thread_;
};

// FFmpeg's encoder, which asks before every call and fails if the answer is not Ok.
class WatchedEncoder final : public AudioEncoder {
public:
	using Watch = std::function<AudioEncodeStatus()>;

	explicit WatchedEncoder(Watch watch) : watch_(std::move(watch)), encoder_(makeAacEncoder()) {}

	AudioEncodeStatus start(const AudioFormat &format, Nanoseconds time) noexcept override
	{
		return answer([&] { return encoder_->start(format, time); });
	}
	std::shared_ptr<const tapeloop::AudioRun> run() const noexcept override
	{
		return failed_ ? nullptr : encoder_->run();
	}
	AudioEncodeStatus encode(std::span<const float *const> planes, uint32_t frames,
				 tapeloop::AudioPacketSink &sink) noexcept override
	{
		return answer([&] { return encoder_->encode(planes, frames, sink); });
	}
	AudioEncodeStatus finish(tapeloop::AudioPacketSink &sink) noexcept override
	{
		return answer([&] { return encoder_->finish(sink); });
	}

private:
	AudioEncodeStatus answer(const std::function<AudioEncodeStatus()> &call)
	{
		const AudioEncodeStatus watched = watch_();
		const AudioEncodeStatus status = watched == AudioEncodeStatus::Ok ? call() : watched;
		failed_ = status != AudioEncodeStatus::Ok;
		return status;
	}

	Watch watch_;
	std::unique_ptr<AudioEncoder> encoder_;
	bool failed_ = false;
};

// FFmpeg's encoder with every packet empty, which the ring takes none of.
class HollowEncoder final : public AudioEncoder {
public:
	AudioEncodeStatus start(const AudioFormat &format, Nanoseconds time) noexcept override
	{
		return encoder_->start(format, time);
	}
	std::shared_ptr<const tapeloop::AudioRun> run() const noexcept override { return encoder_->run(); }
	AudioEncodeStatus encode(std::span<const float *const> planes, uint32_t frames,
				 tapeloop::AudioPacketSink &sink) noexcept override
	{
		HollowSink hollow(sink);
		return encoder_->encode(planes, frames, hollow);
	}
	AudioEncodeStatus finish(tapeloop::AudioPacketSink &sink) noexcept override
	{
		HollowSink hollow(sink);
		return encoder_->finish(hollow);
	}

private:
	class HollowSink final : public tapeloop::AudioPacketSink {
	public:
		explicit HollowSink(tapeloop::AudioPacketSink &sink) : sink_(sink) {}
		void take(const EncodedAudioPacket &packet) noexcept override
		{
			EncodedAudioPacket hollow = packet;
			hollow.data = {};
			sink_.take(hollow);
		}

	private:
		tapeloop::AudioPacketSink &sink_;
	};

	std::unique_ptr<AudioEncoder> encoder_ = makeAacEncoder();
};

AudioCapture::EncoderFactory watchedBy(WatchedEncoder::Watch watch)
{
	return [watch = std::move(watch)] {
		return std::make_unique<WatchedEncoder>(watch);
	};
}

// Holds whoever comes to it while it is closed, though not for ever.
class Gate {
public:
	void close()
	{
		const std::lock_guard lock(mutex_);
		closed_ = true;
	}
	void open()
	{
		{
			const std::lock_guard lock(mutex_);
			closed_ = false;
		}
		changed_.notify_all();
	}
	void pass()
	{
		std::unique_lock lock(mutex_);
		held_ = closed_;
		changed_.wait_for(lock, 20s, [this] { return !closed_; });
		held_ = false;
	}
	bool holds() const
	{
		const std::lock_guard lock(mutex_);
		return held_;
	}

private:
	mutable std::mutex mutex_;
	std::condition_variable changed_;
	bool closed_ = false;
	bool held_ = false;
};

std::thread::id threadOf(obs_task_type type)
{
	std::thread::id id;
	obs_queue_task(
		type, [](void *param) { *static_cast<std::thread::id *>(param) = std::this_thread::get_id(); }, &id,
		true);
	return id;
}

} // namespace

TEST_CASE_METHOD(ReplayAudio, "the replay audio is kept at the time it was heard", "[obs][manager][audio]")
{
	const bool muted = GENERATE(false, true);
	CAPTURE(muted);
	OBSSourceAutoRelease mic = createSilence("Mic");
	obs_source_set_muted(mic, muted);
	manager.load(collectionWithAudio(uuidOf(mic), "Mic"));
	REQUIRE(manager.manualStart());

	// Two tones that begin and end in the silence, which only match themselves in one place.
	std::vector<float> program(kStereo.sampleRate * 14 / 10);
	const std::vector<float> low = tone(700.0, 0.3, kStereo.sampleRate, kStereo.sampleRate);
	const std::vector<float> high = tone(3100.0, 0.2, kStereo.sampleRate, kStereo.sampleRate);
	for (size_t i = 0; i < low.size(); ++i) {
		program[kStereo.sampleRate / 5 + i] = low[i] + high[i];
	}
	AudioFeed feed(mic);
	const Nanoseconds start(static_cast<int64_t>(feed.stamp()));
	for (size_t at = 0; at < program.size(); at += kPacketFrames) {
		std::copy_n(program.begin() + static_cast<ptrdiff_t>(at), kPacketFrames, feed.samples().begin());
		feed.push();
	}
	REQUIRE(manager.manualStop());
	REQUIRE(waitForPackets(ring(), program.size() / kPacketFrames));

	const DecodedSamples decoded = decodeSlice(sliceOf(ring()));
	REQUIRE(decoded.planes.size() == kStereo.channels);
	for (size_t channel = 0; channel < decoded.planes.size(); ++channel) {
		CAPTURE(channel);
		REQUIRE(decoded.planes[channel].size() == program.size());
		double error = std::numeric_limits<double>::max();
		// libobs starts a source up to a sample before its time.
		for (const int64_t shift : {-1, 0, 1}) {
			error = std::min(error, errorPower(program, start, decoded, channel, shift));
		}
		CHECK(error < 0.01 * power(program));
	}
	CHECK(manager.replayAudioFeedStats()->framesLeftOut == 0);
}

TEST_CASE_METHOD(ReplayAudio, "the replay audio kept stays until its collection goes", "[obs][manager][audio]")
{
	OBSSourceAutoRelease mic = createSilence("Mic");
	OBSSourceAutoRelease other = createSilence("Other");
	AudioFeed feed(mic);
	manager.load(collectionWithAudio(uuidOf(mic), "Mic"));
	// Before the buffers start nothing is kept, and after they stop nothing is added.
	feed.push(10);
	REQUIRE(manager.manualStart());
	feed.push(50);
	REQUIRE(manager.manualStop());
	feed.push(10);
	REQUIRE(waitFor([&] { return received() == 70; }, 60s));
	REQUIRE(waitForPackets(ring(), 50));
	const AudioSlice kept = sliceOf(ring());
	const auto unchanged = [&] {
		const AudioSlice now = sliceOf(ring());
		return now.endTime == kept.endTime && now.blocks.front() == kept.blocks.front() &&
		       heardFrames(ring()) == 50 * kPacketFrames;
	};

	choose(manager, other);
	AudioFeed(other).push(10);
	REQUIRE(waitFor([&] { return received() == 80; }, 60s));
	CHECK(unchanged());
	choose(manager, nullptr);
	REQUIRE(manager.manualStart());
	feed.push(10);
	AudioFeed(other).push(10);
	CHECK(unchanged());
	CHECK_FALSE(manager.replayAudioFeedStats());

	SECTION("the collection is closed")
	{
		manager.onSceneCollectionCleanup();
	}
	SECTION("OBS exits")
	{
		manager.onExit();
	}
	CHECK(ring().stats().packetCount == 0);
	CHECK(ring().stats().blockCount == 0);
}

TEST_CASE_METHOD(ReplayAudio, "every source chosen while the buffers run is kept in its turn", "[obs][manager][audio]")
{
	OBSSourceAutoRelease mic = createSilence("Mic");
	OBSSourceAutoRelease other = createSilence("Other");
	manager.load(collectionWithAudio("", ""));
	REQUIRE(manager.manualStart());
	choose(manager, mic);
	AudioFeed feed(mic);
	feed.push(20);
	const uint64_t next = feed.stamp();
	choose(manager, other);
	// Still sent, but no longer the one chosen.
	feed.push(20);
	AudioFeed otherFeed(other);
	otherFeed.setStamp(next);
	otherFeed.push(30);
	// The last of it is not lost with the choice, nor is it waited for afterwards.
	choose(manager, nullptr);
	CHECK(heardFrames(ring()) == 50 * kPacketFrames);
	CHECK(ring().stats().runs == 2);
	CHECK_FALSE(manager.replayAudioStats());
}

TEST_CASE_METHOD(ReplayAudio, "the replay audio reaches the end of a source that falls silent", "[obs][manager][audio]")
{
	OBSSourceAutoRelease mic = createSilence("Mic");
	manager.load(collectionWithAudio(uuidOf(mic), "Mic"));
	REQUIRE(manager.manualStart());
	AudioFeed feed(mic);
	// Nothing comes after it, and the buffers go on.
	feed.push(50);
	CHECK(waitForPackets(ring(), 50));
	feed.push(30);
	CHECK(waitForPackets(ring(), 80));
	CHECK(manager.replayAudioStats()->discontinuities == 1);
	CHECK(manager.replayAudioFeedStats()->framesLeftOut == 0);
}

TEST_CASE_METHOD(ReplayAudio, "a replay cut after a second start has the audio of a source without holes",
		 "[obs][manager][audio]")
{
	OBSSourceAutoRelease camera = createTestPattern(320, 180, "Camera");
	OBSSourceAutoRelease mic = createSilence("Mic");
	const PacedTone device(mic);
	manager.load(collectionWithAudio(uuidOf(mic), "Mic"));
	select(manager, camera, 10s);
	const auto hasVideo = [&](size_t gops) {
		const SourceBuffer *buffer = manager.buffer(uuidOf(camera));
		return buffer && buffer->stats().gopCount >= gops;
	};
	REQUIRE(manager.manualStart());
	REQUIRE(waitFor([&] { return hasVideo(2) && ring().stats().packetCount > 10; }, 60s));
	REQUIRE(manager.manualStop());
	std::this_thread::sleep_for(200ms);

	const Nanoseconds again = obsClock();
	REQUIRE(manager.manualStart());
	REQUIRE(waitFor([&] { return hasVideo(3); }, 60s));
	const SourceBuffer &buffer = *manager.buffer(uuidOf(camera));
	const Nanoseconds videoUntil = buffer.stats().newestTime;
	REQUIRE(waitFor([&] { return ring().stats().newestTime > videoUntil; }, 60s));
	// One clock over both, so nothing but the start asked for another run.
	CHECK(manager.replayAudioStats()->discontinuities == 1);
	CHECK(ring().stats().runs == 2);

	const std::array sources{MomentSource{uuidOf(camera), buffer}};
	const MomentCut cut = cutMoment(sources, obsClock(), 10s, &ring());
	REQUIRE(cut.moment.clips.size() == 1);
	const tapeloop::Clip &clip = cut.moment.clips.front().clip;
	const std::vector<std::shared_ptr<const AudioBlock>> blocks(clip.audio().begin(), clip.audio().end());
	const AudioSlice slice = tapeloop::sliceAudio(blocks, clip.startTime(), clip.endTime());
	REQUIRE(slice.run());
	// The packets that were waiting when it was switched on came before.
	CHECK(slice.run()->start > again - 50ms);
	const DecodedSamples decoded = decodeSlice(slice);
	const std::vector<float> &heard = decoded.planes.front();
	REQUIRE(heard.size() > kStereo.sampleRate / 2);
	const double expected = PacedTone::kAmplitude * PacedTone::kAmplitude / 2;
	CHECK(std::abs(power(std::span(heard).last(kStereo.sampleRate / 4)) / expected - 1.0) < 0.05);
}

TEST_CASE_METHOD(ReplayAudio, "the replay audio goes with the video of its time", "[obs][manager][audio]")
{
	// Well over what the ring keeps on its own.
	constexpr Nanoseconds kLength = 8s;
	const OBSSourceAutoRelease patterns[] = {createTestPattern(320, 180, "Camera 1"),
						 createTestPattern(320, 180, "Camera 2"),
						 createTestPattern(320, 180, "Camera 3")};
	std::map<std::string, obs_source_t *> cameras;
	for (const OBSSourceAutoRelease &pattern : patterns) {
		cameras.emplace(uuidOf(pattern), pattern);
	}
	OBSSourceAutoRelease mic = createSilence("Mic");
	manager.load(collectionWithAudio(uuidOf(mic), "Mic"));
	// The one that holds the most is neither the first of them nor the last.
	const std::string longest = std::next(cameras.begin())->first;
	for (const auto &[uuid, camera] : cameras) {
		select(manager, camera, uuid == longest ? kLength : 1s);
	}
	REQUIRE(manager.manualStart());
	const SourceBuffer &buffer = *manager.buffer(longest);
	REQUIRE(waitFor([&] { return buffer.stats().gopCount != 0; }, 60s));
	AudioFeed(mic).push(100);
	REQUIRE(waitFor([&] { return buffer.stats().gopCount > 3; }, 60s));
	REQUIRE(manager.manualStop());
	REQUIRE(waitForPackets(ring(), 100));

	// It stays as long as any video that was with it, although nothing is captured.
	const Nanoseconds oldest = buffer.stats().oldestTime;
	while (obsClock() < oldest + kLength) {
		manager.poll();
		REQUIRE(heardFrames(ring()) == 100 * kPacketFrames);
		std::this_thread::sleep_for(50ms);
	}
	CHECK(waitFor(
		[&] {
			manager.poll();
			return ring().stats().packetCount == 0;
		},
		60s));

	REQUIRE(manager.manualStart());
	AudioFeed(mic).push(20);
	REQUIRE(manager.manualStop());
	CHECK(waitForPackets(ring(), 20));
}

TEST_CASE_METHOD(ObsFixture, "the replay audio is encoded on no thread of OBS", "[obs][manager][audio]")
{
	std::mutex mutex;
	std::set<std::thread::id> encoding;
	IdleHost host;
	CaptureManager manager(host, {}, {}, watchedBy([&] {
				       const std::lock_guard lock(mutex);
				       encoding.insert(std::this_thread::get_id());
				       return AudioEncodeStatus::Ok;
			       }));
	OBSSourceAutoRelease mic = createSilence("Mic");
	OBSSourceAutoRelease other = createSilence("Other");
	manager.load(collectionWithAudio(uuidOf(mic), "Mic"));
	std::set<std::thread::id> others{std::this_thread::get_id(), threadOf(OBS_TASK_GRAPHICS),
					 threadOf(OBS_TASK_AUDIO), threadOf(OBS_TASK_DESTROY)};
	REQUIRE(others.size() == 4);
	const auto send = [&](obs_source_t *source) {
		std::thread device([&] {
			AudioFeed(source).push(20);
			const std::lock_guard lock(mutex);
			others.insert(std::this_thread::get_id());
		});
		device.join();
		manager.poll();
	};

	REQUIRE(manager.manualStart());
	send(mic);
	choose(manager, other);
	send(other);
	REQUIRE(manager.manualStop());
	REQUIRE(manager.manualStart());
	send(other);
	choose(manager, nullptr);
	choose(manager, mic);
	send(mic);
	manager.onSceneCollectionCleanup();
	// The thread that goes with the choice of none, and the one of the next choice, which can
	// have its number.
	CHECK(encoding.size() >= 1);
	CHECK(encoding.size() <= 2);
	for (const std::thread::id id : others) {
		CHECK(encoding.count(id) == 0);
	}
}

TEST_CASE_METHOD(ObsFixture, "nothing waits for the replay audio being encoded", "[obs][manager][audio]")
{
	Gate gate;
	IdleHost host;
	CaptureManager manager(host, {}, {}, watchedBy([&] {
				       gate.pass();
				       return AudioEncodeStatus::Ok;
			       }));
	OBSSourceAutoRelease camera = createTestPattern(320, 180, "Camera");
	OBSSourceAutoRelease mic = createSilence("Mic");
	OBSSourceAutoRelease other = createSilence("Other");
	manager.load(collectionWithAudio(uuidOf(mic), "Mic"));
	select(manager, camera, 10s);
	REQUIRE(manager.manualStart());
	REQUIRE(waitFor([&] { return manager.buffer(uuidOf(camera))->stats().gopCount > 1; }, 60s));
	AudioFeed feed(mic);
	feed.push(20);
	REQUIRE(waitFor([&] { return manager.replayAudio().stats().packetCount != 0; }, 60s));

	gate.close();
	feed.push(20);
	REQUIRE(waitFor([&] { return gate.holds(); }, 60s));
	// The device goes on, and so does the UI: each of these runs on it.
	feed.push(20);
	manager.poll();
	CHECK(manager.captureReplay() != 0);
	CHECK(manager.replayAudioStats());
	CHECK(manager.replayAudioFeedStats());
	REQUIRE(manager.manualStop());
	choose(manager, other);
	AudioFeed(other).push(20);
	REQUIRE(manager.manualStart());
	choose(manager, mic);
	manager.poll();
	CHECK(gate.holds());
	gate.open();
}

TEST_CASE_METHOD(ReplayAudio, "a collection closed while its audio is encoded leaves none of it",
		 "[obs][manager][audio]")
{
	tapeloop::test::registerBusyAudio();
	OBSSourceAutoRelease busy = createBusyAudio("Busy");
	OBSSourceAutoRelease mic = createSilence("Mic");
	for (int round = 0; round < 12; ++round) {
		CAPTURE(round);
		manager.load(collectionWithAudio(uuidOf(busy), "Busy"));
		REQUIRE(manager.manualStart());
		REQUIRE(waitFor([&] { return ring().stats().packetCount != 0; }, 60s));
		std::this_thread::sleep_for(std::chrono::microseconds(round * 1379 % 23000));
		manager.onSceneCollectionCleanup();
		REQUIRE(ring().stats().packetCount == 0);

		manager.load(collectionWithAudio(uuidOf(mic), "Mic"));
		REQUIRE(manager.manualStart());
		AudioFeed(mic).push(10);
		REQUIRE(manager.manualStop());
		REQUIRE(waitForPackets(ring(), 10));
		CHECK(ring().stats().runs == 1);
		manager.onSceneCollectionCleanup();
	}
}

TEST_CASE_METHOD(ReplayAudio, "a collection closes however loud its audio is", "[obs][manager][audio]")
{
	OBSSourceAutoRelease mic = createSilence("Mic");
	manager.load(collectionWithAudio(uuidOf(mic), "Mic"));
	REQUIRE(manager.manualStart());
	AudioFeed feed(mic);
	std::minstd_rand random;
	for (int packet = 0; packet < 20; ++packet) {
		for (float &sample : feed.samples()) {
			sample = random() % 2 == 0 ? 1e7f : -1e7f;
		}
		feed.push();
	}
	REQUIRE(waitFor([&] { return received() > 5; }, 60s));
	manager.onSceneCollectionCleanup();
	CHECK(ring().stats().packetCount == 0);
}

TEST_CASE_METHOD(ReplayAudio, "a replay has its audio until it is written", "[obs][manager][audio][replay]")
{
	OBSSourceAutoRelease camera = createTestPattern(320, 180, "Camera");
	OBSSourceAutoRelease mic = createSilence("Mic");
	manager.load(collectionWithAudio(uuidOf(mic), "Mic"));
	select(manager, camera, 10s);
	REQUIRE(manager.manualStart());
	std::optional<PacedTone> device(std::in_place, mic);
	REQUIRE(waitFor(
		[&] { return manager.buffer(uuidOf(camera))->stats().gopCount > 3 && ring().stats().blockCount > 2; },
		60s));
	// The last one full, so not a copy of the one being filled.
	std::vector<std::shared_ptr<const AudioBlock>> blocks = ring().clip(Nanoseconds::min(), Nanoseconds::max());
	const std::weak_ptr<const AudioBlock> block = blocks[blocks.size() - 2];
	blocks.clear();

	const HeldWrites held;
	REQUIRE(manager.captureReplay() != 0);
	device.reset();
	manager.onSceneCollectionCleanup();
	CHECK(ring().stats().packetCount == 0);
	CHECK_FALSE(block.expired());
	HeldWrites::letGo();
	CHECK(waitFor(
		[&] {
			manager.poll();
			return block.expired();
		},
		60s));
}

TEST_CASE_METHOD(ObsFixture, "the replay audio takes its part of the memory budget", "[obs][manager][audio]")
{
	const bool surround = GENERATE(false, true);
	CAPTURE(surround);
	if (surround) {
		const obs_audio_info2 audio = {48000, SPEAKERS_7POINT1, 0, false};
		REQUIRE(obs_reset_audio2(&audio));
	}
	const auto audioNeed = [&](Nanoseconds length) {
		return tapeloop::audioByteNeed(tapeloop::replayAudioBitrateKbps(surround ? 8 : 2), length);
	};
	IdleHost host;
	CaptureManager manager(host, {}, {}, makeAacEncoder);
	OBSSourceAutoRelease camera = createTestPattern(320, 180, "Camera");
	OBSSourceAutoRelease second = createTestPattern(320, 180, "Second");
	OBSSourceAutoRelease mic = createSilence("Mic");
	BufferSettings settings;
	settings.startWithOutputs = false;
	settings.replayEncoder = "obs_x264";
	settings.sources[uuidOf(camera)].selected = true;
	// Not selected, so its length does not matter.
	settings.sources[uuidOf(second)].length = 300s;
	settings.length = 60s;
	manager.setSettings(settings);
	const uint64_t video = manager.memoryNeeded();
	choose(manager, mic);
	CHECK(manager.memoryNeeded() == video + tapeloop::nominalReplayBytes(audioNeed(60s)));

	REQUIRE(manager.manualStart());
	const SourceBuffer &buffer = *manager.buffer(uuidOf(camera));
	const size_t videoNeed = buffer.byteBudget();
	// Of this, the audio takes what it needs and the video has the rest.
	constexpr uint64_t kBudget = 4u << 20;
	settings = manager.settings();
	settings.bufferMemoryMiB = kBudget >> 20;
	manager.setSettings(settings);
	const uint64_t rest = kBudget - std::min<uint64_t>(audioNeed(60s), kBudget);
	CHECK(buffer.byteBudget() == std::min<uint64_t>(rest, videoNeed));
	choose(manager, nullptr);
	CHECK(manager.memoryNeeded() == video);
	CHECK(buffer.byteBudget() == std::min<uint64_t>(kBudget, videoNeed));

	// Running, it keeps the length it started with, and the audio is for that one.
	settings = manager.settings();
	settings.length = 120s;
	manager.setSettings(settings);
	choose(manager, mic);
	CHECK(manager.memoryNeeded() == video + tapeloop::nominalReplayBytes(audioNeed(60s)));
	REQUIRE(manager.manualStop());
	const uint64_t longer = manager.memoryNeeded();
	choose(manager, nullptr);
	CHECK(longer - manager.memoryNeeded() == tapeloop::nominalReplayBytes(audioNeed(120s)));
}

TEST_CASE_METHOD(ReplayAudio, "the replay audio keeps its part of the budget while OBS lacks its source",
		 "[obs][manager][audio]")
{
	OBSSourceAutoRelease camera = createTestPattern(320, 180, "Camera");
	OBSSourceAutoRelease mic = createSilence("Mic");
	BufferSettings settings;
	settings.startWithOutputs = false;
	settings.replayEncoder = "obs_x264";
	settings.bufferMemoryMiB = 4;
	settings.length = 60s;
	manager.setSettings(settings);
	// There is no video for it to go with.
	choose(manager, mic);
	CHECK(manager.memoryNeeded() == 0);

	settings = manager.settings();
	settings.sources[uuidOf(camera)].selected = true;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	const SourceBuffer &buffer = *manager.buffer(uuidOf(camera));
	const uint64_t needed = manager.memoryNeeded();
	const size_t budget = buffer.byteBudget();
	obs_source_remove(mic);
	mic = nullptr;
	manager.poll();
	CHECK(manager.memoryNeeded() == needed);
	CHECK(buffer.byteBudget() == budget);
	choose(manager, nullptr);
	CHECK(manager.memoryNeeded() < needed);
	CHECK(buffer.byteBudget() > budget);
}

TEST_CASE_METHOD(ObsFixture, "replay audio that could not be kept is logged once the buffers stop",
		 "[obs][manager][audio]")
{
	std::atomic<bool> failing{true};
	IdleHost host;
	CaptureManager manager(host, {}, {}, watchedBy([&] {
				       return failing ? AudioEncodeStatus::OutOfMemory : AudioEncodeStatus::Ok;
			       }));
	OBSSourceAutoRelease mic = createSilence("Mic");
	AudioFeed feed(mic);
	manager.load(collectionWithAudio(uuidOf(mic), "Mic"));
	LogCounter lost("could not be kept");
	const auto leftOut = [&] {
		return manager.replayAudioFeedStats().value_or(AudioFeedStats{}).framesLeftOut;
	};

	REQUIRE(manager.manualStart());
	for (uint64_t round = 1; round <= 3; ++round) {
		feed.push(10);
		REQUIRE(waitFor([&] { return leftOut() == round * 10 * kPacketFrames; }, 60s));
	}
	manager.poll();
	CHECK(lost.lines == 0);
	REQUIRE(manager.manualStop());
	CHECK(waitForLines(manager, lost, 1));
	CHECK(lost.lastHolds("0.3 s"));
	CHECK(lost.lastHolds("out of memory"));

	// Each run of the buffers has what was lost in it.
	failing = false;
	REQUIRE(manager.manualStart());
	feed.push(10);
	REQUIRE(manager.manualStop());
	REQUIRE(waitForPackets(manager.replayAudio(), 10));
	manager.poll();
	failing = true;
	REQUIRE(manager.manualStart());
	CHECK(lost.lines == 1);
	feed.push(10);
	const bool stopped = GENERATE(false, true);
	CAPTURE(stopped);
	if (stopped) {
		REQUIRE(manager.manualStop());
	}
	SECTION("nothing is chosen any more")
	{
		choose(manager, nullptr);
	}
	SECTION("the collection is closed")
	{
		manager.onSceneCollectionCleanup();
	}
	CHECK(lost.lines == 2);
	CHECK(lost.lastHolds("0.1 s"));

	failing = false;
	manager.load(collectionWithAudio(uuidOf(mic), "Mic"));
	REQUIRE(manager.manualStart());
	feed.push(10);
	manager.onSceneCollectionCleanup();
	CHECK(lost.lines == 2);
}

TEST_CASE_METHOD(ObsFixture, "replay audio lost after the buffers stop is logged with its run", "[obs][manager][audio]")
{
	Gate gate;
	std::atomic<bool> failing{false};
	IdleHost host;
	CaptureManager manager(host, {}, {}, watchedBy([&] {
				       gate.pass();
				       return failing ? AudioEncodeStatus::Failed : AudioEncodeStatus::Ok;
			       }));
	OBSSourceAutoRelease mic = createSilence("Mic");
	manager.load(collectionWithAudio(uuidOf(mic), "Mic"));
	const LogCounter lost("could not be kept");
	REQUIRE(manager.manualStart());
	gate.close();
	AudioFeed feed(mic);
	feed.push(10);
	REQUIRE(waitFor([&] { return gate.holds(); }, 60s));
	REQUIRE(manager.manualStop());
	// Nothing is known to be lost yet, and it is not taken for all there was.
	manager.poll();
	CHECK(lost.lines == 0);
	failing = true;
	gate.open();
	CHECK(waitForLines(manager, lost, 1));
	CHECK(lost.lastHolds("failed 1 times"));
	CHECK(lost.lastHolds("encoding error"));

	failing = false;
	REQUIRE(manager.manualStart());
	feed.push(10);
	manager.onSceneCollectionCleanup();
	CHECK(lost.lines == 1);
}

TEST_CASE_METHOD(ObsFixture, "replay audio lost before a second start is logged with what is lost after it",
		 "[obs][manager][audio]")
{
	Gate gate;
	IdleHost host;
	CaptureManager manager(host, {}, {}, watchedBy([&] {
				       gate.pass();
				       return AudioEncodeStatus::Ok;
			       }));
	OBSSourceAutoRelease mic = createSilence("Mic");
	manager.load(collectionWithAudio(uuidOf(mic), "Mic"));
	const LogCounter gaps("The replay audio has gaps");
	const LogCounter notKept("could not be kept");
	const auto lost = [&] {
		return manager.replayAudioStats().value_or(AudioIntakeStats{}).losses.total();
	};
	REQUIRE(manager.manualStart());
	gate.close();
	AudioFeed feed(mic);
	// More than there is room for while the encoder does not go on.
	feed.push(300);
	const uint64_t before = lost();
	REQUIRE(before != 0);
	REQUIRE(manager.manualStop());
	feed.push(10);
	const uint64_t between = lost() - before;
	REQUIRE(manager.manualStart());
	manager.poll();
	CHECK(gaps.lines == 0);
	feed.push(20);
	REQUIRE(lost() > before + between);
	gate.open();

	// Once the thread is done with all of it the second run still goes on.
	const Nanoseconds opened = obsClock();
	REQUIRE(waitFor(
		[&] {
			feed.push();
			return manager.replayAudioStats()->lastArrival > opened;
		},
		60s));
	std::this_thread::sleep_for(50ms);
	manager.poll();
	CHECK(gaps.lines == 0);
	const std::string packets = ": " + std::to_string(lost() - between) + " packets";
	REQUIRE(manager.manualStop());
	CHECK(waitForLines(manager, gaps, 1));
	CHECK(gaps.lastHolds(packets.c_str()));
	CHECK(notKept.lines == 0);
}

TEST_CASE_METHOD(ObsFixture, "replay audio that the encoder gave but could not be stored is logged",
		 "[obs][manager][audio]")
{
	IdleHost host;
	CaptureManager manager(host, {}, {}, [] { return std::make_unique<HollowEncoder>(); });
	OBSSourceAutoRelease mic = createSilence("Mic");
	manager.load(collectionWithAudio(uuidOf(mic), "Mic"));
	LogCounter lost("could not be kept");
	REQUIRE(manager.manualStart());
	AudioFeed(mic).push(10);
	REQUIRE(waitFor([&] { return manager.replayAudioFeedStats()->refused != 0; }, 60s));
	manager.onSceneCollectionCleanup();
	CHECK(lost.lines == 1);
	CHECK(lost.lastHolds("could not be stored"));
	CHECK(lost.lastHolds("no error"));
	CHECK(manager.replayAudio().stats().packetCount == 0);
}

TEST_CASE_METHOD(ReplayAudio, "replay audio with too many gaps to keep it all is logged", "[obs][manager][audio]")
{
	OBSSourceAutoRelease mic = createSilence("Mic");
	manager.load(collectionWithAudio(uuidOf(mic), "Mic"));
	LogCounter lost("could not be kept");
	REQUIRE(manager.manualStart());
	AudioFeed feed(mic);
	for (int i = 0; i < 20; ++i) {
		feed.push();
		feed.setStamp(feed.stamp() + 75'000'000);
	}
	REQUIRE(manager.manualStop());
	CHECK(waitForLines(manager, lost, 1));
	CHECK(lost.lastHolds("too many gaps"));
}

TEST_CASE_METHOD(ObsFixture, "without an encoder there is video and no replay audio", "[obs][manager][audio]")
{
	IdleHost host;
	CaptureManager manager(host);
	OBSSourceAutoRelease camera = createTestPattern(320, 180, "Camera");
	OBSSourceAutoRelease mic = createSilence("Mic");
	LogCounter failed("Could not start capturing the audio of");
	manager.load(collectionWithAudio(uuidOf(mic), "Mic"));
	select(manager, camera, 10s);
	CHECK(failed.lines == 0);
	REQUIRE(manager.manualStart());
	AudioFeed(mic).push(10);
	manager.poll();
	manager.poll();
	CHECK(failed.lines == 1);
	CHECK_FALSE(manager.replayAudioStats());
	CHECK(manager.replayAudio().stats().packetCount == 0);
	CHECK(manager.status(uuidOf(camera)).stats.state == CaptureState::Running);
	REQUIRE(waitFor([&] { return manager.buffer(uuidOf(camera))->stats().gopCount > 1; }, 60s));
	CHECK(manager.captureReplay() != 0);
}
