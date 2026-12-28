// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/ReplayStore.hpp"

#include "core/AudioFeed.hpp"
#include "core/AudioSlice.hpp"
#include "core/AudioTail.hpp"
#include "core/GopReader.hpp"

#include "AllocationCounter.hpp"
#include "AudioRecording.hpp"
#include "FakeAudioEncoder.hpp"
#include "StoredReplays.hpp"
#include "StoreStall.hpp"
#include "TempDirectory.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AudioEncoder;
using tapeloop::AudioEncodeStatus;
using tapeloop::AudioFeed;
using tapeloop::AudioFormat;
using tapeloop::AudioPacketSink;
using tapeloop::AudioRead;
using tapeloop::AudioRing;
using tapeloop::AudioRun;
using tapeloop::AudioSlice;
using tapeloop::CapturedAudio;
using tapeloop::CaptureSource;
using tapeloop::Clip;
using tapeloop::EncodedAudioPacket;
using tapeloop::Gop;
using tapeloop::kAudioRunIdle;
using tapeloop::kAudioTailLimit;
using tapeloop::Nanoseconds;
using tapeloop::ReplayCapture;
using tapeloop::ReplayFiles;
using tapeloop::ReplayIndex;
using tapeloop::ReplayStore;
using tapeloop::StoredGops;
using tapeloop::StoredSource;
using tapeloop::StoreResult;
using tapeloop::test::AllocationFailure;
using tapeloop::test::captureOf;
using tapeloop::test::CollectedAudio;
using tapeloop::test::FakeAudioEncoder;
using tapeloop::test::Gops;
using tapeloop::test::kGopLength;
using tapeloop::test::kStereo;
using tapeloop::test::makeGops;
using tapeloop::test::readAudioBack;
using tapeloop::test::readManifest;
using tapeloop::test::Recording;
using tapeloop::test::sameAudio;
using tapeloop::test::sourceOf;
using tapeloop::test::StoreStall;
using tapeloop::test::TempDirectory;

namespace fs = std::filesystem;

namespace {

constexpr Nanoseconds kPacket = 10ms;
constexpr size_t kPacketFrames = 480;
// How often the audio thread looks for audio.
constexpr Nanoseconds kDrain = 20ms;
constexpr Nanoseconds kStart = 100s;
constexpr size_t kGops = 24;
// What the encoder holds back and the audio thread's round make of a source that is on time.
constexpr Nanoseconds kUsualWait = 100ms;
// Times come from numbers of samples, rounded.
constexpr Nanoseconds kRounding = 1us;

// Holds this many packets back on top of what the fake one does, as an encoder that is slow to
// give them out.
class SlowEncoder final : public AudioEncoder {
public:
	explicit SlowEncoder(size_t held) : held_(held) {}

	AudioEncodeStatus start(const AudioFormat &format, Nanoseconds time) noexcept override
	{
		given_.packets.clear();
		return fake_.start(format, time);
	}

	std::shared_ptr<const AudioRun> run() const noexcept override { return fake_.run(); }

	AudioEncodeStatus encode(std::span<const float *const> planes, uint32_t frames,
				 AudioPacketSink &sink) noexcept override
	{
		const AudioEncodeStatus status = fake_.encode(planes, frames, given_);
		giveOut(sink, held_);
		return status;
	}

	AudioEncodeStatus finish(AudioPacketSink &sink) noexcept override
	{
		const AudioEncodeStatus status = fake_.finish(given_);
		giveOut(sink, 0);
		return status;
	}

private:
	void giveOut(AudioPacketSink &sink, size_t keep) noexcept
	{
		std::vector<CollectedAudio::Packet> &packets = given_.packets;
		if (packets.size() <= keep) {
			return;
		}
		const auto last = packets.end() - static_cast<std::ptrdiff_t>(keep);
		for (auto packet = packets.begin(); packet != last; ++packet) {
			sink.take({packet->data, packet->time, packet->samples, packet->preroll});
		}
		packets.erase(packets.begin(), last);
	}

	FakeAudioEncoder fake_;
	CollectedAudio given_;
	size_t held_;
};

// The last pictures shown by this time, captured then with the sound the ring has for them.
ReplayCapture captureAt(Nanoseconds now, const fs::path &folder, const AudioRing &ring,
			const std::string &stem = "replay")
{
	const auto last = static_cast<int64_t>(now.count() / 1'000'000 * 60 / 1000) - 1;
	const Gops gops = makeGops(kGops, (last / kGopLength + 1 - static_cast<int64_t>(kGops)) * kGopLength);
	const Nanoseconds out = gops.back()->packets()[static_cast<size_t>(last % kGopLength)].time;
	std::vector<CaptureSource> sources;
	for (const char *key : {"a", "b"}) {
		CaptureSource source{key, key, Clip(gops, gops.front()->startTime(), out)};
		source.clip.setAudio(ring.clip(source.clip.startTime(), source.clip.endTime()));
		sources.push_back(std::move(source));
	}
	ReplayCapture capture = captureOf(folder, std::move(sources), stem);
	capture.capturedAtClock = now;
	return capture;
}

// A source, the audio thread that keeps its audio and the OBS clock, all of them in a time that
// only goes on with the test, and a store that takes the audio of its captures from there.
struct Studio {
	explicit Studio(size_t packetsHeld = 0) : encoder(packetsHeld), feed(kStereo, encoder, ring)
	{
		feed.setOn(true, now());
	}

	Nanoseconds now() const { return Nanoseconds{clock.load()}; }

	// Goes on by one packet of the source, which arrives when its first frame plays.
	void step()
	{
		if (sending && now() >= quietUntil) {
			CapturedAudio packet;
			packet.frames = kPacketFrames;
			packet.rawTime = rawTime;
			packet.arrival = now();
			packet.syncOffset = offset;
			feed.captured().push(packet, planes);
			rawTime += static_cast<uint64_t>(kPacket.count());
		}
		clock += (kPacket + slowness).count();
		if (++steps % 2 == 0) {
			feed.drain(now());
			ring.evict(now() - 5s, now());
		}
	}

	void play(Nanoseconds length)
	{
		for (const Nanoseconds until = now() + length; now() < until;) {
			step();
		}
	}

	// Goes on until no capture of the store waits for audio. Returns how long that was.
	Nanoseconds playUntilSettled()
	{
		const Nanoseconds from = now();
		while (store->settleAudio()) {
			REQUIRE(now() - from < 5s);
			step();
		}
		return now() - from;
	}

	std::string capture(const std::string &stem = "replay")
	{
		store->write(captureAt(now(), dir.path(), ring, stem));
		return stem;
	}

	TempDirectory dir;
	std::atomic<int64_t> clock{kStart.count()};
	AudioRing ring;
	SlowEncoder encoder;
	AudioFeed feed;
	bool sending = true;
	// Sends nothing until then, and goes on from what it had sent.
	Nanoseconds quietUntil{0};
	uint64_t rawTime = static_cast<uint64_t>(Nanoseconds{7s}.count());
	Nanoseconds offset{0};
	// How much longer its packets take than they last by its own clock.
	Nanoseconds slowness{0};
	uint64_t steps = 0;
	std::vector<float> silence = std::vector<float>(kPacketFrames);
	std::array<const uint8_t *, 2> planes{reinterpret_cast<const uint8_t *>(silence.data()),
					      reinterpret_cast<const uint8_t *>(silence.data())};
	std::unique_ptr<ReplayStore> store =
		std::make_unique<ReplayStore>(tapeloop::ReplayWriterConfig{}, ring, [this] { return now(); });
};

// Up to where the replay on disk has sound without a gap from its first picture on, the same
// for each of its sources.
Nanoseconds soundUntil(const fs::path &manifest)
{
	const std::optional<ReplayIndex> index = readManifest(manifest);
	REQUIRE(index);
	std::optional<Nanoseconds> all;
	for (const StoredSource &source : index->sources) {
		REQUIRE(source.gops.size() == kGops);
		Nanoseconds until = Nanoseconds::min();
		for (size_t i = 0; i < source.gops.size(); ++i) {
			const std::shared_ptr<const Gop> gop = tapeloop::test::readBack(manifest, source, i);
			REQUIRE(gop);
			const AudioSlice slice = readAudioBack(manifest, source, i, *gop);
			const auto heard =
				std::find_if(slice.packets.begin(), slice.packets.end(),
					     [](const EncodedAudioPacket &packet) { return !packet.preroll; });
			if (heard == slice.packets.end() || heard->time > std::max(until, gop->startTime())) {
				break;
			}
			until = std::max(until, slice.endTime);
		}
		CHECK(all.value_or(until) == until);
		all = until;
	}
	REQUIRE(all);
	return *all;
}

struct StoredSound {
	Nanoseconds from = Nanoseconds::max();
	Nanoseconds until = Nanoseconds::min();
};

// The first and the last sound on disk for a source, whatever comes between them.
StoredSound soundOf(const fs::path &manifest, const StoredSource &source)
{
	StoredSound sound;
	for (size_t i = 0; i < source.gops.size(); ++i) {
		const std::shared_ptr<const Gop> gop = tapeloop::test::readBack(manifest, source, i);
		REQUIRE(gop);
		const AudioSlice slice = readAudioBack(manifest, source, i, *gop);
		if (!slice.empty()) {
			sound.from = std::min(sound.from, slice.packets.front().time);
			sound.until = std::max(sound.until, slice.endTime);
		}
	}
	return sound;
}

fs::path manifestOf(const std::vector<StoreResult> &results, const std::string &stem)
{
	const auto found = std::find_if(results.begin(), results.end(), [&](const StoreResult &result) {
		return result.written && result.written->manifest.stem() == stem;
	});
	INFO("the replay " << stem);
	REQUIRE(found != results.end());
	CHECK(found->error.empty());
	return found->written->manifest;
}

fs::path writtenBy(ReplayStore &store, const std::string &stem = "replay")
{
	store.waitUntilIdle();
	return manifestOf(store.poll(), stem);
}

// A replay played from the moment it is asked for, with no picture of the buffer's left.
struct Played {
	Played(Studio &studio, const std::string &stem = "replay")
		: Played(captureAt(studio.now(), studio.dir.path(), studio.ring, stem), *studio.store)
	{
	}

	Played(ReplayCapture capture, ReplayStore &store)
		: start(capture.sources.front().clip.startTime()),
		  end(capture.sources.front().clip.endTime()),
		  gops(files, tapeloop::indexOf(capture).sources.front(), {}, tapeloop::kDefaultGopCacheBytes,
		       tapeloop::liveAudioOf(capture.sources.front().clip.audio()))
	{
		store.write(std::move(capture), files);
	}

	AudioRead last() { return gops.readAudio(end - 1s, end); }

	std::shared_ptr<ReplayFiles> files = std::make_shared<ReplayFiles>();
	Nanoseconds start;
	Nanoseconds end;
	StoredGops gops;
};

} // namespace

TEST_CASE("A replay waits for its last sound as long as the encoder holds it back")
{
	const size_t held = GENERATE(size_t{0}, size_t{15});
	const Nanoseconds slow = held * tapeloop::framesToTime(1024, 48000);
	Studio studio(held);
	studio.play(4s);
	const Nanoseconds end = captureAt(studio.now(), {}, studio.ring).sources.front().clip.endTime();
	studio.capture();
	REQUIRE(studio.store->settleAudio());

	const Nanoseconds waited = studio.playUntilSettled();
	CHECK(waited > slow);
	CHECK(waited < slow + kUsualWait);
	CHECK(soundUntil(writtenBy(*studio.store)) >= end - kRounding);
}

TEST_CASE("A replay waits for its last sound as long as its source lags")
{
	Studio studio;
	SECTION("by its sync offset")
	{
		studio.offset = -500ms;
		studio.play(4s);
	}
	SECTION("by a clock of its own that is slow, after two hours")
	{
		studio.slowness = 500ns;
		studio.play(2h);
	}
	SECTION("by a pause it does not make up for")
	{
		studio.play(4s);
		studio.quietUntil = studio.now() + 350ms;
		studio.play(200ms);
	}
	const Nanoseconds end = captureAt(studio.now(), {}, studio.ring).sources.front().clip.endTime();
	studio.capture();

	const Nanoseconds waited = studio.playUntilSettled();
	CHECK(waited > 300ms);
	CHECK(waited < 500ms + kUsualWait);
	CHECK(soundUntil(writtenBy(*studio.store)) >= end - kRounding);
}

TEST_CASE("A replay whose last sound comes too late is written with the sound there is")
{
	Studio studio;
	studio.offset = -1500ms;
	studio.play(6s);
	const Nanoseconds asked = studio.now();
	studio.capture();

	const Nanoseconds waited = studio.playUntilSettled();
	CHECK(waited >= kAudioTailLimit);
	CHECK(waited <= kAudioTailLimit + kPacket);
	const Nanoseconds until = soundUntil(writtenBy(*studio.store));
	CHECK(until > asked + kAudioTailLimit - 1500ms - kUsualWait);
	CHECK(until < asked);
}

TEST_CASE("A replay waits for a source that fell silent only while its last sound can come")
{
	Studio studio;
	studio.play(4s);
	const Nanoseconds silent = studio.now();
	studio.sending = false;
	SECTION("long before it")
	{
		studio.play(1s);
		studio.capture();
		CHECK_FALSE(studio.store->settleAudio());
	}
	SECTION("300 ms before it")
	{
		studio.play(300ms);
		studio.capture();
		const Nanoseconds waited = studio.playUntilSettled();
		CHECK(waited > 100ms);
		CHECK(waited <= kAudioRunIdle - 300ms + kDrain);
	}
	SECTION("at once")
	{
		studio.capture();
		const Nanoseconds waited = studio.playUntilSettled();
		CHECK(waited > 400ms);
		CHECK(waited <= kAudioRunIdle + kDrain);
	}
	const Nanoseconds until = soundUntil(writtenBy(*studio.store));
	CHECK(until >= silent - kRounding);
	CHECK(until <= silent + kRounding);
}

TEST_CASE("A replay without a source of audio does not wait")
{
	Studio studio;
	SECTION("none was ever heard")
	{
		studio.sending = false;
		studio.play(1s);
	}
	SECTION("its audio is not kept")
	{
		studio.feed.setOn(false, studio.now());
		studio.play(1s);
	}
	studio.capture();
	CHECK_FALSE(studio.store->settleAudio());
	CHECK(soundUntil(writtenBy(*studio.store)) == Nanoseconds::min());
}

TEST_CASE("A replay stops waiting once its audio is switched off")
{
	Studio studio;
	studio.offset = -500ms;
	studio.play(4s);
	const Nanoseconds asked = studio.now();
	studio.capture();
	studio.play(200ms);
	REQUIRE(studio.store->settleAudio());

	studio.feed.setOn(false, studio.now());
	CHECK(studio.playUntilSettled() <= kDrain);
	// All that came until then, also what the encoder held.
	CHECK(soundUntil(writtenBy(*studio.store)) >= asked - 300ms - kPacket);
}

TEST_CASE("Two replays within a second each wait for their own last sound")
{
	Studio studio;
	SECTION("until it comes")
	{
		studio.offset = -500ms;
		studio.play(4s);
		const Nanoseconds first = studio.now();
		const Nanoseconds start = captureAt(first, {}, studio.ring).sources.front().clip.startTime();
		studio.capture("first");
		studio.play(300ms);
		const Nanoseconds second = studio.now();
		studio.capture("second");
		CHECK(studio.store->settleAudio() == start);

		Nanoseconds firstSettled{0};
		while (const std::optional<Nanoseconds> earliest = studio.store->settleAudio()) {
			if (*earliest != start && firstSettled == Nanoseconds{0}) {
				firstSettled = studio.now();
			}
			REQUIRE(studio.now() - first < 3s);
			studio.step();
		}
		CHECK(firstSettled - first > 500ms - kPacket);
		CHECK(firstSettled - first < 500ms + kUsualWait);
		CHECK(studio.now() - second > 500ms - kPacket);
		CHECK(studio.now() - second < 500ms + kUsualWait);

		studio.store->waitUntilIdle();
		const std::vector<StoreResult> results = studio.store->poll();
		CHECK(soundUntil(manifestOf(results, "first")) >= first - 17ms);
		CHECK(soundUntil(manifestOf(results, "second")) >= second - 17ms);
	}
	SECTION("or for as long as either may")
	{
		studio.offset = -1500ms;
		studio.play(6s);
		const Nanoseconds first = studio.now();
		studio.capture("first");
		studio.play(300ms);
		const Nanoseconds second = studio.now();
		studio.capture("second");
		studio.playUntilSettled();
		CHECK(studio.now() - second >= kAudioTailLimit);
		CHECK(studio.now() - second <= kAudioTailLimit + kPacket);

		studio.store->waitUntilIdle();
		const std::vector<StoreResult> results = studio.store->poll();
		const Nanoseconds heard = soundUntil(manifestOf(results, "first"));
		CHECK(heard < first - 300ms);
		CHECK(soundUntil(manifestOf(results, "second")) > heard + 200ms);
	}
}

TEST_CASE("Each source of a replay has the last sound of its own window")
{
	Studio studio;
	studio.play(4s);
	ReplayCapture capture = captureAt(studio.now(), studio.dir.path(), studio.ring);
	// The buffer of the first source is the shorter one.
	const Clip &whole = capture.sources[0].clip;
	const Gops last(whole.gops().end() - 6, whole.gops().end());
	Clip shorter(last, last.front()->startTime(), whole.out());
	shorter.setAudio(studio.ring.clip(shorter.startTime(), shorter.endTime()));
	capture.sources[0].clip = std::move(shorter);
	const ReplayIndex captured = tapeloop::indexOf(capture);
	const auto files = std::make_shared<ReplayFiles>();
	std::vector<StoredSound> windows;
	std::vector<std::unique_ptr<StoredGops>> played;
	for (size_t i = 0; i < capture.sources.size(); ++i) {
		const Clip &clip = capture.sources[i].clip;
		windows.push_back({clip.startTime(), clip.endTime()});
		played.push_back(std::make_unique<StoredGops>(
			files, captured.sources[i], std::vector<std::weak_ptr<const Gop>>{},
			tapeloop::kDefaultGopCacheBytes, tapeloop::liveAudioOf(clip.audio())));
	}
	REQUIRE(windows[0].from > windows[1].from + 1s);
	studio.store->write(std::move(capture), files);
	studio.playUntilSettled();
	for (size_t i = 0; i < windows.size(); ++i) {
		const AudioRead read = played[i]->readAudio(windows[i].from, windows[i].until);
		CHECK_FALSE(read.unavailable);
		REQUIRE_FALSE(read.slice.empty());
		CHECK(read.slice.packets.front().time <= windows[i].from);
		CHECK(read.slice.endTime >= windows[i].until - kRounding);
	}

	const fs::path manifest = writtenBy(*studio.store);
	const std::optional<ReplayIndex> index = readManifest(manifest);
	REQUIRE(index);
	REQUIRE(index->sources.size() == windows.size());
	for (size_t i = 0; i < windows.size(); ++i) {
		const StoredSound sound = soundOf(manifest, index->sources[i]);
		CHECK(sound.from <= windows[i].from);
		CHECK(sound.until >= windows[i].until - kRounding);
	}
}

TEST_CASE("The store sees by itself that the last sound of a replay is there")
{
	using Clock = std::chrono::steady_clock;
	Studio studio;
	studio.play(4s);
	// The shortest of a few, since a busy machine can hold up any of them.
	Clock::duration shortest = Clock::duration::max();
	for (int i = 0; i < 5 && shortest > 500ms; ++i) {
		const Nanoseconds end = captureAt(studio.now(), {}, studio.ring).sources.front().clip.endTime();
		const std::string stem = studio.capture("replay " + std::to_string(i));
		// For the store to have looked once and be waiting.
		std::this_thread::sleep_for(50ms);
		studio.play(kUsualWait);
		const Clock::time_point there = Clock::now();
		std::vector<StoreResult> results = studio.store->poll();
		while (results.empty()) {
			REQUIRE(Clock::now() - there < 20s);
			std::this_thread::sleep_for(1ms);
			results = studio.store->poll();
		}
		shortest = std::min(shortest, Clock::now() - there);
		CHECK(soundUntil(manifestOf(results, stem)) >= end - kRounding);
	}
	CHECK(shortest <= 500ms);
}

TEST_CASE("What is asked for after a replay that waits is done after it")
{
	Studio studio;
	studio.play(4s);
	studio.capture();
	const uint64_t tags = studio.store->writeTags(studio.dir.path() / "replay.tplp", {"Goal"});
	studio.store->settleAudio();
	CHECK(studio.store->pending() == 2);
	studio.playUntilSettled();
	studio.store->waitUntilIdle();

	const std::vector<StoreResult> results = studio.store->poll();
	REQUIRE(results.size() == 2);
	CHECK(results[1].ticket == tags);
	CHECK(results[1].error.empty());
}

TEST_CASE("A replay behind a slow write takes its last sound when it is there")
{
	Studio studio;
	StoreStall stall;
	stall.stop(*studio.store, studio.dir.path());
	studio.play(4s);
	const ReplayCapture asked = captureAt(studio.now(), {}, studio.ring);
	const Nanoseconds end = asked.sources.front().clip.endTime();
	studio.capture();

	SECTION("so the ring need not keep it")
	{
		CHECK(studio.store->settleAudio() == asked.sources.front().clip.startTime());
		studio.playUntilSettled();
		studio.ring.clear();
		stall.release();
		CHECK(soundUntil(writtenBy(*studio.store)) >= end - kRounding);
	}
	SECTION("unless it is dropped")
	{
		studio.capture("newest");
		CHECK(studio.store->settleAudio());
		CHECK(studio.store->dropWaiting(0, {}, nullptr) == 1);
		studio.playUntilSettled();
		stall.release();
		studio.store->waitUntilIdle();
		const std::vector<StoreResult> results = studio.store->poll();
		REQUIRE(results.size() == 3);
		CHECK(results[0].error == ReplayStore::kDropped);
		CHECK(soundUntil(manifestOf(results, "newest")) >= end - kRounding);
	}
}

TEST_CASE("A store whose next replay waits for its last sound is not writing")
{
	Studio studio;
	StoreStall stall;
	CHECK_FALSE(studio.store->awaitsAudio());
	stall.stop(*studio.store, studio.dir.path());
	studio.play(4s);
	studio.capture();
	studio.store->writeTags(studio.dir.path() / "none.tplp", {});
	CHECK_FALSE(studio.store->awaitsAudio());

	stall.release();
	while (studio.store->pending() > 2) {
		std::this_thread::sleep_for(1ms);
	}
	CHECK(studio.store->awaitsAudio());
	studio.playUntilSettled();
	CHECK_FALSE(studio.store->awaitsAudio());
}

TEST_CASE("Replays that wait take the sound there is when told to")
{
	Studio studio;
	studio.offset = -500ms;
	studio.play(4s);
	const Nanoseconds asked = studio.now();
	studio.capture("first");
	studio.capture("second");
	studio.play(200ms);
	REQUIRE(studio.store->settleAudio());

	studio.store->endAudioWaits();
	studio.ring.clear();
	CHECK_FALSE(studio.store->settleAudio());
	studio.store->waitUntilIdle();
	const std::vector<StoreResult> results = studio.store->poll();
	for (const char *stem : {"first", "second"}) {
		const Nanoseconds until = soundUntil(manifestOf(results, stem));
		CHECK(until > asked - 300ms - kUsualWait);
		CHECK(until < asked - 300ms + kPacket);
	}
}

TEST_CASE("A replay played while it waits has its last sound once it is there")
{
	Studio studio;
	StoreStall stall;
	studio.offset = -500ms;
	stall.stop(*studio.store, studio.dir.path());
	studio.play(4s);
	const std::vector<std::shared_ptr<const tapeloop::AudioBlock>> held =
		studio.ring.clip(studio.now() - 2s, studio.now());
	Played played(studio);
	const Nanoseconds known = held.back()->endTime();
	const auto whole = [&](const AudioRead &read) {
		return !read.unavailable && !read.damaged && read.slice.endTime >= played.end - kRounding;
	};

	SECTION("and until then what it was asked for with")
	{
		// More often than one whose files never come is tried.
		for (int i = 0; i < 100; ++i) {
			const AudioRead read = played.last();
			REQUIRE(read.unavailable);
			REQUIRE(read.slice.empty());
			REQUIRE(std::string(read.reason) == "its last sound has not come yet");
		}
		const AudioRead read = played.gops.readAudio(played.start, known);
		CHECK_FALSE(read.unavailable);
		CHECK(sameAudio(read.slice,
				tapeloop::sliceAudio(studio.ring.clip(played.start, known), played.start, known)));

		studio.playUntilSettled();
		studio.ring.clear();
		const AudioRead live = played.last();
		CHECK(whole(live));
		stall.release();
		studio.store->waitUntilIdle();
		const AudioRead stored = played.last();
		CHECK(whole(stored));
		CHECK(sameAudio(live.slice, stored.slice));
	}
	SECTION("also if its files come before it is asked for any")
	{
		studio.playUntilSettled();
		stall.release();
		studio.store->waitUntilIdle();
		REQUIRE(played.gops.read(0));
		CHECK(whole(played.last()));
	}
}

TEST_CASE("A replay asked for before any sound came has it once it does")
{
	Studio studio(15);
	StoreStall stall;
	stall.stop(*studio.store, studio.dir.path());
	studio.play(200ms);
	Played played(studio);
	CHECK(studio.ring.clip(played.start, played.end).empty());
	CHECK(played.last().unavailable);

	studio.playUntilSettled();
	const AudioRead read = played.last();
	CHECK_FALSE(read.unavailable);
	CHECK(read.slice.endTime >= played.end - kRounding);
}

TEST_CASE("The sound of a replay that waits for none can be read at once")
{
	Studio studio;
	StoreStall stall;
	stall.stop(*studio.store, studio.dir.path());
	SECTION("as its source fell silent long before")
	{
		studio.play(4s);
		studio.sending = false;
		studio.play(1s);
		Played played(studio);
		CHECK_FALSE(played.last().unavailable);
		CHECK_FALSE(played.gops.readAudio(played.start, played.end).slice.empty());
	}
	SECTION("as it has no source")
	{
		studio.sending = false;
		studio.play(1s);
		Played played(studio);
		const AudioRead read = played.last();
		CHECK_FALSE(read.unavailable);
		CHECK(read.slice.empty());
	}
}

TEST_CASE("The sound of a replay whose wait ends without its last sound can be read")
{
	Studio studio;
	StoreStall stall;
	studio.offset = -500ms;
	stall.stop(*studio.store, studio.dir.path());
	studio.play(4s);
	Played played(studio);
	const Nanoseconds known = studio.ring.clip(played.start, played.end).back()->endTime();
	REQUIRE(played.last().unavailable);

	SECTION("as it was told to end")
	{
		studio.play(200ms);
		studio.store->endAudioWaits();
		const AudioRead read = played.last();
		CHECK_FALSE(read.unavailable);
		CHECK(read.slice.endTime > known + 100ms);
	}
	SECTION("as it was dropped, for as long as the ring has it")
	{
		studio.capture("newest");
		REQUIRE(studio.store->dropWaiting(0, {}, nullptr) == 1);
		int tries = 0;
		while (played.last().unavailable) {
			REQUIRE(++tries < 100);
		}
	}
}

TEST_CASE("A replay with no memory for its last sound keeps all it was asked for with")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("no allocation can fail here");
	}
	Studio studio;
	studio.offset = -500ms;
	StoreStall stall;
	stall.stop(*studio.store, studio.dir.path());
	studio.play(4s);
	std::vector<Nanoseconds> known;
	for (bool failed = true; failed;) {
		Played played(studio, "replay " + std::to_string(known.size()));
		known.push_back(studio.ring.clip(played.start, played.end).back()->endTime());
		studio.play(200ms);
		{
			const AllocationFailure failure(known.size() - 1);
			studio.store->endAudioWaits();
			failed = failure.triggered();
		}
		const AudioRead read = played.last();
		REQUIRE_FALSE(read.unavailable);
		REQUIRE((read.slice.endTime == known.back()) == failed);
	}
	CHECK(known.size() > 4);

	stall.release();
	studio.store->waitUntilIdle();
	const std::vector<StoreResult> results = studio.store->poll();
	for (size_t i = 0; i + 1 < known.size(); ++i) {
		CHECK(soundUntil(manifestOf(results, "replay " + std::to_string(i))) == known[i]);
	}
}

TEST_CASE("Replays are played on another thread while their last sound comes")
{
	Studio studio;
	studio.offset = -100ms;
	studio.play(4s);
	for (int i = 0; i < 20; ++i) {
		Played played(studio, "replay " + std::to_string(i));
		std::atomic<bool> heard{false};
		std::thread player([&] {
			while (played.last().unavailable) {
				std::this_thread::yield();
			}
			heard = true;
		});
		while (!heard) {
			studio.step();
			studio.store->settleAudio();
		}
		player.join();
		CHECK(played.last().slice.endTime >= played.end - kRounding);
	}
}

TEST_CASE("Nobody who waits for the store waits for the last sound of a replay")
{
	using Clock = std::chrono::steady_clock;
	const auto now = [] {
		return std::chrono::duration_cast<Nanoseconds>(Clock::now().time_since_epoch());
	};

	TempDirectory dir;
	const Nanoseconds start = now();
	Recording recording(start - 3s);
	recording.recordUntil(start - 500ms);
	recording.ring().expectMore(true);
	auto store = std::make_unique<ReplayStore>(tapeloop::ReplayWriterConfig{}, recording.ring(), now);
	store->write(captureAt(start, dir.path(), recording.ring(), "first"));
	store->write(captureAt(start, dir.path(), recording.ring(), "second"));
	recording.recordUntil(start - 300ms);
	REQUIRE(store->settleAudio());

	const Clock::time_point before = Clock::now();
	SECTION("until it is idle")
	{
		// Asked for behind a wait already under way.
		std::this_thread::sleep_for(50ms);
		store->waitUntilIdle();
		CHECK(store->pending() == 0);
	}
	SECTION("to close it")
	{
		store.reset();
	}
	CHECK(Clock::now() - before < 700ms);
	for (const char *stem : {"first.tplp", "second.tplp"}) {
		CHECK(soundUntil(dir.path() / stem) > start - 400ms);
	}
}

TEST_CASE("Replays wait for their last sound while the audio thread keeps it")
{
	TempDirectory dir;
	AudioRing ring;
	SlowEncoder encoder(2);
	AudioFeed feed(kStereo, encoder, ring);
	// Goes on only with the audio thread, so no wait ends because the machine is slow.
	std::atomic<int64_t> clock{kStart.count()};
	const auto now = [&] {
		return Nanoseconds{clock.load()};
	};
	feed.setOn(true, now());
	ReplayStore store({}, ring, now);

	std::atomic<bool> done{false};
	std::thread audio([&] {
		const std::vector<float> silence(kPacketFrames);
		const std::array<const uint8_t *, 2> planes{reinterpret_cast<const uint8_t *>(silence.data()),
							    reinterpret_cast<const uint8_t *>(silence.data())};
		while (!done) {
			CapturedAudio packet;
			packet.frames = kPacketFrames;
			packet.rawTime = static_cast<uint64_t>(now().count());
			packet.arrival = now();
			feed.captured().push(packet, planes);
			clock += kPacket.count();
			feed.drain(now());
			std::this_thread::sleep_for(2ms);
		}
	});

	std::vector<std::pair<std::string, Nanoseconds>> asked;
	for (int i = 0; i < 6; ++i) {
		for (const Nanoseconds next = now() + 60ms; now() < next;) {
			std::this_thread::sleep_for(1ms);
		}
		const std::string stem = "replay " + std::to_string(i);
		ReplayCapture capture = captureAt(now(), dir.path(), ring, stem);
		asked.emplace_back(stem, capture.sources.front().clip.endTime());
		store.write(std::move(capture));
		ring.evict(store.settleAudio().value_or(now()), now());
	}
	while (store.settleAudio()) {
		std::this_thread::sleep_for(1ms);
	}
	store.waitUntilIdle();
	done = true;
	audio.join();

	const std::vector<StoreResult> results = store.poll();
	CHECK(results.size() == asked.size());
	for (const auto &[stem, end] : asked) {
		const fs::path manifest = manifestOf(results, stem);
		const std::optional<ReplayIndex> index = readManifest(manifest);
		REQUIRE(index);
		for (const StoredSource &source : index->sources) {
			CHECK(soundOf(manifest, source).until >= end - kRounding);
		}
	}
}
