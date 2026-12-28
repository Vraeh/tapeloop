// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "AacAudio.hpp"
#include "AudioFeed.hpp"
#include "ObsFixture.hpp"
#include "TestPattern.hpp"
#include "ViewComputer.hpp"

#include "core/AudioIntake.hpp"
#include "core/BufferSettings.hpp"
#include "core/MediaTime.hpp"
#include "obs/CaptureManager.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <obs.hpp>
#include <util/platform.h>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

using namespace std::chrono_literals;
using tapeloop::AudioIntakeStats;
using tapeloop::BufferSettings;
using tapeloop::kNoAudioAfter;
using tapeloop::Nanoseconds;
using tapeloop::obs::CaptureManager;
using tapeloop::test::AudioFeed;
using tapeloop::test::IdleHost;
using tapeloop::test::makeAacEncoder;
using tapeloop::test::ObsFixture;
using tapeloop::test::ViewComputer;
using tapeloop::test::waitFor;

namespace {

constexpr const char *kGoneUuid = "4f8beeda-0000-4000-8000-000000000001";

// A frontend on air, which starts the buffers with each scene collection.
class StreamingHost : public IdleHost {
public:
	bool streamingActive() const override { return true; }
};

OBSSourceAutoRelease createMic(const char *name = "Mic")
{
	return obs_source_create(tapeloop::test::kSilenceId, name, nullptr, nullptr);
}

std::string uuidOf(const obs_source_t *source)
{
	return obs_source_get_uuid(source);
}

// Lets go of the last reference and waits until libobs has destroyed the source.
void destroy(OBSSourceAutoRelease &source)
{
	OBSWeakSourceAutoRelease weak = obs_source_get_weak_source(source);
	source = nullptr;
	REQUIRE(waitFor([&] { return obs_weak_source_expired(weak); }, 20s));
	obs_wait_for_destroy_queue();
}

// A manager whose clock the test sets. It starts at the time of the OBS clock, which the
// packets have.
class Listener {
public:
	explicit Listener(const std::string &uuid = "") : manager_(host_, {}, computer_.conditions(), makeAacEncoder)
	{
		computer_.now = Nanoseconds(static_cast<int64_t>(os_gettime_ns()));
		choose(uuid);
	}

	CaptureManager &manager() noexcept { return manager_; }
	Nanoseconds now() const noexcept { return computer_.now; }
	void setNow(Nanoseconds now) noexcept { computer_.now = now; }
	bool saysIt() const { return manager_.noReplayAudioReceived(); }

	void choose(const std::string &uuid)
	{
		BufferSettings settings = manager_.settings();
		settings.replayAudio = {uuid, ""};
		manager_.setSettings(settings);
	}

	// Sends a packet and returns when it came.
	Nanoseconds receive(AudioFeed &feed)
	{
		const std::optional<Nanoseconds> before = lastArrival();
		feed.push();
		REQUIRE(waitFor([&] { return lastArrival() != before; }, 20s));
		return *lastArrival();
	}

	// Whether it is said once kNoAudioAfter has passed since then, and not a nanosecond
	// sooner. The clock stays there.
	bool saysItAfter(Nanoseconds since)
	{
		setNow(since + kNoAudioAfter - 1ns);
		const bool sooner = saysIt();
		setNow(since + kNoAudioAfter);
		return !sooner && saysIt();
	}

private:
	std::optional<Nanoseconds> lastArrival() const
	{
		const std::optional<AudioIntakeStats> stats = manager_.replayAudioStats();
		return stats ? stats->lastArrival : std::nullopt;
	}

	IdleHost host_;
	ViewComputer computer_;
	CaptureManager manager_;
};

} // namespace

TEST_CASE_METHOD(ObsFixture, "a replay audio source that stops sending is noticed until it sends again",
		 "[obs][manager][audio]")
{
	OBSSourceAutoRelease mic = createMic();
	AudioFeed feed(mic);
	const bool muted = GENERATE(false, true);
	CAPTURE(muted);
	obs_source_set_muted(mic, muted);
	Listener listener(uuidOf(mic));
	REQUIRE(listener.manager().manualStart());

	CHECK(listener.saysItAfter(listener.receive(feed)));
	listener.setNow(listener.now() + 1h);
	CHECK(listener.saysIt());

	const Nanoseconds back = listener.receive(feed);
	listener.setNow(back + 1ms);
	CHECK_FALSE(listener.saysIt());
	CHECK(listener.saysItAfter(back));
}

TEST_CASE_METHOD(ObsFixture, "a replay audio source that never sends is noticed", "[obs][manager][audio]")
{
	OBSSourceAutoRelease mic = createMic();
	const std::string micUuid = uuidOf(mic);
	// The other two are a source OBS does not have and a UUID no source can have.
	const std::string chosen = GENERATE_COPY(micUuid, std::string(kGoneUuid), std::string("mic"));
	CAPTURE(chosen);
	Listener listener(chosen);
	const Nanoseconds start = listener.now();
	REQUIRE(listener.manager().manualStart());
	CHECK_FALSE(listener.saysIt());

	// Nothing that leaves the choice as it is counts anew.
	listener.setNow(start + 3s);
	listener.manager().poll();
	BufferSettings edited = listener.manager().settings();
	edited.length = 90s;
	listener.manager().setSettings(edited);
	obs_source_set_name(mic, "Commentary");
	listener.manager().poll();
	CHECK(listener.saysItAfter(start));
	listener.manager().poll();
	CHECK(listener.saysIt());
}

TEST_CASE_METHOD(ObsFixture, "no replay audio is missed while the buffers are off or no source is chosen",
		 "[obs][manager][audio]")
{
	OBSSourceAutoRelease mic = createMic();
	const std::string micUuid = uuidOf(mic);
	const std::string chosen = GENERATE_COPY(micUuid, std::string(kGoneUuid));
	CAPTURE(chosen);
	Listener listener(chosen);
	const auto neverSaysIt = [&] {
		listener.setNow(listener.now() + 1h);
		const bool before = listener.saysIt();
		listener.manager().poll();
		return !before && !listener.saysIt();
	};
	CHECK(neverSaysIt());

	const Nanoseconds start = listener.now();
	REQUIRE(listener.manager().manualStart());
	CHECK(listener.saysItAfter(start));

	SECTION("the buffers stop and start again")
	{
		REQUIRE(listener.manager().manualStop());
		CHECK_FALSE(listener.saysIt());
		CHECK(neverSaysIt());

		const Nanoseconds again = listener.now();
		REQUIRE(listener.manager().manualStart());
		CHECK(listener.saysItAfter(again));
	}
	SECTION("the source is no longer chosen")
	{
		listener.choose("");
		CHECK_FALSE(listener.saysIt());
		CHECK(neverSaysIt());

		const Nanoseconds again = listener.now();
		listener.choose(chosen);
		CHECK(listener.saysItAfter(again));
	}
	SECTION("OBS exits")
	{
		listener.manager().onExit();
		CHECK_FALSE(listener.saysIt());
		CHECK(neverSaysIt());
	}
}

TEST_CASE_METHOD(ObsFixture, "a replay audio source has its time to send from the start of the buffers",
		 "[obs][manager][audio]")
{
	OBSSourceAutoRelease mic = createMic();
	AudioFeed feed(mic);
	Listener listener(uuidOf(mic));
	// Heard while the buffers are stopped, long before they start and a moment before.
	for (const Nanoseconds before : {Nanoseconds(1h), Nanoseconds(2s)}) {
		CAPTURE(before.count());
		const Nanoseconds start = listener.receive(feed) + before;
		listener.setNow(start);
		listener.manager().poll();
		CHECK_FALSE(listener.saysIt());
		REQUIRE(listener.manager().manualStart());
		CHECK(listener.saysItAfter(start));
		REQUIRE(listener.manager().manualStop());
	}
}

TEST_CASE_METHOD(ObsFixture, "each replay audio source has its own time to send", "[obs][manager][audio]")
{
	OBSSourceAutoRelease mic = createMic();
	OBSSourceAutoRelease desktop = createMic("Desktop");
	AudioFeed fromMic(mic);
	AudioFeed fromDesktop(desktop);
	const std::string desktopUuid = uuidOf(desktop);
	const std::string next = GENERATE_COPY(desktopUuid, std::string(kGoneUuid));
	CAPTURE(next);
	Listener listener(uuidOf(mic));
	REQUIRE(listener.manager().manualStart());
	const Nanoseconds last = listener.receive(fromMic);

	SECTION("after one that was sending")
	{
		const Nanoseconds change = last + 2s;
		listener.setNow(change);
		listener.choose(next);
		CHECK(listener.saysItAfter(change));
	}
	SECTION("after one that had been silent")
	{
		REQUIRE(listener.saysItAfter(last));
		const Nanoseconds change = listener.now();
		listener.choose(next);
		CHECK_FALSE(listener.saysIt());
		CHECK(listener.saysItAfter(change));

		// And back.
		const Nanoseconds back = listener.now();
		listener.choose(uuidOf(mic));
		CHECK_FALSE(listener.saysIt());
		CHECK(listener.saysItAfter(back));
	}
	SECTION("and what the one before sends does not count")
	{
		listener.choose(uuidOf(desktop));
		listener.receive(fromDesktop);
		const Nanoseconds change = last + 1h;
		listener.setNow(change);
		listener.choose(kGoneUuid);
		fromMic.push();
		fromDesktop.push();
		CHECK(listener.saysItAfter(change));
	}
}

TEST_CASE_METHOD(ObsFixture, "replay audio that cannot be captured is noticed until it can", "[obs][manager][audio]")
{
	OBSSourceAutoRelease mic = createMic();
	REQUIRE(removeAudio());
	Listener listener(uuidOf(mic));
	const Nanoseconds start = listener.now();
	REQUIRE(listener.manager().manualStart());
	REQUIRE_FALSE(listener.manager().replayAudioStats());
	listener.setNow(start + 3s);
	listener.manager().poll();
	CHECK(listener.saysItAfter(start));

	const obs_audio_info audio = {48000, SPEAKERS_STEREO};
	REQUIRE(obs_reset_audio(&audio));
	listener.manager().poll();
	CHECK(listener.saysIt());
	AudioFeed feed(mic);
	const Nanoseconds first = listener.receive(feed);
	listener.setNow(first + 1ms);
	CHECK_FALSE(listener.saysIt());
}

TEST_CASE_METHOD(ObsFixture, "a replay audio source that goes from OBS is noticed until it is back",
		 "[obs][manager][audio]")
{
	// As the frontend has a global audio device, which is found again by its name.
	constexpr uint32_t kChannel = 3;
	OBSSourceAutoRelease mic = createMic();
	const std::string uuid = uuidOf(mic);
	OBSDataAutoRelease saved = obs_save_source(mic);
	obs_set_output_source(kChannel, mic);
	Listener listener(uuid);
	REQUIRE(listener.manager().manualStart());
	Nanoseconds last{0};
	{
		AudioFeed feed(mic);
		last = listener.receive(feed);
	}

	obs_set_output_source(kChannel, nullptr);
	destroy(mic);
	listener.setNow(last + 2s);
	listener.manager().poll();
	CHECK(listener.saysItAfter(last));

	SECTION("the same one, which is awaited no longer than it was")
	{
		mic = obs_load_source(saved);
		REQUIRE(uuidOf(mic) == uuid);
		listener.manager().poll();
		CHECK(listener.saysIt());
		AudioFeed feed(mic);
		const Nanoseconds back = listener.receive(feed);
		listener.setNow(back + 1ms);
		CHECK_FALSE(listener.saysIt());
	}
	SECTION("another of its name")
	{
		mic = createMic();
		obs_set_output_source(kChannel, mic);
		const Nanoseconds found = listener.now();
		listener.manager().poll();
		REQUIRE(listener.manager().settings().replayAudio.uuid == uuidOf(mic));
		CHECK_FALSE(listener.saysIt());
		CHECK(listener.saysItAfter(found));
	}
	SECTION("either of them, heard before the next poll")
	{
		const bool same = GENERATE(true, false);
		CAPTURE(same);
		mic = same ? OBSSourceAutoRelease(obs_load_source(saved)) : createMic();
		CHECK(listener.saysIt());
		AudioFeed feed(mic);
		const Nanoseconds back = listener.receive(feed);
		const Nanoseconds found = back + 1ms;
		listener.setNow(found);
		CHECK_FALSE(listener.saysIt());
		listener.manager().poll();
		CHECK_FALSE(listener.saysIt());
		CHECK(listener.saysItAfter(same ? back : found));
	}
	obs_set_output_source(kChannel, nullptr);
}

TEST_CASE_METHOD(ObsFixture, "a scene collection that comes back awaits its replay audio anew", "[obs][manager][audio]")
{
	StreamingHost host;
	ViewComputer computer;
	CaptureManager manager(host, {}, computer.conditions());
	BufferSettings settings;
	settings.startWithOutputs = true;
	settings.replayAudio = {kGoneUuid, "Mic"};
	manager.setSettings(settings);
	OBSDataAutoRelease collection = obs_data_create();
	manager.save(collection);
	manager.load(collection);
	REQUIRE(manager.settings().replayAudio.uuid == kGoneUuid);
	computer.now += kNoAudioAfter;
	REQUIRE(manager.noReplayAudioReceived());

	manager.onSceneCollectionCleanup();
	CHECK_FALSE(manager.noReplayAudioReceived());
	manager.load(collection);
	REQUIRE(manager.settings().replayAudio.uuid == kGoneUuid);
	CHECK_FALSE(manager.noReplayAudioReceived());
	computer.now += kNoAudioAfter - 1ns;
	CHECK_FALSE(manager.noReplayAudioReceived());
	computer.now += 1ns;
	CHECK(manager.noReplayAudioReceived());
}
