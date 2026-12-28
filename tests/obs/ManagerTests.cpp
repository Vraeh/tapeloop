// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "../core/LeaseHolder.hpp"
#include "../core/StoredReplays.hpp"
#include "../core/TempDirectory.hpp"
#include "AacAudio.hpp"
#include "AllocationCounter.hpp"
#include "AudioFeed.hpp"
#include "BusyAudio.hpp"
#include "HeldStops.hpp"
#include "LogCounter.hpp"
#include "Mp4Reader.hpp"
#include "ObsFixture.hpp"
#include "TestEncoders.hpp"
#include "TestPattern.hpp"
#include "UiTasks.hpp"
#include "ViewComputer.hpp"

#include "core/AudioIntake.hpp"
#include "core/EncoderPolicy.hpp"
#include "core/FileIo.hpp"
#include "core/GopReader.hpp"
#include "core/ReplayPlayerState.hpp"
#include "core/ReplayWriter.hpp"
#include "decode/Mp4Writer.hpp"
#include "obs/AirComposition.hpp"
#include "obs/AirEvents.hpp"
#include "obs/CaptureManager.hpp"
#include "obs/ManagerDockBackend.hpp"
#include "obs/ProgramMuter.hpp"
#include "obs/ReplaySource.hpp"
#include "obs/SequencePlayer.hpp"
#include "obs/SettingsData.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <obs.hpp>
#include <util/platform.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AirPhase;
using tapeloop::BufferSettings;
using tapeloop::ExportFormat;
using tapeloop::FrameSize;
using tapeloop::Replay;
using tapeloop::ReplayAudioSource;
using tapeloop::ReplayState;
using tapeloop::ReplayResolution;
using tapeloop::ResolutionMode;
using tapeloop::SavedSequenceEntry;
using tapeloop::SavedSettings;
using tapeloop::SavedSource;
using tapeloop::SequenceEntry;
using tapeloop::SourceSettings;
using tapeloop::obs::AirEvent;
using tapeloop::obs::CaptureManager;
using tapeloop::obs::CaptureState;
using tapeloop::obs::ExportStatus;
using tapeloop::obs::createSettingsData;
using tapeloop::obs::kAirChannel;
using tapeloop::obs::ProgramMuter;
using tapeloop::obs::readSettingsData;
using tapeloop::obs::SequencePlayer;
using tapeloop::test::AudioFeed;
using tapeloop::test::collectionWithAudio;
using tapeloop::test::createBusyAudio;
using tapeloop::test::createTestPattern;
using tapeloop::test::HeldStops;
using tapeloop::test::LogCounter;
using tapeloop::test::makeAacEncoder;
using tapeloop::test::ObsFixture;
using tapeloop::test::waitFor;

namespace {

namespace fs = std::filesystem;

// Stands in for the frontend: the test sets the outputs, and OBS records into a folder of
// its own.
class FakeHost : public tapeloop::obs::CaptureHost {
public:
	bool streaming = false;
	bool recording = false;
	tapeloop::test::TempDirectory dir;
	std::string folder = tapeloop::utf8FromPath(dir.path());
	std::string collection = "F\xC3\xBAtbol: Liga/2026";
	uint64_t playing = 0;

	bool streamingActive() const override { return streaming; }
	bool recordingActive() const override { return recording; }
	void requestSave() override { ++saves; }
	std::string recordingFolder() const override { return folder; }
	std::string sceneCollectionName() const override { return collection; }
	void buffersStopped() override
	{
		++stops;
		if (onStop) {
			onStop();
		}
	}

	uint64_t replayPlaying() const override { return playing; }

	int saves = 0;
	int stops = 0;
	std::function<void()> onStop;
};

std::unique_ptr<CaptureManager> makeManagerWithAudio(FakeHost &host)
{
	return std::make_unique<CaptureManager>(host, nullptr, tapeloop::obs::ViewConditions{}, makeAacEncoder);
}

// The clock a poll and a capture measure the length of a buffer on.
tapeloop::Nanoseconds obsClock()
{
	return tapeloop::Nanoseconds{static_cast<int64_t>(os_gettime_ns())};
}

std::string uuidOf(obs_source_t *source)
{
	return obs_source_get_uuid(source);
}

BufferSettings selecting(const std::string &uuid)
{
	BufferSettings settings;
	settings.sources[uuid].selected = true;
	return settings;
}

bool hasGops(const CaptureManager &manager, const std::string &uuid, size_t count)
{
	const tapeloop::SourceBuffer *buffer = manager.buffer(uuid);
	return buffer && buffer->stats().gopCount >= count;
}

const tapeloop::StoredSource &sourceOf(const Replay &replay, const std::string &uuid)
{
	for (const tapeloop::StoredSource &source : replay.index->sources) {
		if (source.key == uuid) {
			return source;
		}
	}
	FAIL("no source " << uuid);
	return replay.index->sources.front();
}

std::vector<std::string> numberedTags(int count)
{
	std::vector<std::string> tags;
	for (int i = 0; i < count; ++i) {
		tags.push_back((i < 10 ? "t0" : "t") + std::to_string(i));
	}
	return tags;
}

} // namespace

TEST_CASE_METHOD(ObsFixture, "the manager follows streaming and recording", "[obs][manager]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	manager.setSettings(selecting(uuid));
	CHECK_FALSE(manager.running());
	CHECK(manager.buffer(uuid) == nullptr);

	manager.onStreaming(true);
	CHECK(manager.running());
	CHECK(manager.status(uuid).selected);
	CHECK(manager.status(uuid).stats.state == CaptureState::Running);
	CHECK_FALSE(manager.manualStop());
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 2); }, 60s));

	manager.onRecording(true);
	manager.onStreaming(false);
	CHECK(manager.status(uuid).stats.state == CaptureState::Running);
	manager.onRecording(false);
	CHECK(manager.status(uuid).stats.state == CaptureState::Stopped);
	// The buffer stays until the next start.
	CHECK(hasGops(manager, uuid, 2));
}

TEST_CASE_METHOD(ObsFixture, "the manual control drives the buffers without auto start", "[obs][manager]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	manager.onStreaming(true);
	CHECK_FALSE(manager.running());
	CHECK(manager.manualControlEnabled());

	REQUIRE(manager.manualStart());
	CHECK(manager.status(uuid).stats.state == CaptureState::Running);
	REQUIRE(manager.manualStop());
	CHECK(manager.status(uuid).stats.state == CaptureState::Stopped);

	settings.startWithOutputs = true;
	manager.setSettings(settings);
	CHECK(manager.running());
	CHECK_FALSE(manager.manualStop());
}

TEST_CASE_METHOD(ObsFixture, "the host hears when the buffers stop, unless the collection goes or OBS exits",
		 "[obs][manager]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	FakeHost host;
	CaptureManager manager(host);
	manager.setSettings(selecting(uuidOf(pattern)));
	manager.onStreaming(true);
	manager.onRecording(true);
	manager.onStreaming(false);
	CHECK(host.stops == 0);
	manager.onRecording(false);
	CHECK(host.stops == 1);
	manager.onRecording(false);
	manager.poll();
	CHECK(host.stops == 1);

	REQUIRE(manager.manualStart());
	REQUIRE(manager.manualStop());
	CHECK(host.stops == 2);

	REQUIRE(manager.manualStart());
	manager.onSceneCollectionCleanup();
	OBSDataAutoRelease nextCollection = obs_data_create();
	manager.load(nextCollection);
	CHECK_FALSE(manager.running());
	CHECK(host.stops == 2);

	manager.onStreaming(true);
	REQUIRE(manager.running());
	manager.onExit();
	manager.onStreaming(false);
	CHECK(host.stops == 2);
}

TEST_CASE_METHOD(ObsFixture, "a replay on air goes back to live when the buffers stop", "[obs][manager][air]")
{
	tapeloop::obs::registerReplaySource({});
	const tapeloop::test::UiTasks ui;
	OBSSourceAutoRelease pattern = createTestPattern(320, 180);
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	std::optional<SequencePlayer> sequence(std::in_place, manager.library(), manager.store());
	REQUIRE(sequence->player());
	ProgramMuter muter(kAirChannel, [] {});
	host.onStop = [&] {
		tapeloop::obs::handleAirEvent(tapeloop::obs::AirEvent::BuffersStopped, *sequence, manager, muter);
	};
	REQUIRE(manager.manualStart());
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 2); }, 60s));
	const uint64_t id = manager.captureReplay();
	REQUIRE(id != 0);
	REQUIRE(sequence->putOnAir(id));
	REQUIRE(sequence->air().onAir());

	REQUIRE(manager.manualStop());
	CHECK(host.stops == 1);
	CHECK(sequence->state().phase() == AirPhase::Live);
	CHECK_FALSE(sequence->air().onAir());
	OBSSourceAutoRelease onChannel = obs_get_output_source(kAirChannel);
	CHECK(onChannel.Get() == nullptr);

	manager.finishWrites();
	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "selecting and unselecting a source while the buffers run", "[obs][manager]")
{
	OBSSourceAutoRelease first = createTestPattern(640, 360);
	OBSSourceAutoRelease second = createTestPattern(320, 180);
	FakeHost host;
	CaptureManager manager(host);
	REQUIRE(manager.manualStart());

	BufferSettings settings = selecting(uuidOf(first));
	manager.setSettings(settings);
	CHECK(manager.status(uuidOf(first)).stats.state == CaptureState::Running);

	settings.sources[uuidOf(second)].selected = true;
	manager.setSettings(settings);
	CHECK(manager.status(uuidOf(second)).stats.state == CaptureState::Running);
	CHECK(manager.status(uuidOf(second)).stats.outputSize == FrameSize{320, 180});

	settings.sources[uuidOf(first)].selected = false;
	manager.setSettings(settings);
	CHECK(manager.buffer(uuidOf(first)) == nullptr);
	CHECK(manager.status(uuidOf(second)).stats.state == CaptureState::Running);
}

TEST_CASE_METHOD(ObsFixture, "scene collection cleanup lets go of every source", "[obs][manager]")
{
	OBSSourceAutoRelease first = createTestPattern(640, 360);
	OBSSourceAutoRelease second = createTestPattern(320, 180);
	const std::string firstUuid = uuidOf(first);
	const std::string secondUuid = uuidOf(second);
	OBSWeakSourceAutoRelease firstWeak = obs_source_get_weak_source(first);
	OBSWeakSourceAutoRelease secondWeak = obs_source_get_weak_source(second);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(firstUuid);
	settings.sources[secondUuid].selected = true;
	manager.setSettings(settings);
	manager.onStreaming(true);
	REQUIRE(manager.status(firstUuid).stats.state == CaptureState::Running);
	REQUIRE(manager.status(secondUuid).stats.state == CaptureState::Running);

	// With the test's own references gone, the captures still keep the sources alive.
	first = nullptr;
	second = nullptr;
	CHECK_FALSE(obs_weak_source_expired(firstWeak));
	CHECK_FALSE(obs_weak_source_expired(secondWeak));

	manager.onSceneCollectionCleanup();
	// The graphics thread holds every source while it ticks them, for up to a frame.
	CHECK(waitFor([&] { return obs_weak_source_expired(firstWeak) && obs_weak_source_expired(secondWeak); }, 5s));
	CHECK(manager.buffer(firstUuid) == nullptr);
	CHECK(manager.settings().sources.empty());
}

TEST_CASE_METHOD(ObsFixture, "a source that changes size is captured again at its new size", "[obs][manager]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	manager.setSettings(selecting(uuid));
	REQUIRE(manager.manualStart());
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 2); }, 60s));
	const tapeloop::SourceBuffer *buffer = manager.buffer(uuid);

	OBSDataAutoRelease smaller = obs_data_create();
	obs_data_set_int(smaller, "width", 320);
	obs_data_set_int(smaller, "height", 180);
	obs_source_update(pattern, smaller);
	REQUIRE(waitFor([&] { return obs_source_get_width(pattern) == 320; }, 5s));

	manager.poll();
	CHECK(manager.status(uuid).stats.outputSize == FrameSize{320, 180});
	CHECK(manager.buffer(uuid) == buffer);
	const auto newest = buffer->stats().newestTime;
	REQUIRE(waitFor([&] { return buffer->stats().newestTime > newest + 1s; }, 60s));
	CHECK(buffer->stats().discontinuities == 1);
}

TEST_CASE_METHOD(ObsFixture, "a removed source stops its capture and stays stopped", "[obs][manager]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	manager.setSettings(selecting(uuid));
	REQUIRE(manager.manualStart());
	REQUIRE(manager.status(uuid).stats.state == CaptureState::Running);

	// The test still holds the source, so it can be found by its UUID.
	obs_source_remove(pattern);
	CHECK(manager.buffer(uuid) != nullptr);
	manager.poll();
	CHECK(manager.buffer(uuid) == nullptr);
	manager.poll();
	CHECK(manager.buffer(uuid) == nullptr);
	manager.setSettings(manager.settings());
	CHECK(manager.buffer(uuid) == nullptr);
}

TEST_CASE_METHOD(ObsFixture, "a retried start empties the buffer when the first try would have", "[obs][manager]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	manager.setSettings(selecting(uuid));
	REQUIRE(manager.manualStart());
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 1); }, 60s));
	REQUIRE(manager.manualStop());
	const auto previous = manager.buffer(uuid)->stats().newestTime;

	OBSDataAutoRelease sizeless = obs_data_create();
	obs_data_set_int(sizeless, "width", 0);
	obs_data_set_int(sizeless, "height", 0);
	obs_source_update(pattern, sizeless);
	REQUIRE(waitFor([&] { return obs_source_get_width(pattern) == 0; }, 5s));
	REQUIRE(manager.manualStart());
	CHECK(manager.status(uuid).stats.state == CaptureState::Waiting);

	OBSDataAutoRelease sized = obs_data_create();
	obs_data_set_int(sized, "width", 640);
	obs_data_set_int(sized, "height", 360);
	obs_source_update(pattern, sized);
	REQUIRE(waitFor([&] { return obs_source_get_width(pattern) == 640; }, 5s));
	manager.poll();
	REQUIRE(manager.status(uuid).stats.state == CaptureState::Running);
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 1); }, 60s));
	CHECK(manager.buffer(uuid)->stats().oldestTime > previous);
	CHECK(manager.buffer(uuid)->stats().discontinuities == 0);
}

TEST_CASE_METHOD(ObsFixture, "a source removed while stopped gives up its buffer at the next start", "[obs][manager]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	manager.setSettings(selecting(uuid));
	REQUIRE(manager.manualStart());
	REQUIRE(manager.manualStop());
	REQUIRE(manager.buffer(uuid) != nullptr);

	obs_source_remove(pattern);
	REQUIRE(manager.manualStart());
	CHECK(manager.buffer(uuid) == nullptr);
	manager.poll();
	CHECK(manager.buffer(uuid) == nullptr);
}

TEST_CASE_METHOD(ObsFixture, "a scene collection loaded while live starts over with its own settings", "[obs][manager]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	manager.setSettings(selecting(uuid));
	host.streaming = true;
	manager.onStreaming(true);
	REQUIRE(manager.status(uuid).stats.state == CaptureState::Running);

	BufferSettings manual = selecting(uuid);
	manual.startWithOutputs = false;
	OBSDataAutoRelease collection = obs_data_create();
	{
		CaptureManager writer(host);
		writer.setSettings(manual);
		writer.save(collection);
	}
	manager.onSceneCollectionCleanup();
	manager.load(collection);
	CHECK_FALSE(manager.running());
	CHECK(manager.buffer(uuid) == nullptr);
	CHECK(manager.manualStart());
	CHECK(manager.status(uuid).stats.state == CaptureState::Running);
	host.streaming = false;
	manager.onStreaming(false);
	CHECK(manager.running());
}

TEST_CASE_METHOD(ObsFixture, "after exit the manager starts nothing", "[obs][manager]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	manager.setSettings(selecting(uuid));
	REQUIRE(manager.manualStart());
	manager.onExit();
	CHECK(manager.buffer(uuid) == nullptr);
	manager.poll();
	manager.setSettings(selecting(uuid));
	CHECK(manager.buffer(uuid) == nullptr);
}

TEST_CASE_METHOD(ObsFixture, "settings reach a running capture at its next start", "[obs][manager]")
{
	OBSSourceAutoRelease pattern = createTestPattern(1280, 720);
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.resolution = {ResolutionMode::Fixed, 720};
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(manager.status(uuid).stats.outputSize == FrameSize{1280, 720});

	settings.resolution = {ResolutionMode::Fixed, 360};
	manager.setSettings(settings);
	CHECK(manager.status(uuid).stats.outputSize == FrameSize{1280, 720});
	REQUIRE(manager.manualStop());
	REQUIRE(manager.manualStart());
	CHECK(manager.status(uuid).stats.outputSize == FrameSize{640, 360});
}

TEST_CASE_METHOD(ObsFixture, "the manager catches up with outputs it was not told about", "[obs][manager]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	manager.setSettings(selecting(uuid));
	host.recording = true;
	manager.poll();
	CHECK(manager.running());
	CHECK(manager.status(uuid).stats.state == CaptureState::Running);
	host.recording = false;
	manager.poll();
	CHECK_FALSE(manager.running());
}

TEST_CASE_METHOD(ObsFixture, "a source too small to start is retried", "[obs][manager]")
{
	OBSSourceAutoRelease pattern = createTestPattern(0, 0);
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	manager.setSettings(selecting(uuid));
	REQUIRE(manager.manualStart());
	CHECK(manager.status(uuid).stats.state == CaptureState::Waiting);

	OBSDataAutoRelease sized = obs_data_create();
	obs_data_set_int(sized, "width", 640);
	obs_data_set_int(sized, "height", 360);
	obs_source_update(pattern, sized);
	REQUIRE(waitFor([&] { return obs_source_get_width(pattern) == 640; }, 5s));
	manager.poll();
	CHECK(manager.status(uuid).stats.state == CaptureState::Running);
}

TEST_CASE_METHOD(ObsFixture, "the memory the selected sources need is known before they start", "[obs][manager]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	OBSSourceAutoRelease other = createTestPattern(320, 180, "Other");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	// x264 first, so that the estimate is for the encoder that starts.
	settings.replayEncoder = "obs_x264";
	manager.setSettings(settings);
	const uint64_t before = manager.memoryNeeded();
	CHECK(before > 0);
	REQUIRE(manager.manualStart());
	CHECK(manager.memoryNeeded() == before);
	// Without the margin of the buffer's own budget.
	CHECK(tapeloop::nominalReplayBytes(manager.buffer(uuid)->byteBudget()) == before);
	// Twice the length, twice the need; a source not selected needs nothing.
	REQUIRE(manager.manualStop());
	settings.length = 2 * settings.lengthFor(uuid);
	manager.setSettings(settings);
	// Rounded once rather than twice.
	const uint64_t doubled = manager.memoryNeeded();
	CHECK(doubled + 2 >= 2 * before);
	CHECK(doubled <= 2 * before + 2);
	CHECK(tapeloop::obs::ManagerDockBackend(manager).memoryNeeded() == doubled);
	CHECK(tapeloop::obs::ManagerDockBackend(manager).memoryBudget() == manager.memoryBudget());
}

TEST_CASE_METHOD(ObsFixture, "the memory needed is known without waiting for the graphics", "[obs][manager]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuidOf(pattern));
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	const uint64_t before = manager.memoryNeeded();
	REQUIRE(before > 0);

	// The dock asks every second, while the graphics thread or a plugin may be holding
	// the graphics context.
	std::promise<void> held;
	std::promise<void> release;
	std::future<void> released = release.get_future();
	std::thread holder([&] {
		obs_enter_graphics();
		held.set_value();
		released.wait();
		obs_leave_graphics();
	});
	held.get_future().wait();
	std::future<uint64_t> asked = std::async(std::launch::async, [&] { return manager.memoryNeeded(); });
	const bool answered = asked.wait_for(5s) == std::future_status::ready;
	release.set_value();
	holder.join();
	CHECK(answered);
	CHECK(asked.get() == before);
}

TEST_CASE_METHOD(ObsFixture, "a source with no picture yet is counted at the canvas's size", "[obs][manager]")
{
	obs_video_info video = {};
	REQUIRE(obs_get_video_info(&video));
	OBSSourceAutoRelease blank = createTestPattern(0, 0, "Blank");
	OBSSourceAutoRelease full = createTestPattern(video.base_width, video.base_height, "Full");
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuidOf(blank));
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	const uint64_t blankNeed = manager.memoryNeeded();
	settings = selecting(uuidOf(full));
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	const uint64_t fullNeed = manager.memoryNeeded();
	CHECK(blankNeed > 0);
	CHECK(blankNeed == fullNeed);
	// The estimate follows the resolution the settings ask for.
	settings.resolution = {ResolutionMode::Fixed, video.base_height / 2};
	manager.setSettings(settings);
	CHECK(manager.memoryNeeded() < fullNeed);
}

TEST_CASE_METHOD(ObsFixture, "a buffer kept through a smaller size needs less once its length has passed",
		 "[obs][manager]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.length = tapeloop::kMinBufferLength;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	const size_t larger = manager.buffer(uuid)->byteBudget();

	OBSDataAutoRelease smaller = obs_data_create();
	obs_data_set_int(smaller, "width", 320);
	obs_data_set_int(smaller, "height", 180);
	obs_source_update(pattern, smaller);
	REQUIRE(waitFor([&] { return obs_source_get_width(pattern) == 320; }, 5s));
	manager.poll();
	REQUIRE(manager.status(uuid).stats.outputSize == FrameSize{320, 180});
	// What the larger pictures wrote is still in the buffer, and its need is the need of
	// the buffer running, not what a start would give.
	CHECK(manager.buffer(uuid)->byteBudget() == larger);
	CHECK(manager.memoryNeeded() == tapeloop::nominalReplayBytes(larger));

	REQUIRE(waitFor(
		[&] {
			manager.poll();
			return manager.buffer(uuid)->byteBudget() < larger;
		},
		std::chrono::duration_cast<std::chrono::milliseconds>(tapeloop::kMinBufferLength + 20s)));
	CHECK(manager.memoryNeeded() == tapeloop::nominalReplayBytes(manager.buffer(uuid)->byteBudget()));
}

TEST_CASE_METHOD(ObsFixture, "buffers that need more memory than the budget share it", "[obs][manager]")
{
	OBSSourceAutoRelease first = createTestPattern(320, 180, "First");
	OBSSourceAutoRelease second = createTestPattern(320, 180, "Second");
	const std::string firstUuid = uuidOf(first);
	const std::string secondUuid = uuidOf(second);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(firstUuid);
	settings.sources[secondUuid].selected = true;
	settings.startWithOutputs = false;
	settings.length = 60s;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(manager.status(firstUuid).stats.state == CaptureState::Running);
	REQUIRE(manager.status(secondUuid).stats.state == CaptureState::Running);
	// x264 at 320x180 needs a few MB for a minute; the automatic budget, a quarter of this
	// machine's memory, holds both.
	const size_t need = manager.buffer(firstUuid)->byteBudget();
	REQUIRE(need > 2u << 20);
	CHECK(manager.physicalMemory() > 0);
	CHECK(manager.memoryBudget() == manager.physicalMemory() / 4);
	CHECK_FALSE(manager.status(firstUuid).budgetLimited);

	// A budget between what both need at their bitrates and what they need with their
	// margins gives each less than its own budget, and both still hold their lengths.
	const uint64_t nominalBoth = 2 * uint64_t{tapeloop::nominalReplayBytes(need)};
	const int64_t betweenMiB = static_cast<int64_t>((nominalBoth + (uint64_t{1} << 20) - 1) >> 20);
	REQUIRE((static_cast<uint64_t>(betweenMiB) << 20) < 2 * uint64_t{need});
	settings.bufferMemoryMiB = betweenMiB;
	manager.setSettings(settings);
	CHECK(manager.buffer(firstUuid)->byteBudget() < need);
	CHECK(manager.memoryNeeded() <= manager.memoryBudget());
	CHECK_FALSE(manager.status(firstUuid).budgetLimited);
	CHECK_FALSE(manager.status(secondUuid).budgetLimited);

	// A budget of 2 MiB holds neither: each gets its share, the same part of its need.
	settings.bufferMemoryMiB = 2;
	manager.setSettings(settings);
	CHECK(manager.memoryBudget() == 2u << 20);
	CHECK(manager.memoryNeeded() > manager.memoryBudget());
	const size_t firstShare = manager.buffer(firstUuid)->byteBudget();
	const size_t secondShare = manager.buffer(secondUuid)->byteBudget();
	CHECK(firstShare + secondShare <= 2u << 20);
	CHECK(firstShare >= (1u << 20) - 1);
	CHECK(manager.status(firstUuid).budgetLimited);
	CHECK(manager.status(secondUuid).budgetLimited);
	// The dock marks each running buffer that holds less than its length.
	REQUIRE(waitFor([&] { return hasGops(manager, firstUuid, 4); }, 60s));
	const tapeloop::ui::DockSource shown = [&] {
		for (const tapeloop::ui::DockSource &source : tapeloop::obs::ManagerDockBackend(manager).sources()) {
			if (source.uuid == firstUuid) {
				return source;
			}
		}
		return tapeloop::ui::DockSource{};
	}();
	CHECK(shown.budgetLimited);

	// One buffer stopping leaves the other the whole budget; within it, all it needs.
	settings.sources[secondUuid].selected = false;
	settings.bufferMemoryMiB = 64;
	manager.setSettings(settings);
	CHECK(manager.buffer(firstUuid)->byteBudget() == need);
	CHECK_FALSE(manager.status(firstUuid).budgetLimited);
	manager.manualStop();
	CHECK_FALSE(manager.status(firstUuid).budgetLimited);
}

TEST_CASE_METHOD(ObsFixture, "a buffer that starts in a poll gets its share of the budget", "[obs][manager]")
{
	OBSSourceAutoRelease first = createTestPattern(320, 180, "First");
	OBSSourceAutoRelease late = createTestPattern(0, 0, "Late");
	const std::string firstUuid = uuidOf(first);
	const std::string lateUuid = uuidOf(late);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(firstUuid);
	settings.sources[lateUuid].selected = true;
	settings.startWithOutputs = false;
	settings.length = 60s;
	settings.bufferMemoryMiB = 2;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(manager.status(firstUuid).stats.state == CaptureState::Running);
	const size_t alone = manager.buffer(firstUuid)->byteBudget();

	OBSDataAutoRelease sized = obs_data_create();
	obs_data_set_int(sized, "width", 320);
	obs_data_set_int(sized, "height", 180);
	obs_source_update(late, sized);
	REQUIRE(waitFor([&] { return obs_source_get_width(late) == 320; }, 5s));
	manager.poll();
	REQUIRE(manager.status(lateUuid).stats.state == CaptureState::Running);
	CHECK(manager.buffer(firstUuid)->byteBudget() < alone);
	CHECK(manager.buffer(firstUuid)->byteBudget() + manager.buffer(lateUuid)->byteBudget() <= 2u << 20);
}

TEST_CASE_METHOD(ObsFixture, "a buffer whose chosen encoder cannot start says so", "[obs][manager]")
{
	// The NVENC stand-ins refuse to start until a test enables them, as NVENC does
	// without its driver.
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	tapeloop::obs::ManagerDockBackend backend(manager);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	settings.replayEncoder = tapeloop::test::kNvencH264Id;
	manager.setSettings(settings);
	LogCounter said("the encoder chosen for replays, could not start");
	REQUIRE(manager.manualStart());
	const tapeloop::obs::CaptureStats stats = manager.status(uuid).stats;
	CHECK(stats.state == CaptureState::Running);
	CHECK(stats.encoderId != tapeloop::test::kNvencH264Id);
	CHECK(stats.choiceSkipped);
	CHECK(said.lines == 1);
	const std::vector<tapeloop::ui::DockSource> sources = backend.sources();
	const auto source = std::find_if(sources.begin(), sources.end(),
					 [&](const tapeloop::ui::DockSource &listed) { return listed.uuid == uuid; });
	REQUIRE(source != sources.end());
	CHECK(source->choiceSkipped);
	CHECK_FALSE(source->chosenEncoder);
	REQUIRE(manager.manualStop());

	// A choice OBS does not offer, as QuickSync with the iGPU turned off, says so too.
	LogCounter unavailable("the encoder chosen for replays, is not available");
	settings.replayEncoder = "obs_qsv11_v2";
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	CHECK(manager.status(uuid).stats.state == CaptureState::Running);
	CHECK(manager.status(uuid).stats.choiceSkipped);
	CHECK(unavailable.lines == 1);
	REQUIRE(manager.manualStop());

	// The automatic order has no choice to skip.
	settings.replayEncoder.clear();
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	CHECK_FALSE(manager.status(uuid).stats.choiceSkipped);
	CHECK(said.lines == 1);
	CHECK(unavailable.lines == 1);
	manager.manualStop();
}

// A manager capturing one test pattern with the given encoder, running with two GOPs.
struct NvencCapture {
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager{host};
	BufferSettings settings = selecting(uuid);

	explicit NvencCapture(const char *encoder, tapeloop::Nanoseconds length = tapeloop::kDefaultBufferLength)
	{
		tapeloop::test::enableTestNvenc();
		settings.length = length;
		settings.startWithOutputs = false;
		settings.replayEncoder = encoder;
		manager.setSettings(settings);
		REQUIRE(manager.manualStart());
		REQUIRE(manager.status(uuid).stats.encoderId == encoder);
		REQUIRE(waitFor([&] { return hasGops(manager, uuid, 2); }, 60s));
	}

	void failEncoding()
	{
		tapeloop::test::failTestNvenc(true);
		REQUIRE(waitFor([&] { return manager.status(uuid).stats.state == CaptureState::Failed; }, 60s));
		tapeloop::test::failTestNvenc(false);
	}

	std::string restartedWith()
	{
		REQUIRE(manager.manualStop());
		REQUIRE(manager.manualStart());
		return manager.status(uuid).stats.encoderId;
	}
};

TEST_CASE_METHOD(ObsFixture, "a source whose HEVC encoder fails uses that vendor's H.264 from its next start",
		 "[obs][manager]")
{
	NvencCapture capture(tapeloop::test::kNvencHevcId);
	capture.manager.poll();
	CHECK_FALSE(capture.manager.status(capture.uuid).hevcFailed);

	LogCounter noted("tries H.264 first from its next start");
	capture.failEncoding();
	capture.manager.poll();
	capture.manager.poll();
	CHECK(capture.manager.status(capture.uuid).hevcFailed);
	CHECK(noted.lines == 1);

	// The choice stays as it was; the next start goes without the encoder that failed.
	CHECK(capture.restartedWith() == tapeloop::test::kNvencH264Id);
	CHECK(capture.manager.settings().replayEncoder == tapeloop::test::kNvencHevcId);
	REQUIRE(waitFor([&] { return hasGops(capture.manager, capture.uuid, 2); }, 60s));
	CHECK(capture.manager.status(capture.uuid).stats.state == CaptureState::Running);
	CHECK(capture.manager.status(capture.uuid).hevcFailed);
	const std::vector<tapeloop::ui::DockSource> rows = tapeloop::obs::ManagerDockBackend(capture.manager).sources();
	const auto row = std::find_if(rows.begin(), rows.end(), [&](const tapeloop::ui::DockSource &source) {
		return source.uuid == capture.uuid;
	});
	REQUIRE(row != rows.end());
	CHECK(row->hevcFailed);
	// The choice gave way to its H.264, which the note of the failure says, so it is not
	// a choice that could not start.
	CHECK_FALSE(row->choiceSkipped);
	// The stand-ins take no textures, which the dock hears of as the capture says.
	CHECK(row->encoderPath == tapeloop::EncoderPath::Readback);
	CHECK(row->readbackReason == capture.manager.status(capture.uuid).stats.readbackReason);
	CHECK(row->readbackReason != tapeloop::ReadbackReason::None);

	// An encoder chosen after the failure is the one that starts.
	capture.settings.replayEncoder = "obs_x264";
	capture.manager.setSettings(capture.settings);
	CHECK(capture.restartedWith() == "obs_x264");
	capture.manager.manualStop();
}

TEST_CASE_METHOD(ObsFixture, "an HEVC failure counts when the capture stops before a poll sees it", "[obs][manager]")
{
	NvencCapture capture(tapeloop::test::kNvencHevcId);
	capture.failEncoding();
	SECTION("stopped")
	{
		CHECK(capture.restartedWith() == tapeloop::test::kNvencH264Id);
	}
	SECTION("unticked and ticked again, as during a stream")
	{
		capture.settings.sources[capture.uuid].selected = false;
		capture.manager.setSettings(capture.settings);
		capture.settings.sources[capture.uuid].selected = true;
		capture.manager.setSettings(capture.settings);
		CHECK(capture.manager.status(capture.uuid).stats.encoderId == tapeloop::test::kNvencH264Id);
	}
	CHECK(capture.manager.status(capture.uuid).hevcFailed);
	capture.manager.manualStop();
}

TEST_CASE_METHOD(ObsFixture, "a source whose H.264 encoder fails or that cannot store a packet gets no fallback",
		 "[obs][manager]")
{
	SECTION("H.264")
	{
		NvencCapture capture(tapeloop::test::kNvencH264Id);
		capture.failEncoding();
		capture.manager.poll();
		CHECK_FALSE(capture.manager.status(capture.uuid).hevcFailed);
		CHECK(capture.restartedWith() == tapeloop::test::kNvencH264Id);
		capture.manager.manualStop();
	}
	SECTION("a packet the buffer cannot store")
	{
		if (!tapeloop::test::kAllocationFailures) {
			SKIP("allocations cannot be made to fail in this configuration");
		}
		NvencCapture capture(tapeloop::test::kNvencHevcId);
		tapeloop::test::failTestNvencStore();
		REQUIRE(waitFor(
			[&] { return capture.manager.status(capture.uuid).stats.state == CaptureState::Failed; }, 60s));
		CHECK_FALSE(capture.manager.status(capture.uuid).stats.encoderFailed);
		capture.manager.poll();
		CHECK_FALSE(capture.manager.status(capture.uuid).hevcFailed);
		CHECK(capture.restartedWith() == tapeloop::test::kNvencHevcId);
		capture.manager.manualStop();
	}
}

TEST_CASE_METHOD(ObsFixture, "a source whose encoder sends no more keyframes says so once a minute", "[obs][manager]")
{
	NvencCapture capture(tapeloop::test::kNvencH264Id);
	const auto buffered = [&] {
		return capture.manager.status(capture.uuid).stats.buffer;
	};
	LogCounter said("sent no keyframe for");
	LogCounter repeated("more times since this was last said");
	capture.manager.poll();
	CHECK(said.lines == 0);

	tapeloop::test::holdTestNvencKeyframes(true);
	REQUIRE(waitFor([&] { return buffered().droppedOpenGops == 1; }, 60s));
	const tapeloop::SourceBufferStats dropped = buffered();
	capture.manager.poll();
	capture.manager.poll();
	CHECK(said.lines == 1);
	CHECK(repeated.lines == 0);
	CHECK(capture.manager.status(capture.uuid).stats.state == CaptureState::Running);

	// The buffer goes on with the next keyframe, and a second GOP dropped within the minute
	// adds no line.
	tapeloop::test::holdTestNvencKeyframes(false);
	REQUIRE(waitFor([&] { return buffered().newestTime > dropped.newestTime; }, 60s));
	tapeloop::test::holdTestNvencKeyframes(true);
	REQUIRE(waitFor([&] { return buffered().droppedOpenGops == 2; }, 60s));
	capture.manager.poll();
	CHECK(said.lines == 1);
	tapeloop::test::holdTestNvencKeyframes(false);
	capture.manager.manualStop();
}

TEST_CASE_METHOD(ObsFixture, "a running source without keyframes keeps nothing older than its length", "[obs][manager]")
{
	NvencCapture capture(tapeloop::test::kNvencH264Id, 2s);
	const auto stats = [&] {
		return capture.manager.status(capture.uuid).stats;
	};
	tapeloop::test::holdTestNvencKeyframes(true);
	REQUIRE(waitFor([&] { return stats().buffer.droppedOpenGops == 1; }, 60s));
	const tapeloop::Nanoseconds newest = stats().buffer.newestTime;
	REQUIRE(waitFor([&] { return obsClock() > newest + 2100ms; }, 60s));

	// A replay gets nothing of the footage by now, so the buffer lets go of it as well.
	CHECK(capture.manager.captureReplay() == 0);
	REQUIRE(stats().buffer.gopCount != 0);
	capture.manager.poll();
	CHECK(stats().state == CaptureState::Running);
	CHECK(stats().buffer.gopCount == 0);
	CHECK(stats().buffer.bytes == 0);
	CHECK(stats().bufferedDuration == 0s);
	capture.manager.poll();

	// The next keyframe fills it again.
	tapeloop::test::holdTestNvencKeyframes(false);
	REQUIRE(waitFor([&] { return stats().buffer.gopCount >= 2; }, 60s));
	capture.manager.poll();
	CHECK(stats().buffer.gopCount >= 2);
	capture.manager.manualStop();
}

TEST_CASE_METHOD(ObsFixture, "polling a running source leaves its buffer the whole length", "[obs][manager]")
{
	// GOPs of half a second and a length that ends halfway through one: for half of every
	// GOP, the oldest one held is out of the length back from now, but not back from the
	// newest keyframe, which is what the buffer keeps.
	constexpr tapeloop::Nanoseconds kLength = 2250ms;
	NvencCapture capture(tapeloop::test::kNvencH264Id, kLength);
	const tapeloop::SourceBuffer *buffer = capture.manager.buffer(capture.uuid);
	REQUIRE(buffer);
	const tapeloop::Nanoseconds first = buffer->stats().oldestTime;
	REQUIRE(waitFor([&] { return buffer->stats().oldestTime > first; }, 60s));

	tapeloop::Nanoseconds shortest = tapeloop::Nanoseconds::max();
	const tapeloop::Nanoseconds until = obsClock() + 2s;
	while (obsClock() < until) {
		capture.manager.poll();
		const tapeloop::Clip held = buffer->clip(tapeloop::Nanoseconds::min(), tapeloop::Nanoseconds::max());
		REQUIRE_FALSE(held.empty());
		shortest = std::min(shortest, held.gops().back()->startTime() - held.gops().front()->startTime());
		std::this_thread::sleep_for(10ms);
	}
	// The times are whole microseconds.
	CHECK(shortest >= kLength - 1ms);
	CHECK(buffer->stats().discontinuities == 0);
	capture.manager.manualStop();
}

TEST_CASE_METHOD(ObsFixture, "the manager goes on beside an encoder that never stops", "[obs][manager]")
{
	HeldStops stops;
	NvencCapture capture(tapeloop::test::kNvencH264Id);
	CaptureManager &manager = capture.manager;
	SECTION("unticked and ticked again")
	{
		capture.settings.sources[capture.uuid].selected = false;
		manager.setSettings(capture.settings);
		CHECK(manager.status(capture.uuid).stats.state == CaptureState::Stopped);
		CHECK(manager.buffer(capture.uuid) == nullptr);
		manager.poll();

		HeldStops::letGo();
		capture.settings.sources[capture.uuid].selected = true;
		manager.setSettings(capture.settings);
		CHECK(manager.status(capture.uuid).stats.state == CaptureState::Running);
		CHECK(waitFor([&] { return hasGops(manager, capture.uuid, 2); }, 60s));
		REQUIRE(manager.manualStop());
	}
	SECTION("stopped and started again")
	{
		REQUIRE(manager.manualStop());
		CHECK(manager.status(capture.uuid).stats.state == CaptureState::Failed);
		// What it held can still become a replay, and no poll starts it by itself.
		CHECK(hasGops(manager, capture.uuid, 2));
		const uint64_t id = manager.captureReplay();
		REQUIRE(id != 0);
		manager.finishWrites();
		CHECK(manager.library().find(id)->state == ReplayState::Stored);
		manager.poll();
		CHECK(manager.status(capture.uuid).stats.state == CaptureState::Failed);
		CHECK_FALSE(manager.status(capture.uuid).budgetLimited);
		CHECK(manager.memoryNeeded() > 0);
		CHECK(HeldStops::outputs().size() == 1);

		HeldStops::letGo();
		REQUIRE(manager.manualStart());
		CHECK(manager.status(capture.uuid).stats.state == CaptureState::Running);
		CHECK(waitFor([&] { return hasGops(manager, capture.uuid, 2); }, 60s));
		REQUIRE(manager.manualStop());
		CHECK(manager.status(capture.uuid).stats.state == CaptureState::Stopped);
	}
	SECTION("the scene collection is cleared")
	{
		capture.settings.activateOffAir = true;
		manager.setSettings(capture.settings);
		REQUIRE(obs_source_active(capture.pattern));
		manager.onSceneCollectionCleanup();
		CHECK(manager.buffer(capture.uuid) == nullptr);
		OBSWeakSourceAutoRelease weak = obs_source_get_weak_source(capture.pattern);
		capture.pattern = nullptr;
		CHECK(waitFor([&] { return obs_weak_source_expired(weak); }, 5s));
	}
	CHECK(HeldStops::endOutputs() == 1);
}

TEST_CASE_METHOD(ObsFixture, "OBS closing writes the replays before it stops the captures", "[obs][manager][replay]")
{
	tapeloop::obs::registerReplaySource({});
	const tapeloop::test::UiTasks ui;
	const CaptureManager *closing = nullptr;
	uint64_t id = 0;
	std::optional<ReplayState> atStop;
	HeldStops stops([&] {
		if (closing && !atStop) {
			atStop = closing->library().find(id)->state;
		}
	});
	NvencCapture capture(tapeloop::test::kNvencH264Id);
	CaptureManager &manager = capture.manager;
	std::optional<SequencePlayer> sequence(std::in_place, manager.library(), manager.store());
	id = manager.captureReplay();
	REQUIRE(id != 0);
	closing = &manager;
	ProgramMuter muter(kAirChannel, [] {});
	const auto answer = [&](AirEvent event) {
		tapeloop::obs::handleAirEvent(event, *sequence, manager, muter);
	};
	SECTION("in the order the frontend sends the events")
	{
		answer(AirEvent::ScriptingShutdown);
		CHECK(manager.buffer(capture.uuid) == nullptr);
		// Anything that still saved the collection would find the settings.
		OBSDataAutoRelease collection = obs_data_create();
		manager.save(collection);
		OBSDataAutoRelease saved = obs_data_get_obj(collection, tapeloop::obs::kSettingsKey);
		CHECK(tapeloop::loadSettings(readSettingsData(saved))->sources.at(capture.uuid).selected);
		// Neither a poll nor an edit still under way starts a capture again.
		manager.poll();
		manager.setSettings(capture.settings);
		CHECK(manager.buffer(capture.uuid) == nullptr);

		answer(AirEvent::CollectionCleanup);
		CHECK(manager.captureReplay() == 0);
		CHECK(manager.tagReplay(id, "Goal"));
		answer(AirEvent::Exit);
		CHECK(tapeloop::decodeTags(tapeloop::test::fileBytes(manager.library().find(id)->manifest)) ==
		      std::vector<std::string>{"Goal"});
	}
	SECTION("by the exit alone")
	{
		answer(AirEvent::Exit);
	}
	REQUIRE(atStop);
	CHECK(*atStop == ReplayState::Stored);
	CHECK(fs::exists(manager.library().find(id)->manifest));
	CHECK(manager.buffer(capture.uuid) == nullptr);
	CHECK(HeldStops::endOutputs() == 1);
	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "OBS closing stops the captures although the writes cannot be taken in",
		 "[obs][manager][replay]")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this configuration");
	}
	NvencCapture capture(tapeloop::test::kNvencH264Id);
	capture.settings.activateOffAir = true;
	capture.manager.setSettings(capture.settings);
	REQUIRE(obs_source_active(capture.pattern));
	REQUIRE(capture.manager.captureReplay() != 0);
	const LogCounter failed("Waiting for the replays being written failed");
	{
		// The first allocation is for the results of the store.
		const tapeloop::test::AllocationFailure failure;
		capture.manager.onExit();
		CHECK(failure.triggered());
	}
	CHECK(failed.lines == 1);
	CHECK(capture.manager.buffer(capture.uuid) == nullptr);
	CHECK_FALSE(obs_source_active(capture.pattern));
	OBSWeakSourceAutoRelease weak = obs_source_get_weak_source(capture.pattern);
	capture.pattern = nullptr;
	CHECK(waitFor([&] { return obs_weak_source_expired(weak); }, 5s));
}

namespace {

// An export slow enough to be under way until it is told to stop. On the exporter's thread it
// sets writing at its first packet and calls onEnd when it ends.
class SlowWriter final : public tapeloop::VideoFileWriter {
public:
	SlowWriter(std::atomic<bool> &writing, std::function<void()> onEnd)
		: writing_(writing),
		  onEnd_(std::move(onEnd))
	{
	}
	~SlowWriter() override { onEnd_(); }

	void open(const fs::path &path, const tapeloop::Gop &) override
	{
		const uint8_t byte = 1;
		tapeloop::File(path, tapeloop::File::Mode::CreateNew).writeAt(0, {&byte, 1});
	}
	bool fits(const tapeloop::Gop &) const override { return true; }
	void write(const tapeloop::Gop &, size_t, tapeloop::Nanoseconds) override
	{
		writing_ = true;
		std::this_thread::sleep_for(200ms);
	}
	void finish() override {}

private:
	std::atomic<bool> &writing_;
	std::function<void()> onEnd_;
};

} // namespace

TEST_CASE_METHOD(ObsFixture, "OBS closing stops the exports before it waits for the writes",
		 "[obs][manager][replay][export]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	const CaptureManager *closing = nullptr;
	uint64_t queued = 0;
	std::atomic<bool> writing = false;
	std::optional<ReplayState> atEnd;
	CaptureManager manager(host, [&] {
		return std::make_unique<SlowWriter>(writing, [&] { atEnd = closing->library().find(queued)->state; });
	});
	closing = &manager;
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 3); }, 60s));
	const uint64_t exported = manager.captureReplay();
	manager.finishWrites();
	REQUIRE(manager.exportReplay(exported, ExportFormat::Mp4));
	// The export shows as running before its writer is made, and one stopped in between
	// makes none.
	REQUIRE(waitFor([&] { return writing.load(); }, 5s));
	queued = manager.captureReplay();
	REQUIRE(queued != 0);

	manager.onExit();
	// The manager takes in what was written only while it waits for the writes.
	REQUIRE(atEnd);
	CHECK(*atEnd == ReplayState::Writing);
	CHECK(manager.library().find(queued)->state == ReplayState::Stored);
}

TEST_CASE_METHOD(ObsFixture, "settings are saved with the scene collection and loaded back", "[obs][manager]")
{
	OBSSourceAutoRelease camera = createTestPattern(640, 360, "Camera");
	OBSSourceAutoRelease wide = createTestPattern(640, 360, "Wide");
	FakeHost host;
	BufferSettings settings;
	settings.length = 90s;
	settings.resolution = {ResolutionMode::Fixed, 720};
	settings.startWithOutputs = false;
	settings.activateOffAir = true;
	settings.forceH264 = true;
	settings.replayEncoder = "obs_x264";
	settings.allowOtherAdapters = false;
	settings.sources[uuidOf(camera)] = {true, 30s, std::nullopt, std::nullopt};
	settings.sources[uuidOf(wide)] =
		SourceSettings{false, std::nullopt, ReplayResolution{ResolutionMode::Output, 1080}, false};

	OBSDataAutoRelease collection = obs_data_create();
	{
		CaptureManager manager(host);
		BufferSettings withGone = settings;
		withGone.sources["9f1c0a7e-0000-4000-8000-000000000001"] = {true, 30s, std::nullopt, std::nullopt};
		manager.setSettings(withGone);
		manager.save(collection);
	}
	OBSDataAutoRelease written = obs_data_get_obj(collection, tapeloop::obs::kSettingsKey);
	const SavedSettings saved = readSettingsData(written);
	REQUIRE(saved.sources.size() == 2);
	CHECK(saved.sources[0].name + saved.sources[1].name ==
	      (uuidOf(camera) < uuidOf(wide) ? "CameraWide" : "WideCamera"));

	CaptureManager loaded(host);
	loaded.load(collection);
	CHECK(loaded.settings() == settings);

	OBSDataAutoRelease empty = obs_data_create();
	loaded.load(empty);
	CHECK(loaded.settings() == BufferSettings{});
}

TEST_CASE_METHOD(ObsFixture, "settings of an unknown version are kept as they came", "[obs][manager]")
{
	OBSDataAutoRelease collection = obs_data_create();
	OBSDataAutoRelease future = obs_data_create();
	obs_data_set_int(future, "version", 2);
	obs_data_set_string(future, "something", "new");
	obs_data_set_obj(collection, tapeloop::obs::kSettingsKey, future);

	FakeHost host;
	CaptureManager manager(host);
	manager.load(collection);
	CHECK(manager.settings() == BufferSettings{});

	OBSDataAutoRelease saved = obs_data_create();
	manager.save(saved);
	OBSDataAutoRelease written = obs_data_get_obj(saved, tapeloop::obs::kSettingsKey);
	CHECK(obs_data_get_int(written, "version") == 2);
	CHECK(std::string(obs_data_get_string(written, "something")) == "new");

	// An edit here would not be saved, so it asks for no save.
	BufferSettings edited = manager.settings();
	edited.startWithOutputs = false;
	manager.setSettings(edited);
	manager.setSequence({{"camera", false}});
	CHECK(host.saves == 0);
}

namespace {

// A collection as a duplicate of it would be saved: the same names under UUIDs the new
// sources do not have.
OBSDataAutoRelease collectionNaming(const std::vector<SavedSource> &sources)
{
	SavedSettings saved;
	saved.lengthSeconds = 60;
	saved.resolution = "canvas";
	saved.startWithOutputs = false;
	saved.sources = sources;
	OBSDataAutoRelease data = createSettingsData(saved);
	OBSDataAutoRelease collection = obs_data_create();
	obs_data_set_obj(collection, tapeloop::obs::kSettingsKey, data);
	return collection;
}

SavedSource namedSource(const char *uuid, const char *name, bool selected)
{
	SavedSource source;
	source.uuid = uuid;
	source.name = name;
	source.selected = selected;
	return source;
}

} // namespace

TEST_CASE_METHOD(ObsFixture, "a duplicated scene collection keeps its selection by name", "[obs][manager]")
{
	OBSSourceAutoRelease camera = createTestPattern(640, 360, "Camera");
	OBSSourceAutoRelease wide = createTestPattern(640, 360, "Wide");
	SavedSource wideSaved = namedSource("4f8beeda-0000-4000-8000-000000000002", "Wide", false);
	wideSaved.lengthSeconds = 30;
	OBSDataAutoRelease collection =
		collectionNaming({namedSource("4f8beeda-0000-4000-8000-000000000001", "Camera", true), wideSaved,
				  namedSource("4f8beeda-0000-4000-8000-000000000003", "Deleted", true)});

	FakeHost host;
	CaptureManager manager(host);
	manager.load(collection);
	REQUIRE(manager.settings().sources.size() == 3);
	CHECK(manager.settings().sources.at(uuidOf(camera)).selected);
	CHECK(manager.settings().lengthFor(uuidOf(wide)) == 30s);
	CHECK(manager.manualStart());
	CHECK(manager.status(uuidOf(camera)).stats.state == CaptureState::Running);

	OBSDataAutoRelease saved = obs_data_create();
	manager.save(saved);
	OBSDataAutoRelease written = obs_data_get_obj(saved, tapeloop::obs::kSettingsKey);
	const SavedSettings again = readSettingsData(written);
	REQUIRE(again.sources.size() == 2);
	for (const SavedSource &source : again.sources) {
		CHECK((source.uuid == uuidOf(camera) || source.uuid == uuidOf(wide)));
	}
	manager.manualStop();
}

TEST_CASE_METHOD(ObsFixture, "the dock's list is saved with the settings and loaded back", "[obs][manager]")
{
	OBSSourceAutoRelease camera = createTestPattern(640, 360, "Camera");
	OBSSourceAutoRelease wide = createTestPattern(640, 360, "Wide");
	FakeHost host;
	OBSDataAutoRelease collection = obs_data_create();
	{
		CaptureManager manager(host);
		manager.setSequence({{uuidOf(wide), false},
				     {"9f1c0a7e-0000-4000-8000-000000000001", false},
				     {uuidOf(camera), true}});
		CHECK(host.saves == 1);
		manager.save(collection);
	}
	OBSDataAutoRelease written = obs_data_get_obj(collection, tapeloop::obs::kSettingsKey);
	const SavedSettings saved = readSettingsData(written);
	// The source that is gone is left out of the save.
	REQUIRE(saved.sequence.size() == 2);
	CHECK(saved.sequence[0].name == "Wide");
	CHECK_FALSE(saved.sequence[0].shown);
	CHECK(saved.sequence[1].name == "Camera");
	CHECK(saved.sequence[1].shown);

	CaptureManager loaded(host);
	loaded.load(collection);
	const std::vector<SequenceEntry> order = {{uuidOf(wide), false}, {uuidOf(camera), true}};
	CHECK(loaded.settings().sequence == order);

	// Settings saved before the list was kept load as they did, with none.
	obs_data_erase(written, "sequence");
	loaded.load(collection);
	CHECK(loaded.settings().sequence.empty());
	CHECK(loaded.settings() == BufferSettings{});
}

TEST_CASE_METHOD(ObsFixture, "a saved list edited by hand loads only what it can read", "[obs][manager]")
{
	OBSSourceAutoRelease camera = createTestPattern(640, 360, "Camera");
	OBSSourceAutoRelease wide = createTestPattern(640, 360, "Wide");
	const std::string cameraUuid = uuidOf(camera);
	const std::string wideUuid = uuidOf(wide);
	const auto loadJson = [](const std::string &sequence) {
		const std::string json = R"({"version": 1, "sequence": )" + sequence + "}";
		OBSDataAutoRelease data = obs_data_create_from_json(json.c_str());
		REQUIRE(data);
		OBSDataAutoRelease collection = obs_data_create();
		obs_data_set_obj(collection, tapeloop::obs::kSettingsKey, data);
		FakeHost host;
		CaptureManager manager(host);
		manager.load(collection);
		return manager.settings().sequence;
	};

	CHECK(loadJson(R"("camera")").empty());
	CHECK(loadJson(R"({"uuid": ")" + cameraUuid + R"("})").empty());
	CHECK(loadJson("[5, [], null]").empty());
	const std::vector<SequenceEntry> read =
		loadJson(R"([7, {"uuid": 7, "shown": false}, {}, {"uuid": "", "shown": false}, )"
			 R"({"uuid": ")" +
			 cameraUuid +
			 R"(", "shown": "no"}, )"
			 R"({"uuid": ")" +
			 cameraUuid +
			 R"(", "shown": false}, )"
			 R"({"uuid": ")" +
			 cameraUuid.substr(0, 23) +
			 R"(", "shown": false}, )"
			 R"({"uuid": ")" +
			 wideUuid +
			 R"(0", "name": 3, "shown": false}, )"
			 R"({"uuid": ")" +
			 wideUuid + R"(", "name": ["Wide"], "shown": 0}])");
	CHECK(read == std::vector<SequenceEntry>{{cameraUuid, true}, {wideUuid, true}});
}

TEST_CASE_METHOD(ObsFixture, "a duplicated scene collection keeps the dock's list by name", "[obs][manager]")
{
	OBSSourceAutoRelease camera = createTestPattern(640, 360, "Camera");
	OBSSourceAutoRelease wide = createTestPattern(640, 360, "Wide");
	SavedSettings saved;
	saved.sequence = {SavedSequenceEntry{"4f8beeda-0000-4000-8000-000000000001", "Wide", false},
			  SavedSequenceEntry{"4f8beeda-0000-4000-8000-000000000002", "Deleted", false},
			  SavedSequenceEntry{"4f8beeda-0000-4000-8000-000000000003", "Camera", true}};
	OBSDataAutoRelease data = createSettingsData(saved);
	OBSDataAutoRelease collection = obs_data_create();
	obs_data_set_obj(collection, tapeloop::obs::kSettingsKey, data);

	FakeHost host;
	CaptureManager manager(host);
	manager.load(collection);
	CHECK(manager.settings().sequence == std::vector<SequenceEntry>{{uuidOf(wide), false}, {uuidOf(camera), true}});
}

TEST_CASE_METHOD(ObsFixture, "two saved sources with one name find neither of them", "[obs][manager]")
{
	// libobs renames an input that would share another input's name, so the ambiguity a
	// collection can hold among inputs is two saved entries naming the same one.
	OBSSourceAutoRelease camera = createTestPattern(640, 360, "Camera");
	OBSDataAutoRelease collection =
		collectionNaming({namedSource("4f8beeda-0000-4000-8000-000000000001", "Camera", true),
				  namedSource("4f8beeda-0000-4000-8000-000000000002", "Camera", false)});

	FakeHost host;
	CaptureManager manager(host);
	manager.load(collection);
	CHECK(manager.settings().selectedSources() == std::vector<std::string>{"4f8beeda-0000-4000-8000-000000000001"});
	CHECK_FALSE(manager.status(uuidOf(camera)).selected);

	OBSDataAutoRelease saved = obs_data_create();
	manager.save(saved);
	OBSDataAutoRelease written = obs_data_get_obj(saved, tapeloop::obs::kSettingsKey);
	CHECK(readSettingsData(written).sources.empty());
}

namespace {

OBSSourceAutoRelease createSilence(const char *name)
{
	return obs_source_create(tapeloop::test::kSilenceId, name, nullptr, nullptr);
}

// The replay audio source as the manager saves it now.
ReplayAudioSource savedAudio(const CaptureManager &manager)
{
	OBSDataAutoRelease collection = obs_data_create();
	manager.save(collection);
	OBSDataAutoRelease written = obs_data_get_obj(collection, tapeloop::obs::kSettingsKey);
	const SavedSettings saved = readSettingsData(written);
	return {saved.replayAudioSource, saved.replayAudioSourceName};
}

constexpr const char *kGoneUuid = "4f8beeda-0000-4000-8000-000000000001";

// Whether this many packets of the replay audio were counted, and no more.
bool countsAudio(const CaptureManager &manager, uint64_t packets)
{
	const bool reached = waitFor(
		[&] {
			const std::optional<tapeloop::AudioIntakeStats> stats = manager.replayAudioStats();
			return stats && stats->packets >= packets;
		},
		20s);
	return reached && manager.replayAudioStats()->packets == packets;
}

} // namespace

TEST_CASE_METHOD(ObsFixture, "the replay audio source keeps its UUID and follows its name", "[obs][manager]")
{
	OBSSourceAutoRelease mic = createSilence("Mic");
	const std::string uuid = uuidOf(mic);
	FakeHost host;
	CaptureManager manager(host);
	CHECK(savedAudio(manager) == ReplayAudioSource{});
	BufferSettings settings;
	settings.replayAudio.uuid = uuid;
	manager.setSettings(settings);
	CHECK(manager.settings().replayAudio == ReplayAudioSource{uuid, "Mic"});
	CHECK(savedAudio(manager) == ReplayAudioSource{uuid, "Mic"});

	obs_source_set_name(mic, "Commentary");
	CHECK(savedAudio(manager) == ReplayAudioSource{uuid, "Commentary"});
	manager.poll();
	CHECK(manager.settings().replayAudio == ReplayAudioSource{uuid, "Commentary"});

	// Renamed while the collection was not loaded, with another source under the old name.
	OBSSourceAutoRelease other = createSilence("Mic");
	manager.load(collectionWithAudio(uuid, "Mic"));
	CHECK(manager.settings().replayAudio == ReplayAudioSource{uuid, "Commentary"});
}

TEST_CASE_METHOD(ObsFixture, "a duplicated scene collection keeps its replay audio source by name", "[obs][manager]")
{
	OBSSourceAutoRelease desktop = createSilence("Desktop");
	OBSSourceAutoRelease mic = createSilence("Mic");
	OBSSourceAutoRelease camera = createTestPattern(640, 360, "Camera");
	FakeHost host;
	CaptureManager manager(host);
	manager.load(collectionWithAudio(kGoneUuid, "Mic"));
	CHECK(manager.settings().replayAudio == ReplayAudioSource{uuidOf(mic), "Mic"});
	CHECK(savedAudio(manager) == ReplayAudioSource{uuidOf(mic), "Mic"});

	// A source without audio does not take the place of one.
	manager.load(collectionWithAudio(kGoneUuid, "Camera"));
	CHECK(manager.settings().replayAudio == ReplayAudioSource{kGoneUuid, "Camera"});
}

TEST_CASE_METHOD(ObsFixture, "a replay audio source OBS does not have is kept with its name", "[obs][manager]")
{
	FakeHost host;
	CaptureManager manager(host);
	const ReplayAudioSource gone{kGoneUuid, "Mic"};
	manager.load(collectionWithAudio(gone.uuid, gone.name));
	CHECK(manager.settings().replayAudio == gone);

	// Through an edit of something else and further saves and loads.
	BufferSettings edited = manager.settings();
	edited.length = 90s;
	manager.setSettings(edited);
	manager.poll();
	OBSDataAutoRelease collection = obs_data_create();
	manager.save(collection);
	CaptureManager next(host);
	next.load(collection);
	CHECK(next.settings().replayAudio == gone);
	CHECK(savedAudio(next) == gone);

	// Once a source has the name again, a load finds it.
	OBSSourceAutoRelease mic = createSilence("Mic");
	next.load(collection);
	CHECK(next.settings().replayAudio == ReplayAudioSource{uuidOf(mic), "Mic"});

	// One removed after it was renamed is kept under the name it had last.
	const std::string uuid = uuidOf(mic);
	obs_source_set_name(mic, "Commentary");
	next.poll();
	obs_source_remove(mic);
	mic = nullptr;
	CHECK(savedAudio(next) == ReplayAudioSource{uuid, "Commentary"});
}

TEST_CASE_METHOD(ObsFixture, "a replay audio source is not carried into another scene collection", "[obs][manager]")
{
	OBSSourceAutoRelease mic = createSilence("Mic");
	FakeHost host;
	CaptureManager manager(host);
	manager.load(collectionWithAudio(uuidOf(mic), "Mic"));
	REQUIRE(manager.settings().replayAudio == ReplayAudioSource{uuidOf(mic), "Mic"});

	SECTION("the cleanup before the next one lets go of it")
	{
		manager.onSceneCollectionCleanup();
		CHECK(savedAudio(manager) == ReplayAudioSource{});
	}
	SECTION("a load without a collection has none")
	{
		manager.load(nullptr);
		CHECK(savedAudio(manager) == ReplayAudioSource{});
	}
	SECTION("a collection without settings has none")
	{
		OBSDataAutoRelease empty = obs_data_create();
		manager.load(empty);
		CHECK(savedAudio(manager) == ReplayAudioSource{});
	}
	SECTION("a collection with settings of an unknown version has none and keeps its own")
	{
		OBSDataAutoRelease future = obs_data_create();
		obs_data_set_int(future, "version", 2);
		obs_data_set_string(future, "replay_audio_source", "theirs");
		OBSDataAutoRelease collection = obs_data_create();
		obs_data_set_obj(collection, tapeloop::obs::kSettingsKey, future);
		manager.load(collection);
		CHECK(savedAudio(manager) == ReplayAudioSource{"theirs", ""});
	}
	CHECK(manager.settings().replayAudio == ReplayAudioSource{});
}

TEST_CASE_METHOD(ObsFixture, "a replay plays at the fader of its audio source as it stands", "[obs][manager][audio]")
{
	OBSSourceAutoRelease mic = createSilence("Mic");
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings;
	settings.replayVolumeDb = 6.0;
	manager.setSettings(settings);
	const float volume = settings.replayLevel(1.0f).gain;
	CHECK(manager.replayLevel().gain == volume);
	CHECK_FALSE(manager.replayLevel().slowMotion);

	settings.replayAudio.uuid = uuidOf(mic);
	settings.slowMotionAudio = true;
	manager.setSettings(settings);
	CHECK(manager.replayLevel().gain == volume);
	CHECK(manager.replayLevel().slowMotion);
	const float half = obs_db_to_mul(-6.0f);
	obs_source_set_volume(mic, half);
	CHECK(manager.replayLevel().gain == half * volume);
	obs_source_set_muted(mic, true);
	CHECK(manager.replayLevel().gain == half * volume);
	for (const float silent : {0.0f, -1.0f, std::numeric_limits<float>::quiet_NaN()}) {
		CAPTURE(silent);
		obs_source_set_volume(mic, silent);
		CHECK(manager.replayLevel().gain == 0.0f);
	}

	// Removed from OBS while something else still holds it, and then gone.
	obs_source_remove(mic);
	CHECK(manager.replayLevel().gain == volume);
	settings.replayAudio.uuid = kGoneUuid;
	manager.setSettings(settings);
	CHECK(manager.replayLevel().gain == volume);
}

TEST_CASE_METHOD(ObsFixture, "changing how a replay sounds leaves running captures as they are",
		 "[obs][manager][audio]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	OBSSourceAutoRelease mic = createSilence("Mic");
	AudioFeed fromMic(mic);
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host, {}, {}, makeAacEncoder);
	tapeloop::obs::ManagerDockBackend backend(manager);
	BufferSettings settings = selecting(uuid);
	settings.replayAudio = {uuidOf(mic), "Mic"};
	backend.setSettings(settings);
	REQUIRE(manager.manualStart());
	fromMic.push(2);
	REQUIRE(countsAudio(manager, 2));
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 2); }, 60s));
	const std::shared_ptr<const tapeloop::Gop> oldest = manager.buffer(uuid)->clip(60s).gops().front();
	const tapeloop::SourceBufferStats before = manager.buffer(uuid)->stats();

	settings.replayVolumeDb = -12.0;
	settings.slowMotionAudio = true;
	settings.replayTracks = 0b100010;
	backend.setSettings(settings);
	CHECK(manager.settings() == settings);
	manager.poll();
	CHECK(manager.status(uuid).stats.state == CaptureState::Running);
	fromMic.push();
	REQUIRE(countsAudio(manager, 3));
	CHECK(manager.replayAudioStats()->runs == 1);
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, before.gopCount + 1); }, 60s));
	CHECK(manager.buffer(uuid)->clip(60s).gops().front() == oldest);
	// A capture that restarts and keeps its buffer shows as one of these.
	CHECK(manager.buffer(uuid)->stats().discontinuities == before.discontinuities);
	REQUIRE(manager.manualStop());
}

TEST_CASE_METHOD(ObsFixture, "changing the replay audio source leaves running captures as they are", "[obs][manager]")
{
	OBSSourceAutoRelease first = createTestPattern(320, 180, "First");
	OBSSourceAutoRelease second = createTestPattern(320, 180, "Second");
	OBSSourceAutoRelease mic = createSilence("Mic");
	OBSSourceAutoRelease capture = obs_source_create(tapeloop::test::kToneId, "Capture card", nullptr, nullptr);
	const std::vector<std::string> captured{uuidOf(first), uuidOf(second)};
	FakeHost host;
	CaptureManager manager(host, {}, {}, makeAacEncoder);
	tapeloop::obs::ManagerDockBackend backend(manager);
	BufferSettings settings = selecting(captured[0]);
	settings.sources[captured[1]].selected = true;
	backend.setSettings(settings);
	REQUIRE(manager.manualStart());

	std::vector<std::shared_ptr<const tapeloop::Gop>> oldest;
	std::vector<tapeloop::SourceBufferStats> before;
	for (const std::string &uuid : captured) {
		REQUIRE(waitFor([&] { return hasGops(manager, uuid, 3); }, 60s));
		const tapeloop::Clip held = manager.buffer(uuid)->clip(60s);
		REQUIRE_FALSE(held.empty());
		oldest.push_back(held.gops().front());
		before.push_back(manager.buffer(uuid)->stats());
	}

	for (const std::string &chosen : {uuidOf(mic), uuidOf(capture), std::string(kGoneUuid), std::string()}) {
		settings.replayAudio = {chosen, ""};
		backend.setSettings(settings);
		CHECK(manager.settings().replayAudio.uuid == chosen);
		manager.poll();
		for (const std::string &uuid : captured) {
			CHECK(manager.status(uuid).stats.state == CaptureState::Running);
		}
	}

	for (size_t i = 0; i < captured.size(); ++i) {
		REQUIRE(waitFor([&] { return hasGops(manager, captured[i], before[i].gopCount + 1); }, 60s));
		CHECK(manager.buffer(captured[i])->clip(60s).gops().front() == oldest[i]);
		// A capture that restarts and keeps its buffer shows as one of these.
		CHECK(manager.buffer(captured[i])->stats().discontinuities == before[i].discontinuities);
	}
	REQUIRE(manager.manualStop());
}

TEST_CASE_METHOD(ObsFixture, "one capture of the replay audio goes on while the buffers start and stop",
		 "[obs][manager][audio]")
{
	OBSSourceAutoRelease mic = createSilence("Mic");
	AudioFeed feed(mic);
	const LogCounter named("Capturing the audio of 'Mic'");
	const LogCounter started("Capturing the audio of");
	FakeHost host;
	CaptureManager manager(host, {}, {}, makeAacEncoder);
	manager.load(collectionWithAudio(uuidOf(mic), "Mic"));
	feed.push();
	manager.poll();
	feed.push();
	REQUIRE(countsAudio(manager, 2));
	CHECK(started.lines == 0);

	uint64_t packets = 2;
	for (int run = 1; run <= 3; ++run) {
		REQUIRE(manager.manualStart());
		feed.push();
		manager.poll();
		feed.push();
		CHECK(started.lines == run);
		REQUIRE(manager.manualStop());
		feed.push();
		manager.poll();
		feed.push();
		packets += 4;
		REQUIRE(countsAudio(manager, packets));
		CHECK(started.lines == run);
	}
	// A callback put on again would start another run, with a clock from nothing.
	CHECK(manager.replayAudioStats()->runs == 1);
	CHECK(manager.replayAudioStats()->discontinuities == 1);
}

TEST_CASE_METHOD(ObsFixture, "the replay audio captured is that of the chosen source", "[obs][manager][audio]")
{
	OBSSourceAutoRelease mic = createSilence("Mic");
	OBSSourceAutoRelease desktop = createSilence("Desktop");
	AudioFeed fromMic(mic);
	AudioFeed fromDesktop(desktop);
	FakeHost host;
	CaptureManager manager(host, {}, {}, makeAacEncoder);
	manager.poll();
	CHECK_FALSE(manager.replayAudioStats());
	manager.load(collectionWithAudio(uuidOf(mic), "Mic"));
	const bool running = GENERATE(true, false);
	CAPTURE(running);
	if (running) {
		REQUIRE(manager.manualStart());
	}
	fromMic.push(2);
	manager.poll();
	fromMic.push();
	REQUIRE(countsAudio(manager, 3));
	CHECK(manager.replayAudioStats()->runs == 1);

	// Another source, a source OBS does not have, none, and the first again.
	const auto choose = [&](const std::string &uuid) {
		BufferSettings settings = manager.settings();
		settings.replayAudio = {uuid, ""};
		manager.setSettings(settings);
	};
	choose(uuidOf(desktop));
	fromMic.push(5);
	fromDesktop.push();
	REQUIRE(countsAudio(manager, 4));
	CHECK(manager.replayAudioStats()->runs == 2);
	choose(kGoneUuid);
	fromMic.push(5);
	fromDesktop.push(5);
	choose(uuidOf(mic));
	fromMic.push();
	REQUIRE(countsAudio(manager, 5));
	choose("");
	CHECK_FALSE(manager.replayAudioStats());
	fromMic.push();
	manager.poll();
	CHECK_FALSE(manager.replayAudioStats());
	choose(uuidOf(mic));
	fromMic.push();
	CHECK(countsAudio(manager, 1));
}

TEST_CASE_METHOD(ObsFixture, "a global audio device switched off and on again is captured again",
		 "[obs][manager][audio]")
{
	// As the frontend does it: off its channel and nothing more, then a new source.
	constexpr uint32_t kChannel = 3;
	OBSSourceAutoRelease mic = createSilence("Mic");
	const std::string before = uuidOf(mic);
	obs_set_output_source(kChannel, mic);
	FakeHost host;
	CaptureManager manager(host, {}, {}, makeAacEncoder);
	manager.load(collectionWithAudio(before, "Mic"));
	const LogCounter again("Found the replay audio source");
	const bool running = GENERATE(true, false);
	CAPTURE(running);
	if (running) {
		REQUIRE(manager.manualStart());
	}
	AudioFeed(mic).push();
	REQUIRE(countsAudio(manager, 1));

	OBSWeakSourceAutoRelease weak = obs_source_get_weak_source(mic);
	obs_set_output_source(kChannel, nullptr);
	mic = nullptr;
	// Nothing of the plugin's keeps the device open.
	CHECK(waitFor([&] { return obs_weak_source_expired(weak); }, 5s));
	obs_wait_for_destroy_queue();
	manager.poll();
	manager.poll();
	CHECK(manager.settings().replayAudio == ReplayAudioSource{before, "Mic"});
	CHECK(again.lines == 0);

	mic = createSilence("Mic");
	obs_set_output_source(kChannel, mic);
	REQUIRE(uuidOf(mic) != before);
	manager.poll();
	CHECK(manager.settings().replayAudio == ReplayAudioSource{uuidOf(mic), "Mic"});
	CHECK(savedAudio(manager) == ReplayAudioSource{uuidOf(mic), "Mic"});
	manager.poll();
	CHECK(again.lines == 1);
	AudioFeed(mic).push();
	REQUIRE(countsAudio(manager, 2));
	CHECK(manager.replayAudioStats()->runs == 2);
}

TEST_CASE_METHOD(ObsFixture, "a missing replay audio source is captured once OBS has it", "[obs][manager][audio]")
{
	OBSSourceAutoRelease mic = createSilence("Mic");
	const std::string uuid = uuidOf(mic);
	OBSDataAutoRelease saved = obs_save_source(mic);
	mic = nullptr;
	obs_wait_for_destroy_queue();
	FakeHost host;
	CaptureManager manager(host, {}, {}, makeAacEncoder);
	manager.load(collectionWithAudio(uuid, "Mic"));
	const bool running = GENERATE(true, false);
	CAPTURE(running);
	if (running) {
		REQUIRE(manager.manualStart());
	}
	manager.poll();
	CHECK_FALSE(manager.replayAudioStats());

	// Under the UUID it had, as OBS brings back a deleted source, and twice: once before
	// the manager had seen it and once after.
	const LogCounter again("Found the replay audio source");
	for (uint64_t round = 1; round <= 2; ++round) {
		mic = obs_load_source(saved);
		REQUIRE(uuidOf(mic) == uuid);
		manager.poll();
		AudioFeed(mic).push();
		REQUIRE(countsAudio(manager, round));
		CHECK(manager.replayAudioStats()->runs == round);
		mic = nullptr;
		obs_wait_for_destroy_queue();
		manager.poll();
	}
	CHECK(again.lines == 0);
}

TEST_CASE_METHOD(ObsFixture, "no audio is captured once its source or the collection is gone", "[obs][manager][audio]")
{
	OBSSourceAutoRelease mic = createSilence("Mic");
	AudioFeed feed(mic);
	FakeHost host;
	auto manager = makeManagerWithAudio(host);
	manager->load(collectionWithAudio(uuidOf(mic), "Mic"));
	const bool running = GENERATE(true, false);
	CAPTURE(running);
	if (running) {
		REQUIRE(manager->manualStart());
	}
	feed.push();
	REQUIRE(countsAudio(*manager, 1));

	SECTION("the source is removed while something holds it")
	{
		obs_source_remove(mic);
		manager->poll();
		feed.push(5);
		OBSSourceAutoRelease other = createSilence("Other");
		BufferSettings settings = manager->settings();
		settings.replayAudio = {uuidOf(other), ""};
		manager->setSettings(settings);
		AudioFeed(other).push();
		CHECK(countsAudio(*manager, 2));
	}
	SECTION("the collection is closed")
	{
		manager->onSceneCollectionCleanup();
		CHECK_FALSE(manager->replayAudioStats());
		feed.push();
		manager->poll();
		CHECK_FALSE(manager->replayAudioStats());

		manager->load(collectionWithAudio(uuidOf(mic), "Mic"));
		feed.push();
		CHECK(countsAudio(*manager, 1));
	}
	SECTION("OBS exits")
	{
		manager->onExit();
		CHECK_FALSE(manager->replayAudioStats());
		feed.push();
		manager->poll();
		manager->setSettings(manager->settings());
		CHECK_FALSE(manager->replayAudioStats());
	}
	SECTION("the manager goes first")
	{
		manager.reset();
		feed.push();
	}
}

namespace {

constexpr const char *kSavedUuid = "4f8beeda-0000-4000-8000-000000000002";

// As a scene collection brings a source back.
OBSSourceAutoRelease loadSilence(const char *uuid, const char *name)
{
	OBSDataAutoRelease saved = obs_data_create();
	obs_data_set_string(saved, "id", tapeloop::test::kSilenceId);
	obs_data_set_string(saved, "name", name);
	obs_data_set_string(saved, "uuid", uuid);
	return obs_load_source(saved);
}

} // namespace

TEST_CASE_METHOD(ObsFixture, "the replay audio is captured from the creation of its source", "[obs][manager][audio]")
{
	// A collection has a source renamed since the plugin last saved, or duplicated, which
	// gives it another UUID.
	const ReplayAudioSource saved =
		GENERATE(ReplayAudioSource{kSavedUuid, "Before"}, ReplayAudioSource{kGoneUuid, "Mic"});
	CAPTURE(saved.uuid);
	OBSDataAutoRelease collection = collectionWithAudio(saved.uuid, saved.name);
	const LogCounter started("Capturing the audio of");
	FakeHost host;
	CaptureManager manager(host, {}, {}, makeAacEncoder);
	manager.preload(collection);
	OBSSourceAutoRelease other = createSilence("Other");
	CHECK_FALSE(manager.replayAudioStats());
	OBSSourceAutoRelease mic = loadSilence(kSavedUuid, "Mic");
	AudioFeed feed(mic);
	feed.push(2);
	OBSSourceAutoRelease last = createSilence("Last");
	REQUIRE(countsAudio(manager, 2));

	manager.load(collection);
	CHECK(manager.settings().replayAudio == ReplayAudioSource{kSavedUuid, "Mic"});
	feed.push();
	REQUIRE(countsAudio(manager, 3));
	CHECK(started.lines == 0);
	REQUIRE(manager.manualStart());
	feed.push();
	REQUIRE(countsAudio(manager, 4));
	CHECK(started.lines == 1);
	// The same callback all along.
	CHECK(manager.replayAudioStats()->runs == 1);
}

TEST_CASE_METHOD(ObsFixture, "the UUID goes before the name while a collection loads", "[obs][manager][audio]")
{
	const bool namedFirst = GENERATE(true, false);
	CAPTURE(namedFirst);
	OBSDataAutoRelease collection = collectionWithAudio(kSavedUuid, "Mic");
	FakeHost host;
	CaptureManager manager(host, {}, {}, makeAacEncoder);
	manager.preload(collection);
	OBSSourceAutoRelease named;
	OBSSourceAutoRelease chosen;
	if (namedFirst) {
		named = createSilence("Mic");
		AudioFeed(named).push();
		REQUIRE(countsAudio(manager, 1));
		chosen = loadSilence(kSavedUuid, "Commentary");
	} else {
		chosen = loadSilence(kSavedUuid, "Commentary");
		named = createSilence("Mic");
	}
	const uint64_t before = namedFirst ? 1 : 0;
	AudioFeed(named).push(5);
	AudioFeed fromChosen(chosen);
	fromChosen.push();
	REQUIRE(countsAudio(manager, before + 1));

	manager.load(collection);
	CHECK(manager.settings().replayAudio == ReplayAudioSource{kSavedUuid, "Commentary"});
	fromChosen.push();
	REQUIRE(countsAudio(manager, before + 2));
	CHECK(manager.replayAudioStats()->runs == before + 1);
}

TEST_CASE_METHOD(ObsFixture, "a source without audio is not taken for the replay audio's by its name",
		 "[obs][manager][audio]")
{
	FakeHost host;
	CaptureManager manager(host, {}, {}, makeAacEncoder);
	manager.preload(collectionWithAudio(kGoneUuid, "Mic"));
	OBSSourceAutoRelease camera = createTestPattern(320, 180, "Mic");
	CHECK_FALSE(manager.replayAudioStats());
}

TEST_CASE_METHOD(ObsFixture, "a collection without a replay audio source captures none as it loads",
		 "[obs][manager][audio]")
{
	FakeHost host;
	CaptureManager manager(host, {}, {}, makeAacEncoder);
	SECTION("no data")
	{
		manager.preload(nullptr);
	}
	SECTION("no settings")
	{
		OBSDataAutoRelease empty = obs_data_create();
		manager.preload(empty);
	}
	SECTION("none chosen")
	{
		manager.preload(collectionWithAudio("", "Mic"));
	}
	SECTION("settings of an unknown version")
	{
		OBSDataAutoRelease collection = collectionWithAudio(kSavedUuid, "Mic");
		OBSDataAutoRelease data = obs_data_get_obj(collection, tapeloop::obs::kSettingsKey);
		obs_data_set_int(data, "version", 2);
		manager.preload(collection);
	}
	OBSSourceAutoRelease mic = loadSilence(kSavedUuid, "Mic");
	CHECK_FALSE(manager.replayAudioStats());
}

TEST_CASE_METHOD(ObsFixture, "a source created on another thread is captured once its collection is loaded",
		 "[obs][manager][audio]")
{
	OBSDataAutoRelease collection = collectionWithAudio(kSavedUuid, "Mic");
	FakeHost host;
	CaptureManager manager(host, {}, {}, makeAacEncoder);
	manager.preload(collection);
	OBSSourceAutoRelease mic;
	std::thread([&] { mic = loadSilence(kSavedUuid, "Mic"); }).join();
	CHECK_FALSE(manager.replayAudioStats());
	manager.load(collection);
	AudioFeed(mic).push();
	CHECK(countsAudio(manager, 1));
}

TEST_CASE_METHOD(ObsFixture, "a replay audio source created after the load is captured from its creation",
		 "[obs][manager][audio]")
{
	// Undoing a deletion brings a source back under its UUID. A global audio device switched
	// on again has only the name.
	const std::string saved = GENERATE(kSavedUuid, kGoneUuid);
	const bool running = GENERATE(true, false);
	CAPTURE(saved, running);
	OBSDataAutoRelease collection = collectionWithAudio(saved, "Mic");
	FakeHost host;
	CaptureManager manager(host, {}, {}, makeAacEncoder);
	manager.preload(collection);
	manager.load(collection);
	if (running) {
		REQUIRE(manager.manualStart());
	}
	OBSSourceAutoRelease mic = loadSilence(kSavedUuid, "Mic");
	AudioFeed feed(mic);
	feed.push(2);
	REQUIRE(countsAudio(manager, 2));

	SECTION("then comes the poll")
	{
		manager.poll();
	}
	SECTION("then the buffers start or stop")
	{
		REQUIRE((running ? manager.manualStop() : manager.manualStart()));
	}
	SECTION("then something else is edited")
	{
		BufferSettings edited = manager.settings();
		edited.length = 90s;
		manager.setSettings(edited);
	}
	CHECK(manager.settings().replayAudio == ReplayAudioSource{kSavedUuid, "Mic"});
	feed.push();
	REQUIRE(countsAudio(manager, 3));
	// The same callback all along.
	CHECK(manager.replayAudioStats()->runs == 1);
}

TEST_CASE_METHOD(ObsFixture, "a source created on another thread after the load is captured from the next poll",
		 "[obs][manager][audio]")
{
	const std::string saved = GENERATE(kSavedUuid, kGoneUuid);
	CAPTURE(saved);
	FakeHost host;
	CaptureManager manager(host, {}, {}, makeAacEncoder);
	manager.load(collectionWithAudio(saved, "Mic"));
	OBSSourceAutoRelease mic;
	std::thread([&] { mic = loadSilence(kSavedUuid, "Mic"); }).join();
	CHECK_FALSE(manager.replayAudioStats());
	manager.poll();
	AudioFeed(mic).push();
	CHECK(countsAudio(manager, 1));
}

TEST_CASE_METHOD(ObsFixture, "a new source does not take the place of the replay audio's while OBS has it",
		 "[obs][manager][audio]")
{
	OBSSourceAutoRelease mic = createSilence("Mic");
	const std::string uuid = uuidOf(mic);
	OBSDataAutoRelease saved = obs_save_source(mic);
	FakeHost host;
	CaptureManager manager(host, {}, {}, makeAacEncoder);
	manager.load(collectionWithAudio(uuid, "Mic"));
	const bool running = GENERATE(true, false);
	CAPTURE(running);
	if (running) {
		REQUIRE(manager.manualStart());
	}
	AudioFeed feed(mic);
	feed.push();
	REQUIRE(countsAudio(manager, 1));

	// Renamed since the last poll. libobs gives the new one another UUID, but not another name.
	obs_source_set_name(mic, "Commentary");
	OBSSourceAutoRelease other = obs_load_source(saved);
	REQUIRE(uuidOf(other) != uuid);
	REQUIRE(std::string(obs_source_get_name(other)) == "Mic");
	AudioFeed(other).push(5);
	feed.push();
	REQUIRE(countsAudio(manager, 2));
	manager.poll();
	CHECK(manager.settings().replayAudio == ReplayAudioSource{uuid, "Commentary"});
	feed.push();
	REQUIRE(countsAudio(manager, 3));
	CHECK(manager.replayAudioStats()->runs == 1);
}

TEST_CASE_METHOD(ObsFixture, "a source created is not captured once it is no longer the one chosen",
		 "[obs][manager][audio]")
{
	const std::string saved = GENERATE(kSavedUuid, kGoneUuid);
	CAPTURE(saved);
	OBSDataAutoRelease collection = collectionWithAudio(saved, "Mic");
	FakeHost host;
	CaptureManager manager(host, {}, {}, makeAacEncoder);
	manager.preload(collection);
	manager.load(collection);
	SECTION("another is chosen")
	{
		BufferSettings settings = manager.settings();
		settings.replayAudio = {"4f8beeda-0000-4000-8000-000000000003", "Desktop"};
		manager.setSettings(settings);
	}
	SECTION("none is chosen")
	{
		BufferSettings settings = manager.settings();
		settings.replayAudio.uuid.clear();
		manager.setSettings(settings);
	}
	SECTION("the collection is closed")
	{
		manager.onSceneCollectionCleanup();
	}
	SECTION("OBS exits")
	{
		manager.onExit();
	}
	OBSSourceAutoRelease mic = loadSilence(kSavedUuid, "Mic");
	CHECK_FALSE(manager.replayAudioStats());
}

TEST_CASE_METHOD(ObsFixture, "a collection that does not finish loading captures no audio later",
		 "[obs][manager][audio]")
{
	OBSDataAutoRelease collection = collectionWithAudio(kSavedUuid, "Mic");
	FakeHost host;
	auto manager = makeManagerWithAudio(host);
	manager->preload(collection);
	const bool came = GENERATE(false, true);
	CAPTURE(came);
	OBSSourceAutoRelease mic;
	if (came) {
		// By its name, so that the one with the UUID could still come.
		mic = createSilence("Mic");
		REQUIRE(manager->replayAudioStats());
	}

	SECTION("another one is opened")
	{
		manager->onSceneCollectionCleanup();
	}
	SECTION("another one is loaded")
	{
		manager->load(nullptr);
	}
	SECTION("another one is about to load")
	{
		manager->onSceneCollectionCleanup();
		manager->preload(collection);
		manager->preload(nullptr);
	}
	SECTION("the next poll finds none loaded")
	{
		manager->poll();
	}
	SECTION("OBS exits")
	{
		manager->onExit();
		manager->preload(collection);
	}
	SECTION("the manager goes")
	{
		manager.reset();
	}
	OBSSourceAutoRelease late = loadSilence(kSavedUuid, "Late");
	CHECK((!manager || !manager->replayAudioStats()));
	OBSWeakSourceAutoRelease weak = obs_source_get_weak_source(mic);
	mic = nullptr;
	CHECK(waitFor([&] { return !weak || obs_weak_source_expired(weak); }, 20s));
}

TEST_CASE_METHOD(ObsFixture, "a source that never stops sending goes with its collection", "[obs][manager][audio]")
{
	tapeloop::test::registerBusyAudio();
	OBSSourceAutoRelease mic = createBusyAudio("Mic");
	const std::string uuid = uuidOf(mic);
	OBSDataAutoRelease saved = obs_save_source(mic);
	FakeHost host;
	auto manager = makeManagerWithAudio(host);

	for (int round = 0; round < 48; ++round) {
		CAPTURE(round);
		// Under the UUID it had, as a collection brings its sources back.
		if (!mic) {
			mic = obs_load_source(saved);
		}
		REQUIRE(uuidOf(mic) == uuid);
		OBSWeakSourceAutoRelease weak = obs_source_get_weak_source(mic);
		manager->load(collectionWithAudio(uuid, "Mic"));
		OBSSourceAutoRelease camera;
		OBSWeakSourceAutoRelease cameraWeak;
		if (round % 8 >= 6) {
			camera = createTestPattern(320, 180, "Camera");
			cameraWeak = obs_source_get_weak_source(camera);
			BufferSettings settings = manager->settings();
			settings.sources[uuidOf(camera)].selected = true;
			manager->setSettings(settings);
		}
		// In every other nine rounds nothing but the audio is captured.
		if (round / 9 % 2 == 0) {
			REQUIRE(manager->manualStart());
		}
		REQUIRE(waitFor(
			[&] {
				const std::optional<tapeloop::AudioIntakeStats> stats = manager->replayAudioStats();
				return stats && stats->packets > 0;
			},
			60s));
		std::this_thread::sleep_for(std::chrono::microseconds(round * 379 % 23000));

		// The last reference goes before the buffers do, after them or meanwhile.
		std::thread releasing;
		if (round / 3 % 3 == 0) {
			mic = nullptr;
		} else if (round / 3 % 3 == 1) {
			releasing = std::thread([&] { mic = nullptr; });
		}
		if (round % 3 == 0) {
			manager->onSceneCollectionCleanup();
			CHECK_FALSE(manager->replayAudioStats());
		} else {
			if (round % 3 == 1) {
				manager->onExit();
				CHECK_FALSE(manager->replayAudioStats());
			}
			manager.reset();
		}
		if (releasing.joinable()) {
			releasing.join();
		}
		mic = nullptr;
		camera = nullptr;
		CHECK(waitFor([&] { return obs_weak_source_expired(weak); }, 60s));
		CHECK(waitFor([&] { return !cameraWeak || obs_weak_source_expired(cameraWeak); }, 60s));
		obs_wait_for_destroy_queue();
		if (!manager) {
			manager = makeManagerWithAudio(host);
		}
	}
}

TEST_CASE_METHOD(ObsFixture, "video goes on when the replay audio cannot be captured", "[obs][manager][audio]")
{
	OBSSourceAutoRelease camera = createTestPattern(320, 180, "Camera");
	OBSSourceAutoRelease mic = createSilence("Mic");
	const std::string captured = uuidOf(camera);
	FakeHost host;
	CaptureManager manager(host, {}, {}, makeAacEncoder);
	BufferSettings settings = selecting(captured);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(waitFor([&] { return hasGops(manager, captured, 2); }, 60s));
	const tapeloop::SourceBufferStats before = manager.buffer(captured)->stats();

	const LogCounter failed("Could not start capturing the audio");
	REQUIRE(removeAudio());
	settings.replayAudio = {uuidOf(mic), ""};
	manager.setSettings(settings);
	for (int i = 0; i < 3; ++i) {
		manager.poll();
	}
	CHECK_FALSE(manager.replayAudioStats());
	CHECK(failed.lines == 1);
	CHECK(manager.status(captured).stats.state == CaptureState::Running);
	REQUIRE(waitFor([&] { return hasGops(manager, captured, before.gopCount + 1); }, 60s));
	CHECK(manager.buffer(captured)->stats().discontinuities == before.discontinuities);

	const obs_audio_info audio = {48000, SPEAKERS_STEREO};
	REQUIRE(obs_reset_audio(&audio));
	manager.poll();
	AudioFeed(mic).push();
	CHECK(countsAudio(manager, 1));
	CHECK(manager.status(captured).stats.state == CaptureState::Running);
	REQUIRE(manager.manualStop());
}

TEST_CASE_METHOD(ObsFixture, "a saved UUID too short or too long finds no source", "[obs][manager]")
{
	// libobs compares the first 36 bytes of any key, so it reads past the end of a short
	// one and finds the source a long one starts with. Twenty-three characters are more
	// than a string keeps inside itself, so the bytes after them are outside its
	// allocation.
	OBSSourceAutoRelease camera = createTestPattern(640, 360, "Camera");
	const std::string shorter = uuidOf(camera).substr(0, 23);
	const std::string longer = uuidOf(camera) + "0";
	OBSDataAutoRelease collection = collectionNaming(
		{namedSource(shorter.c_str(), "Gone", true), namedSource(longer.c_str(), "Lost", true)});

	FakeHost host;
	CaptureManager manager(host);
	manager.load(collection);
	REQUIRE(manager.settings().selectedSources().size() == 2);
	CHECK(manager.memoryNeeded() == 0);
	CHECK(manager.manualStart());
	manager.poll();
	for (const std::string &uuid : {shorter, longer}) {
		CHECK(manager.status(uuid).selected);
		CHECK(manager.status(uuid).stats.state == CaptureState::Stopped);
	}
	CHECK(manager.memoryNeeded() == 0);
	CHECK_FALSE(manager.status(uuidOf(camera)).selected);

	OBSDataAutoRelease saved = obs_data_create();
	manager.save(saved);
	OBSDataAutoRelease written = obs_data_get_obj(saved, tapeloop::obs::kSettingsKey);
	CHECK(readSettingsData(written).sources.empty());
	manager.manualStop();
}

namespace {

// Like a display or window capture: no size while nothing shows it.
OBSSourceAutoRelease createHiddenPattern(const char *name)
{
	OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_int(settings, "width", 640);
	obs_data_set_int(settings, "height", 360);
	obs_data_set_bool(settings, "size_only_when_shown", true);
	return obs_source_create(tapeloop::test::kTestPatternId, name, settings, nullptr);
}

} // namespace

TEST_CASE_METHOD(ObsFixture, "a source with no size until it is shown starts once the capture shows it",
		 "[obs][manager]")
{
	OBSSourceAutoRelease display = createHiddenPattern("Display");
	const std::string uuid = uuidOf(display);
	REQUIRE(obs_source_get_width(display) == 0);

	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	CHECK(manager.status(uuid).stats.state == CaptureState::Waiting);
	CHECK(obs_source_showing(display));
	CHECK_FALSE(obs_source_active(display));
	CHECK(obs_source_get_width(display) == 640);

	manager.poll();
	CHECK(manager.status(uuid).stats.state == CaptureState::Running);
	CHECK(waitFor([&] { return hasGops(manager, uuid, 1); }, 60s));

	manager.manualStop();
	CHECK_FALSE(obs_source_showing(display));
}

TEST_CASE_METHOD(ObsFixture, "a start from inside the graphics is tried again once outside them", "[obs][manager]")
{
	OBSSourceAutoRelease display = createHiddenPattern("Display");
	OBSSourceAutoRelease camera = createTestPattern(640, 360, "Camera");
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuidOf(display));
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(manager.status(uuidOf(display)).stats.state == CaptureState::Waiting);

	const LogCounter refused("inside OBS's graphics");
	settings.sources[uuidOf(camera)].selected = true;
	obs_enter_graphics();
	manager.poll();
	const int refusedByPoll = refused.lines;
	manager.setSettings(settings);
	manager.poll();
	manager.poll();
	obs_leave_graphics();
	CHECK(refusedByPoll == 0);
	CHECK(refused.lines == 2);
	CHECK(manager.status(uuidOf(display)).stats.state == CaptureState::Waiting);

	manager.poll();
	CHECK(manager.status(uuidOf(display)).stats.state == CaptureState::Running);
	CHECK(manager.status(uuidOf(camera)).stats.state == CaptureState::Running);
	CHECK(refused.lines == 2);
}

TEST_CASE_METHOD(ObsFixture, "a source waiting for its size is let go of whenever its capture would stop",
		 "[obs][manager]")
{
	OBSSourceAutoRelease display = createHiddenPattern("Display");
	const std::string uuid = uuidOf(display);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;

	SECTION("buffers stopped")
	{
		manager.setSettings(settings);
		REQUIRE(manager.manualStart());
		REQUIRE(manager.status(uuid).stats.state == CaptureState::Waiting);
		manager.manualStop();
	}
	SECTION("source unselected")
	{
		manager.setSettings(settings);
		REQUIRE(manager.manualStart());
		BufferSettings none = settings;
		none.sources.clear();
		manager.setSettings(none);
	}
	SECTION("scene collection cleanup")
	{
		manager.setSettings(settings);
		REQUIRE(manager.manualStart());
		manager.onSceneCollectionCleanup();
	}
	SECTION("exit")
	{
		manager.setSettings(settings);
		REQUIRE(manager.manualStart());
		manager.onExit();
	}
	CHECK_FALSE(obs_source_showing(display));
	CHECK(manager.status(uuid).stats.state == CaptureState::Stopped);
}

namespace {

// Watches what the program renders and mixes: frames brighter than black and audio
// above silence.
struct ProgramProbe {
	std::atomic<int> frames{0};
	std::atomic<int> brightFrames{0};
	std::atomic<int> blocks{0};
	std::atomic<int> loudBlocks{0};
	uint32_t width = 0;
	uint32_t height = 0;

	ProgramProbe()
	{
		obs_video_info video = {};
		obs_get_video_info(&video);
		width = video.output_width;
		height = video.output_height;
		obs_add_raw_video_callback(nullptr, onFrame, this);
		obs_add_raw_audio_callback(0, nullptr, onAudio, this);
	}

	~ProgramProbe()
	{
		obs_remove_raw_video_callback(onFrame, this);
		obs_remove_raw_audio_callback(0, onAudio, this);
	}

	ProgramProbe(const ProgramProbe &) = delete;
	ProgramProbe &operator=(const ProgramProbe &) = delete;

	static void onFrame(void *param, video_data *frame) noexcept
	{
		auto &probe = *static_cast<ProgramProbe *>(param);
		uint8_t brightest = 0;
		for (uint32_t y = 0; y < probe.height; y += 8) {
			for (uint32_t x = 0; x < probe.width; x += 8) {
				brightest = std::max(brightest, frame->data[0][y * frame->linesize[0] + x]);
			}
		}
		// Limited range black is 16.
		if (brightest > 40) {
			++probe.brightFrames;
		}
		++probe.frames;
	}

	static void onAudio(void *param, size_t, audio_data *data) noexcept
	{
		auto &probe = *static_cast<ProgramProbe *>(param);
		const auto *samples = reinterpret_cast<const float *>(data->data[0]);
		for (uint32_t i = 0; i < data->frames; ++i) {
			if (std::fabs(samples[i]) > 0.01f) {
				++probe.loudBlocks;
				break;
			}
		}
		++probe.blocks;
	}
};

} // namespace

TEST_CASE_METHOD(ObsFixture, "a source activated off air reaches neither the program picture nor its audio",
		 "[obs][manager]")
{
	OBSSourceAutoRelease tone = obs_source_create(tapeloop::test::kToneId, "Media", nullptr, nullptr);
	const std::string uuid = uuidOf(tone);
	ProgramProbe probe;
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	settings.activateOffAir = true;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	CHECK(obs_source_active(tone));
	CHECK(manager.status(uuid).stats.state == CaptureState::Running);

	const int framesBefore = probe.frames;
	const int blocksBefore = probe.blocks;
	REQUIRE(waitFor([&] { return probe.frames >= framesBefore + 30 && probe.blocks >= blocksBefore + 30; }, 30s));
	CHECK(probe.brightFrames == 0);
	CHECK(probe.loudBlocks == 0);

	// The probes see the tone once it is really on air.
	obs_set_output_source(0, tone);
	CHECK(waitFor([&] { return probe.brightFrames > 0 && probe.loudBlocks > 0; }, 30s));
	obs_set_output_source(0, nullptr);

	manager.manualStop();
	CHECK_FALSE(obs_source_active(tone));
}

TEST_CASE_METHOD(ObsFixture, "a selected source is activated only when the settings ask", "[obs][manager]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360, "Camera");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	CHECK(manager.status(uuid).stats.state == CaptureState::Running);
	CHECK_FALSE(obs_source_active(pattern));
	manager.manualStop();

	settings.sources[uuid].activateOffAir = true;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	CHECK(obs_source_active(pattern));
	manager.manualStop();

	settings.activateOffAir = true;
	settings.sources[uuid].activateOffAir = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	CHECK_FALSE(obs_source_active(pattern));
	manager.manualStop();
}

TEST_CASE_METHOD(ObsFixture, "every activation is let go of when its capture stops", "[obs][manager]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360, "Camera");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	settings.activateOffAir = true;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(obs_source_active(pattern));

	SECTION("buffers stopped")
	{
		manager.manualStop();
	}
	SECTION("source unselected")
	{
		settings.sources.clear();
		manager.setSettings(settings);
	}
	SECTION("source removed")
	{
		obs_source_remove(pattern);
		manager.poll();
	}
	SECTION("scene collection cleanup")
	{
		manager.onSceneCollectionCleanup();
	}
	SECTION("exit")
	{
		manager.onExit();
	}
	CHECK_FALSE(obs_source_active(pattern));
}

TEST_CASE_METHOD(ObsFixture, "a source that cannot be captured is not left active", "[obs][manager]")
{
	OBSSourceAutoRelease huge = createTestPattern(20000, 360, "Huge");
	const std::string uuid = uuidOf(huge);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	settings.activateOffAir = true;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	CHECK(manager.status(uuid).stats.state == CaptureState::Stopped);
	CHECK_FALSE(obs_source_active(huge));
}

TEST_CASE_METHOD(ObsFixture, "a scene or an input without video never takes a saved name", "[obs][manager]")
{
	// A scene can share an input's name; scenes are named per canvas. Groups are listed
	// with the inputs.
	OBSSceneAutoRelease scene = obs_scene_create("Main");
	obs_source_t *group = obs_sceneitem_get_source(obs_scene_add_group(scene, "Group"));
	OBSSourceAutoRelease mic = obs_source_create(tapeloop::test::kSilenceId, "Mic", nullptr, nullptr);
	OBSSourceAutoRelease speaker = obs_source_create(tapeloop::test::kSilenceId, "Speaker", nullptr, nullptr);
	SavedSource speakerSaved = namedSource(obs_source_get_uuid(speaker), "Speaker", false);
	speakerSaved.lengthSeconds = 30;
	OBSDataAutoRelease collection =
		collectionNaming({namedSource("4f8beeda-0000-4000-8000-000000000001", "Main", true),
				  namedSource("4f8beeda-0000-4000-8000-000000000002", "Mic", true),
				  namedSource("4f8beeda-0000-4000-8000-000000000003", "Group", true), speakerSaved});

	FakeHost host;
	CaptureManager manager(host);
	manager.load(collection);
	CHECK(manager.settings().sources.size() == 4);
	CHECK_FALSE(manager.settings().sources.contains(obs_source_get_uuid(obs_scene_get_source(scene))));
	CHECK_FALSE(manager.settings().sources.contains(obs_source_get_uuid(group)));
	CHECK_FALSE(manager.settings().sources.contains(obs_source_get_uuid(mic)));

	// An input without video is still present, so its settings are written back.
	OBSDataAutoRelease saved = obs_data_create();
	manager.save(saved);
	OBSDataAutoRelease written = obs_data_get_obj(saved, tapeloop::obs::kSettingsKey);
	const SavedSettings again = readSettingsData(written);
	REQUIRE(again.sources.size() == 1);
	CHECK(again.sources[0].uuid == obs_source_get_uuid(speaker));
	CHECK(again.sources[0].lengthSeconds == 30);

	// The main canvas keeps its scenes until they are removed, as the frontend does
	// before shutting down.
	obs_source_remove(group);
	obs_source_remove(obs_scene_get_source(scene));
}

TEST_CASE_METHOD(ObsFixture, "a sizeless source that appears later is shown on the next poll", "[obs][manager]")
{
	const std::string uuid = "4f8beeda-0000-4000-8000-000000000009";
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	CHECK(manager.status(uuid).stats.state == CaptureState::Stopped);

	// As a source of a collection loads, with the UUID the settings name.
	OBSDataAutoRelease patternSettings = obs_data_create();
	obs_data_set_int(patternSettings, "width", 640);
	obs_data_set_int(patternSettings, "height", 360);
	obs_data_set_bool(patternSettings, "size_only_when_shown", true);
	OBSDataAutoRelease saved = obs_data_create();
	obs_data_set_string(saved, "id", tapeloop::test::kTestPatternId);
	obs_data_set_string(saved, "name", "Display");
	obs_data_set_string(saved, "uuid", uuid.c_str());
	obs_data_set_obj(saved, "settings", patternSettings);
	OBSSourceAutoRelease display = obs_load_source(saved);
	REQUIRE(uuidOf(display) == uuid);
	REQUIRE(obs_source_get_width(display) == 0);

	manager.poll();
	CHECK(manager.status(uuid).stats.state == CaptureState::Waiting);
	CHECK(obs_source_showing(display));
	manager.poll();
	CHECK(manager.status(uuid).stats.state == CaptureState::Running);
	manager.manualStop();
}

TEST_CASE_METHOD(ObsFixture, "a removed source that was waiting for its size is let go of", "[obs][manager]")
{
	OBSSourceAutoRelease display = createHiddenPattern("Display");
	const std::string uuid = uuidOf(display);
	OBSWeakSourceAutoRelease weak = obs_source_get_weak_source(display);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(manager.status(uuid).stats.state == CaptureState::Waiting);

	obs_source_remove(display);
	display = nullptr;
	manager.poll();
	CHECK(manager.status(uuid).stats.state == CaptureState::Stopped);
	// The graphics thread may still hold it from a tick that started before the removal.
	CHECK(waitFor([&] { return obs_weak_source_expired(weak); }, 5s));
	manager.manualStop();
}

namespace {

// A test pattern by settings, for the sizes and the behaviour of the cases below.
OBSSourceAutoRelease patternWith(const char *id, const char *name, uint32_t width, uint32_t height,
				 bool sizeOnlyWhenActive)
{
	OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_int(settings, "width", width);
	obs_data_set_int(settings, "height", height);
	obs_data_set_bool(settings, "size_only_when_active", sizeOnlyWhenActive);
	return obs_source_create(id, name, settings, nullptr);
}

BufferSettings activating(const std::string &uuid)
{
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	settings.activateOffAir = true;
	return settings;
}

} // namespace

TEST_CASE_METHOD(ObsFixture, "a media source that restarts when activated is not kept active", "[obs][manager]")
{
	OBSSourceAutoRelease media = patternWith(tapeloop::test::kMediaStandInId, "Clip", 640, 360, false);
	const std::string uuid = uuidOf(media);
	FakeHost host;
	CaptureManager manager(host);
	manager.setSettings(activating(uuid));
	REQUIRE(manager.manualStart());
	CHECK(manager.status(uuid).stats.state == CaptureState::Running);
	CHECK(manager.status(uuid).activationLeftOut);
	CHECK_FALSE(obs_source_active(media));
	REQUIRE(manager.manualStop());

	// Without the restart it is kept active like any other source.
	OBSDataAutoRelease noRestart = obs_data_create();
	obs_data_set_bool(noRestart, "restart_on_activate", false);
	obs_source_update(media, noRestart);
	REQUIRE(manager.manualStart());
	CHECK_FALSE(manager.status(uuid).activationLeftOut);
	CHECK(obs_source_active(media));
	REQUIRE(manager.manualStop());
	CHECK_FALSE(obs_source_active(media));

	// A RIST input never restarts, whatever the setting says.
	OBSDataAutoRelease rist = obs_data_create();
	obs_data_set_bool(rist, "restart_on_activate", true);
	obs_data_set_bool(rist, "is_local_file", false);
	obs_data_set_string(rist, "input", "RIST://239.0.0.1:5000");
	obs_source_update(media, rist);
	REQUIRE(manager.manualStart());
	CHECK_FALSE(manager.status(uuid).activationLeftOut);
	REQUIRE(manager.manualStop());
}

TEST_CASE_METHOD(ObsFixture, "a VLC source or slideshow is kept active only when it always plays", "[obs][manager]")
{
	struct Case {
		// Null for a setting never saved, which reads as the plugin's default: stop and
		// restart for the VLC source, always play for the slideshow.
		const char *behavior;
		bool vlcHeld;
		bool slideshowHeld;
	};
	for (const char *id : {tapeloop::test::kVlcStandInId, tapeloop::test::kSlideshowStandInId}) {
		for (const Case &each : {Case{"stop_restart", false, false}, Case{"pause_unpause", false, false},
					 Case{"always_play", true, true}, Case{"ALWAYS_PLAY", true, true},
					 Case{"", false, false}, Case{nullptr, false, true}}) {
			const bool held = id == tapeloop::test::kVlcStandInId ? each.vlcHeld : each.slideshowHeld;
			CAPTURE(id, each.behavior ? each.behavior : "(not saved)");
			OBSSourceAutoRelease media = patternWith(id, "Clip", 640, 360, false);
			if (each.behavior) {
				OBSDataAutoRelease setting = obs_data_create();
				obs_data_set_string(setting, "playback_behavior", each.behavior);
				obs_source_update(media, setting);
			}
			const std::string uuid = uuidOf(media);
			FakeHost host;
			CaptureManager manager(host);
			manager.setSettings(activating(uuid));
			REQUIRE(manager.manualStart());
			CHECK(manager.status(uuid).stats.state == CaptureState::Running);
			CHECK(obs_source_active(media) == held);
			CHECK(manager.status(uuid).activationLeftOut == !held);
			REQUIRE(manager.manualStop());
		}
	}
}

TEST_CASE_METHOD(ObsFixture, "a browser source is kept active only when it does not refresh on activation",
		 "[obs][manager]")
{
	for (const bool refreshes : {false, true}) {
		CAPTURE(refreshes);
		OBSSourceAutoRelease browser =
			patternWith(tapeloop::test::kBrowserStandInId, "Scoreboard", 640, 360, false);
		if (refreshes) {
			OBSDataAutoRelease setting = obs_data_create();
			obs_data_set_bool(setting, "restart_when_active", true);
			obs_source_update(browser, setting);
		}
		const std::string uuid = uuidOf(browser);
		FakeHost host;
		CaptureManager manager(host);
		manager.setSettings(activating(uuid));
		REQUIRE(manager.manualStart());
		CHECK(manager.status(uuid).stats.state == CaptureState::Running);
		CHECK(obs_source_active(browser) == !refreshes);
		CHECK(manager.status(uuid).activationLeftOut == refreshes);
		REQUIRE(manager.manualStop());
	}
}

TEST_CASE_METHOD(ObsFixture, "an image source is not kept active", "[obs][manager]")
{
	OBSSourceAutoRelease image = patternWith(tapeloop::test::kImageStandInId, "Logo", 640, 360, false);
	const std::string uuid = uuidOf(image);
	FakeHost host;
	CaptureManager manager(host);
	manager.setSettings(activating(uuid));
	REQUIRE(manager.manualStart());
	CHECK(manager.status(uuid).stats.state == CaptureState::Running);
	CHECK_FALSE(obs_source_active(image));
	CHECK(manager.status(uuid).activationLeftOut);
	REQUIRE(manager.manualStop());
}

TEST_CASE_METHOD(ObsFixture, "a change of the restart setting applies while the buffers run", "[obs][manager]")
{
	OBSDataAutoRelease noRestart = obs_data_create();
	obs_data_set_bool(noRestart, "restart_on_activate", false);
	OBSDataAutoRelease restart = obs_data_create();
	obs_data_set_bool(restart, "restart_on_activate", true);
	OBSSourceAutoRelease media = patternWith(tapeloop::test::kMediaStandInId, "Clip", 640, 360, false);
	obs_source_update(media, noRestart);
	const std::string uuid = uuidOf(media);
	FakeHost host;
	CaptureManager manager(host);
	manager.setSettings(activating(uuid));
	REQUIRE(manager.manualStart());
	REQUIRE(obs_source_active(media));

	obs_source_update(media, restart);
	manager.poll();
	CHECK_FALSE(obs_source_active(media));
	CHECK(manager.status(uuid).activationLeftOut);
	CHECK(manager.status(uuid).stats.state == CaptureState::Running);

	obs_source_update(media, noRestart);
	manager.poll();
	CHECK(obs_source_active(media));
	CHECK_FALSE(manager.status(uuid).activationLeftOut);

	// Polling again takes no second activation.
	manager.poll();
	REQUIRE(manager.manualStop());
	CHECK_FALSE(obs_source_active(media));
}

TEST_CASE_METHOD(ObsFixture, "a running source follows the activation setting at once", "[obs][manager]")
{
	OBSSourceAutoRelease camera = patternWith(tapeloop::test::kTestPatternId, "Camera", 640, 360, false);
	OBSSourceAutoRelease media = patternWith(tapeloop::test::kMediaStandInId, "Clip", 640, 360, false);
	const std::string cameraUuid = uuidOf(camera);
	const std::string mediaUuid = uuidOf(media);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = activating(cameraUuid);
	settings.sources[mediaUuid].selected = true;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(obs_source_active(camera));
	REQUIRE(manager.status(mediaUuid).activationLeftOut);

	SECTION("turning it off lets go of the source and the note")
	{
		settings.activateOffAir = false;
		manager.setSettings(settings);
		CHECK_FALSE(obs_source_active(camera));
		CHECK_FALSE(manager.status(mediaUuid).activationLeftOut);
		settings.activateOffAir = true;
		manager.setSettings(settings);
		CHECK(obs_source_active(camera));
		CHECK(manager.status(mediaUuid).activationLeftOut);
		REQUIRE(manager.manualStop());
	}
	SECTION("stopping the buffers clears the note")
	{
		REQUIRE(manager.manualStop());
		CHECK_FALSE(obs_source_active(camera));
		CHECK(manager.status(mediaUuid).stats.state == CaptureState::Stopped);
		CHECK_FALSE(manager.status(mediaUuid).activationLeftOut);
	}
}

TEST_CASE_METHOD(ObsFixture, "a source with a size only while active starts once activated", "[obs][manager]")
{
	OBSSourceAutoRelease media = patternWith(tapeloop::test::kTestPatternId, "Media", 640, 360, true);
	const std::string uuid = uuidOf(media);
	REQUIRE(obs_source_get_width(media) == 0);
	FakeHost host;
	CaptureManager manager(host);
	manager.setSettings(activating(uuid));
	REQUIRE(manager.manualStart());
	manager.poll();
	CHECK(manager.status(uuid).stats.state == CaptureState::Running);
	REQUIRE(manager.manualStop());
	CHECK_FALSE(obs_source_active(media));
}

TEST_CASE_METHOD(ObsFixture, "a waiting source keeps one activation and gives it back when asked", "[obs][manager]")
{
	OBSSourceAutoRelease never = patternWith(tapeloop::test::kTestPatternId, "Never", 0, 0, false);
	const std::string uuid = uuidOf(never);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = activating(uuid);
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(manager.status(uuid).stats.state == CaptureState::Waiting);
	REQUIRE(obs_source_active(never));

	SECTION("retries take no second activation")
	{
		manager.poll();
		manager.poll();
		manager.setSettings(settings);
		REQUIRE(manager.manualStop());
		CHECK_FALSE(obs_source_active(never));
	}
	SECTION("turning activation off lets go of it at the next retry")
	{
		settings.activateOffAir = false;
		manager.setSettings(settings);
		manager.poll();
		CHECK(manager.status(uuid).stats.state == CaptureState::Waiting);
		CHECK_FALSE(obs_source_active(never));
		REQUIRE(manager.manualStop());
	}
	SECTION("removing the source lets go of it")
	{
		OBSWeakSourceAutoRelease weak = obs_source_get_weak_source(never);
		obs_source_remove(never);
		never = nullptr;
		manager.poll();
		CHECK(waitFor([&] { return obs_weak_source_expired(weak); }, 5s));
		manager.manualStop();
	}
}

TEST_CASE_METHOD(ObsFixture, "a replay takes the window of every captured buffer", "[obs][manager][replay]")
{
	OBSSourceAutoRelease first = createTestPattern(320, 180, "First");
	OBSSourceAutoRelease second = createTestPattern(320, 180, "Second");
	const std::string firstUuid = uuidOf(first);
	const std::string secondUuid = uuidOf(second);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(firstUuid);
	settings.sources[secondUuid].selected = true;
	settings.sources[secondUuid].length = 2s;
	settings.startWithOutputs = false;
	manager.setSettings(settings);

	// Nothing captured yet, nothing to keep.
	CHECK(manager.captureReplay() == 0);
	CHECK(manager.library().size() == 0);

	REQUIRE(manager.manualStart());
	const auto gops = [&](const std::string &uuid) {
		const tapeloop::SourceBuffer *buffer = manager.buffer(uuid);
		return buffer ? buffer->stats().gopCount : 0;
	};
	const auto heldFor = [&](const std::string &uuid) {
		const tapeloop::SourceBuffer *buffer = manager.buffer(uuid);
		const tapeloop::SourceBufferStats stats = buffer ? buffer->stats() : tapeloop::SourceBufferStats{};
		return stats.gopCount != 0 ? stats.newestTime - stats.oldestTime : tapeloop::Nanoseconds{0};
	};
	REQUIRE(waitFor([&] { return heldFor(firstUuid) >= 3s && heldFor(secondUuid) >= 2s; }, 60s));

	const uint64_t id = manager.captureReplay();
	REQUIRE(id != 0);
	const Replay *replay = manager.library().find(id);
	REQUIRE(replay);
	REQUIRE(replay->index);
	const tapeloop::ReplayIndex &index = *replay->index;
	REQUIRE(index.sources.size() == 2);
	CHECK(sourceOf(*replay, firstUuid).name == "First");
	// Both sources render on the same video clock, so their clips end together.
	const tapeloop::Nanoseconds gap = sourceOf(*replay, firstUuid).out - sourceOf(*replay, secondUuid).out;
	CHECK(std::chrono::abs(gap) <= 100ms);
	// Each clip reaches back its own buffer's length from the capture, and the moment as
	// far as the longest of them.
	CHECK(index.end - index.start == settings.length);
	CHECK(sourceOf(*replay, firstUuid).in < index.end - 2s);
	CHECK(sourceOf(*replay, secondUuid).in >= index.end - 2s);
	CHECK(sourceOf(*replay, secondUuid).in - (index.end - 2s) <= 100ms);

	// The buffers keep recording, and a later capture is a replay of its own.
	const size_t before = gops(firstUuid);
	REQUIRE(waitFor([&] { return gops(firstUuid) > before; }, 60s));
	CHECK(manager.status(firstUuid).stats.state == CaptureState::Running);
	const uint64_t later = manager.captureReplay();
	REQUIRE(later != 0);
	CHECK(manager.library().list() == std::vector<uint64_t>{later, id});
	CHECK(manager.library().current() == later);
	CHECK(manager.library().find(later)->capturedAt >= manager.library().find(id)->capturedAt);

	// Buffers that stopped still hold what they recorded.
	REQUIRE(manager.manualStop());
	const uint64_t stopped = manager.captureReplay();
	REQUIRE(stopped != 0);
	CHECK(manager.library().find(stopped)->sources.size() == 2);

	// A source no longer selected takes its buffer with it.
	settings.sources[secondUuid].selected = false;
	manager.setSettings(settings);
	const uint64_t alone = manager.captureReplay();
	REQUIRE(alone != 0);
	REQUIRE(manager.library().find(alone)->sources.size() == 1);
	CHECK(manager.library().find(alone)->sources[0].key == firstUuid);
	manager.finishWrites();
}

TEST_CASE_METHOD(ObsFixture, "a replay reaches back the length its buffer started with", "[obs][manager][replay]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.length = 2s;
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	const auto held = [&] {
		const tapeloop::SourceBuffer *buffer = manager.buffer(uuid);
		return buffer ? buffer->stats() : tapeloop::SourceBufferStats{};
	};
	REQUIRE(waitFor(
		[&] {
			const tapeloop::SourceBufferStats stats = held();
			return stats.gopCount >= 2 && stats.newestTime - stats.oldestTime >= 2s;
		},
		60s));
	// How far back the clip of a replay starts from the capture.
	const auto reachOf = [&](uint64_t id) {
		const Replay *replay = manager.library().find(id);
		REQUIRE(replay);
		REQUIRE(replay->index);
		REQUIRE(replay->index->sources.size() == 1);
		return replay->index->end - replay->index->sources[0].in;
	};

	// A running buffer keeps the length it started with until it starts again.
	settings.length = 1s;
	manager.setSettings(settings);
	REQUIRE(manager.status(uuid).stats.state == CaptureState::Running);
	const uint64_t running = manager.captureReplay();
	REQUIRE(running != 0);
	CHECK(reachOf(running) <= 2s);
	CHECK(reachOf(running) >= 2s - 100ms);

	// A stopped buffer gives what still lies in the window, and nothing once it all lies
	// before it, when the next poll lets go of it.
	REQUIRE(manager.manualStop());
	REQUIRE(held().gopCount != 0);
	const uint64_t stopped = manager.captureReplay();
	REQUIRE(stopped != 0);
	CHECK(reachOf(stopped) <= 2s);
	manager.poll();
	CHECK(held().gopCount != 0);
	std::this_thread::sleep_for(2500ms);
	CHECK(manager.captureReplay() == 0);
	manager.poll();
	CHECK(held().gopCount == 0);
	manager.finishWrites();
}

TEST_CASE_METHOD(ObsFixture, "a replay is saved in its broadcast folder and read back from it",
		 "[obs][manager][replay]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	const fs::path folder = manager.broadcastFolder();
	CHECK(folder.parent_path() == host.dir.path() / "Tapeloop");
	CHECK(tapeloop::utf8FromPath(folder.filename()).starts_with("F\xC3\xBAtbol_ Liga_2026 20"));
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 3); }, 60s));

	const uint64_t id = manager.captureReplay();
	REQUIRE(id != 0);
	CHECK(manager.library().find(id)->state == ReplayState::Writing);
	// A source playing the replay finds its files as soon as they are written, with no
	// poll, before the store lets go of the capture's GOPs.
	const std::shared_ptr<const tapeloop::ReplayFiles> files = manager.library().find(id)->files;
	REQUIRE(files);
	CHECK(waitFor([&] { return files->get() != nullptr; }, 10s));
	CHECK(manager.library().find(id)->state == ReplayState::Writing);
	manager.finishWrites();
	const Replay *replay = manager.library().find(id);
	REQUIRE(replay->state == ReplayState::Stored);
	REQUIRE(files->get());
	CHECK(files->get()->manifest == replay->manifest);
	CHECK(files->get()->index == replay->index);
	CHECK(replay->manifest.parent_path() == folder);
	CHECK(replay->broadcast == tapeloop::utf8FromPath(folder.filename()));
	const std::optional<tapeloop::ReplayIndex> onDisk = tapeloop::readReplayIndex(replay->manifest);
	REQUIRE(onDisk);
	CHECK(onDisk->sources[0].frameTimes == replay->index->sources[0].frameTimes);

	// Every GOP reads back from disk as the buffer holds it. The last one was still being
	// encoded at the capture: only the capture held that copy, so only the disk has it now.
	tapeloop::GopReader reader;
	const tapeloop::StoredSource &source = replay->index->sources[0];
	REQUIRE(source.gops.size() == replay->live[0].size());
	size_t alive = 0;
	for (size_t gop = 0; gop < source.gops.size(); ++gop) {
		const std::shared_ptr<const tapeloop::Gop> read = reader.read(replay->manifest, source, gop).gop;
		REQUIRE(read);
		if (const std::shared_ptr<const tapeloop::Gop> live = replay->live[0][gop].lock()) {
			++alive;
			CHECK(reader.read(replay->manifest, source, gop, live).gop == live);
			CHECK(tapeloop::test::sameGop(*read, *live));
		}
	}
	CHECK(alive + 1 >= source.gops.size());
	manager.manualStop();
}

TEST_CASE_METHOD(ObsFixture, "a replay that overlaps the one before writes only what is new", "[obs][manager][replay]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 3); }, 60s));
	const uint64_t first = manager.captureReplay();
	const size_t held = manager.buffer(uuid)->stats().gopCount;
	REQUIRE(waitFor([&] { return manager.buffer(uuid)->stats().gopCount > held; }, 60s));
	const uint64_t second = manager.captureReplay();
	manager.finishWrites();

	const tapeloop::StoredSource &before = manager.library().find(first)->index->sources[0];
	const tapeloop::StoredSource &after = manager.library().find(second)->index->sources[0];
	REQUIRE(manager.library().find(second)->state == ReplayState::Stored);
	// The GOPs both hold are the same chunks on disk.
	size_t shared = 0;
	for (const tapeloop::StoredGop &gop : after.gops) {
		for (const tapeloop::StoredGop &earlier : before.gops) {
			if (gop.segment == earlier.segment && gop.offset == earlier.offset) {
				++shared;
			}
		}
	}
	CHECK(shared + 2 >= before.gops.size());
	CHECK(shared < after.gops.size());
	manager.manualStop();
}

TEST_CASE_METHOD(ObsFixture, "replays and their tags are read back after OBS starts again", "[obs][manager][replay]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	std::vector<tapeloop::ReplayId> captured;
	{
		CaptureManager manager(host);
		BufferSettings settings = selecting(uuid);
		settings.startWithOutputs = false;
		manager.setSettings(settings);
		REQUIRE(manager.manualStart());
		REQUIRE(waitFor([&] { return hasGops(manager, uuid, 2); }, 60s));
		const uint64_t goal = manager.captureReplay();
		const uint64_t foul = manager.captureReplay();
		// One tagged while it is being written, one once it is on disk.
		CHECK(manager.tagReplay(goal, "Goal"));
		manager.finishWrites();
		CHECK(manager.tagReplay(foul, "Foul"));
		CHECK(manager.tagReplay(foul, "Penalty"));
		CHECK(tapeloop::obs::ManagerDockBackend(manager).untagReplay(foul, "Penalty"));
		captured = {manager.library().find(goal)->uuid, manager.library().find(foul)->uuid};
		manager.onExit();
	}

	CaptureManager manager(host);
	manager.loadLibrary();
	manager.finishWrites();
	REQUIRE(manager.library().size() == 2);
	for (const uint64_t id : manager.library().list()) {
		const Replay *replay = manager.library().find(id);
		CHECK(replay->state == ReplayState::Stored);
		CHECK(replay->sources == std::vector<tapeloop::ReplaySource>{{uuid, "Pattern"}});
		CHECK(replay->broadcast.starts_with("F\xC3\xBAtbol_ Liga_2026 20"));
		if (replay->uuid == captured[0]) {
			CHECK(replay->tags == std::vector<std::string>{"Goal"});
		} else {
			CHECK(replay->uuid == captured[1]);
			CHECK(replay->tags == std::vector<std::string>{"Foul"});
		}
	}
	CHECK(manager.library().tags().size() == 2);

	// Deleting a tag, from the dock, reaches the replays on disk.
	CHECK(tapeloop::obs::ManagerDockBackend(manager).deleteTag("goal"));
	manager.finishWrites();
	CaptureManager again(host);
	again.loadLibrary();
	again.finishWrites();
	CHECK(again.library().list("Goal").empty());
	CHECK(again.library().list("Foul").size() == 1);
}

TEST_CASE_METHOD(ObsFixture, "tags a replay on disk has past the limit stay in its file", "[obs][manager][replay]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	std::filesystem::path manifest;
	{
		CaptureManager manager(host);
		BufferSettings settings = selecting(uuid);
		settings.startWithOutputs = false;
		manager.setSettings(settings);
		REQUIRE(manager.manualStart());
		REQUIRE(waitFor([&] { return hasGops(manager, uuid, 2); }, 60s));
		const uint64_t id = manager.captureReplay();
		manager.finishWrites();
		manifest = manager.library().find(id)->manifest;
		manager.onExit();
	}
	// More tags than a replay lists, and one longer than the dock takes, as a file from
	// elsewhere can have.
	std::vector<std::string> tags = numberedTags(34);
	tags.push_back(std::string(65, 'x'));
	tapeloop::ReplayWriter().writeTags(manifest, tags);

	LogCounter leftOut("out of the tag list");
	CaptureManager manager(host);
	manager.loadLibrary();
	manager.finishWrites();
	REQUIRE(manager.library().size() == 1);
	CHECK(leftOut.lines == 1);
	CHECK(leftOut.lastLine() ==
	      "[tapeloop] Left 3 tags of replays on disk out of the tag list, 2 for being past 32 "
	      "on a replay, 0 for being past 2000 in all and 1 for being longer than 64 characters; "
	      "their files keep them");
	const uint64_t id = manager.library().list().front();
	CHECK(manager.library().tagsOf(id).size() == 32);

	// Editing its tags writes its file again, with those left out.
	CHECK(tapeloop::obs::ManagerDockBackend(manager).untagReplay(id, "t00"));
	manager.finishWrites();
	const tapeloop::ReplayScan scan = tapeloop::scanReplays(host.dir.path() / "Tapeloop");
	REQUIRE(scan.replays.size() == 1);
	CHECK(scan.replays[0].tags == std::vector<std::string>(tags.begin() + 1, tags.end()));

	// So does a copy of it.
	REQUIRE(manager.exportReplay(id, ExportFormat::Replay));
	manager.finishExports();
	const std::vector<ExportStatus> exports = manager.exports();
	REQUIRE(exports.size() == 1);
	REQUIRE(exports[0].files.size() == 1);
	const std::filesystem::path imported = host.dir.path() / "Copies" / "Imported";
	std::filesystem::create_directories(imported);
	std::filesystem::copy_file(exports[0].files[0], imported / "copy.tplp");
	const tapeloop::ReplayScan copies = tapeloop::scanReplays(host.dir.path() / "Copies");
	REQUIRE(copies.replays.size() == 1);
	CHECK(copies.replays[0].tags == scan.replays[0].tags);
}

TEST_CASE_METHOD(ObsFixture, "deleting a tag takes it out of the files that hold it past the limit",
		 "[obs][manager][replay]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	std::vector<std::filesystem::path> manifests;
	{
		CaptureManager manager(host);
		BufferSettings settings = selecting(uuid);
		settings.startWithOutputs = false;
		manager.setSettings(settings);
		REQUIRE(manager.manualStart());
		REQUIRE(waitFor([&] { return hasGops(manager, uuid, 2); }, 60s));
		const std::vector<uint64_t> ids = {manager.captureReplay(), manager.captureReplay()};
		manager.finishWrites();
		for (const uint64_t id : ids) {
			manifests.push_back(manager.library().find(id)->manifest);
		}
		manager.onExit();
	}
	std::vector<std::string> tags = numberedTags(32);
	tags.insert(tags.end(), {"Foul", "offside"});
	tapeloop::ReplayWriter().writeTags(manifests[0], tags);
	tapeloop::ReplayWriter().writeTags(manifests[1], std::vector<std::string>{"goal"});

	CaptureManager manager(host);
	manager.loadLibrary();
	manager.finishWrites();
	REQUIRE(manager.library().size() == 2);
	REQUIRE(manager.library().list("foul").empty());
	tapeloop::obs::ManagerDockBackend backend(manager);
	uint64_t other = 0;
	for (const uint64_t id : manager.library().list()) {
		if (manager.library().find(id)->manifest == manifests[1]) {
			other = id;
		}
	}
	REQUIRE(backend.tagReplay(other, "foul"));
	REQUIRE(backend.untagReplay(other, "foul"));
	manager.finishWrites();
	const auto contents = [](const std::filesystem::path &path) {
		std::ifstream file(path, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(file), {});
	};
	const std::string before = contents(manifests[1]);
	REQUIRE_FALSE(before.empty());

	CHECK(backend.deleteTag("foul"));
	manager.finishWrites();
	const tapeloop::ReplayScan scan = tapeloop::scanReplays(host.dir.path() / "Tapeloop");
	REQUIRE(scan.replays.size() == 2);
	std::erase(tags, "Foul");
	for (const tapeloop::FoundReplay &found : scan.replays) {
		CHECK(found.tags == (found.manifest == manifests[0] ? tags : std::vector<std::string>{"goal"}));
	}
	// A file without the tag is not written again.
	CHECK(contents(manifests[1]) == before);
}

TEST_CASE_METHOD(ObsFixture, "a replay that cannot be saved still plays from the buffers", "[obs][manager][replay]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	// A file where the folder of replays goes.
	tapeloop::File(host.dir.path() / "Tapeloop", tapeloop::File::Mode::CreateNew).close();
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 2); }, 60s));

	LogCounter failed("could not be saved");
	const uint64_t id = manager.captureReplay();
	manager.finishWrites();
	const Replay *replay = manager.library().find(id);
	CHECK(replay->state == ReplayState::NotSaved);
	CHECK_FALSE(replay->error.empty());
	CHECK(failed.lines == 1);
	CHECK(manager.library().current() == id);
	CHECK_FALSE(replay->live[0].front().expired());

	// Without a recording folder there is nowhere to save it.
	host.folder.clear();
	REQUIRE(manager.manualStop());
	REQUIRE(manager.manualStart());
	CHECK(manager.broadcastFolder().empty());
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 1); }, 60s));
	const uint64_t nowhere = manager.captureReplay();
	REQUIRE(nowhere != 0);
	CHECK(manager.library().find(nowhere)->state == ReplayState::NotSaved);
	manager.manualStop();
}

TEST_CASE_METHOD(ObsFixture, "a stored replay holds none of the GOPs its buffer let go of", "[obs][manager][replay]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 2); }, 60s));
	const uint64_t id = manager.captureReplay();
	manager.finishWrites();

	const size_t gops = manager.library().find(id)->live[0].size();
	REQUIRE(gops != 0);

	// Unselected, the source's buffer goes, and with it every GOP; the next poll lets go
	// of the replay's frames too, which its manifest has.
	settings.sources[uuid].selected = false;
	manager.setSettings(settings);
	CHECK(manager.buffer(uuid) == nullptr);
	manager.poll();
	const Replay *replay = manager.library().find(id);
	REQUIRE(replay->state == ReplayState::Stored);
	CHECK(replay->index == nullptr);
	CHECK(replay->live.empty());
	const std::optional<tapeloop::ReplayIndex> index = tapeloop::readReplayIndex(replay->manifest);
	REQUIRE(index);
	tapeloop::GopReader reader;
	for (size_t gop = 0; gop < gops; ++gop) {
		CHECK(reader.read(replay->manifest, index->sources[0], gop));
	}
	CHECK(reader.stats().read == gops);
}

TEST_CASE_METHOD(ObsFixture, "a broadcast is named when the buffers start", "[obs][manager][replay]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuidOf(pattern));
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	CHECK(manager.broadcastFolder().empty());
	REQUIRE(manager.manualStart());
	const fs::path first = manager.broadcastFolder();
	REQUIRE_FALSE(first.empty());
	// Running on, the buffers keep it, whatever the collection is called now.
	host.collection = "Copa";
	manager.poll();
	CHECK(manager.broadcastFolder() == first);

	// A new collection starts a new broadcast.
	manager.onSceneCollectionCleanup();
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	CHECK(tapeloop::utf8FromPath(manager.broadcastFolder().filename()).starts_with("Copa 20"));
	manager.manualStop();
}

TEST_CASE_METHOD(ObsFixture, "a collection switch keeps the replays and drops the pick", "[obs][manager][replay]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 2); }, 60s));
	const uint64_t first = manager.captureReplay();
	const uint64_t second = manager.captureReplay();
	REQUIRE(first != 0);
	REQUIRE(second != 0);
	REQUIRE(manager.tagReplay(first, "Goal"));
	REQUIRE(manager.pickReplay(first));
	REQUIRE(manager.library().current() == first);

	manager.onSceneCollectionCleanup();
	manager.finishWrites();
	CHECK(manager.library().list() == std::vector<uint64_t>{second, first});
	CHECK(manager.library().list("Goal") == std::vector<uint64_t>{first});
	CHECK_FALSE(manager.library().picked());
	CHECK(manager.library().current() == second);
	// The next collection picks among them as before.
	manager.setSettings(settings);
	CHECK(manager.pickReplay(first));
	CHECK(manager.library().current() == first);
}

TEST_CASE_METHOD(ObsFixture, "a collection switched while streaming starts a new broadcast", "[obs][manager][replay]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	FakeHost host;
	host.streaming = true;
	CaptureManager manager(host);
	const BufferSettings settings = selecting(uuidOf(pattern));
	manager.setSettings(settings);
	REQUIRE(manager.running());
	REQUIRE(tapeloop::utf8FromPath(manager.broadcastFolder().filename()).starts_with("F\xC3\xBAtbol_ Liga_2026 20"));

	// The buffers stop with the old collection and start with the new one, while the
	// stream goes on throughout.
	host.collection = "Copa";
	manager.onSceneCollectionCleanup();
	manager.setSettings(settings);
	REQUIRE(manager.running());
	CHECK(tapeloop::utf8FromPath(manager.broadcastFolder().filename()).starts_with("Copa 20"));
	manager.onStreaming(false);
}

TEST_CASE_METHOD(ObsFixture, "a recording folder that appears later is used and read", "[obs][manager][replay]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	// A replay already there from an earlier broadcast.
	tapeloop::ReplayWriter().write(
		tapeloop::test::captureOf(host.dir.path() / "Tapeloop" / "Copa 2026-10-01 10-00",
					  {tapeloop::test::sourceOf("a", tapeloop::test::makeGops(2))}));
	const std::string folder = host.folder;
	host.folder.clear();
	CaptureManager manager(host);
	manager.loadLibrary();
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	CHECK(manager.broadcastFolder().empty());
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 2); }, 60s));
	// Captures with no folder keep the broadcast the buffers started, whatever the
	// collection is called by then.
	host.collection = "Copa";
	const uint64_t unsaved = manager.captureReplay();
	REQUIRE(unsaved != 0);
	CHECK(manager.library().find(unsaved)->state == ReplayState::NotSaved);
	const std::string broadcast = manager.library().find(unsaved)->broadcast;
	CHECK(broadcast.starts_with("F\xC3\xBAtbol_ Liga_2026 "));

	host.folder = folder;
	const uint64_t id = manager.captureReplay();
	REQUIRE(id != 0);
	manager.finishWrites();
	CHECK(manager.library().find(id)->state == ReplayState::Stored);
	CHECK(manager.library().find(id)->broadcast == broadcast);
	CHECK(manager.broadcastFolder() == host.dir.path() / "Tapeloop" / tapeloop::pathFromUtf8(broadcast));
	CHECK(manager.library().size() == 3);
	manager.manualStop();
}

TEST_CASE_METHOD(ObsFixture, "tags edited while a replay is written reach its file before exit",
		 "[obs][manager][replay]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 2); }, 60s));
	const uint64_t kept = manager.captureReplay();
	const uint64_t untagged = manager.captureReplay();
	CHECK(manager.tagReplay(kept, "Goal"));
	CHECK(manager.tagReplay(kept, "Foul"));
	CHECK(manager.deleteReplayTag("Foul"));
	CHECK(manager.tagReplay(untagged, "Save"));
	CHECK(manager.untagReplay(untagged, "Save"));
	manager.onExit();

	const auto tagsOf = [&](uint64_t id) {
		return tapeloop::decodeTags(tapeloop::test::fileBytes(manager.library().find(id)->manifest));
	};
	CHECK(tagsOf(kept) == std::vector<std::string>{"Goal"});
	CHECK(tagsOf(untagged).empty());

	// Read again, the library has each replay once.
	manager.loadLibrary();
	manager.finishWrites();
	CHECK(manager.library().size() == 2);
}

TEST_CASE_METHOD(ObsFixture, "a tag that cannot be written says so in the log", "[obs][manager][replay]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 2); }, 60s));
	const uint64_t id = manager.captureReplay();
	manager.finishWrites();
	const fs::path manifest = manager.library().find(id)->manifest;
	REQUIRE(fs::remove(manifest));
	fs::create_directory(manifest);

	LogCounter failed("could not be saved");
	CHECK(manager.tagReplay(id, "Goal"));
	manager.finishWrites();
	CHECK(failed.lines == 1);
	manager.manualStop();
}

TEST_CASE_METHOD(ObsFixture, "captures the store keeps up with say nothing of the disk", "[obs][manager][replay]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	settings.length = 60s;
	// The smallest budget, so that a part of it kept for writes would show.
	settings.bufferMemoryMiB = 1;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 2); }, 60s));
	REQUIRE(manager.buffer(uuid)->byteBudget() == manager.memoryBudget());

	LogCounter behind("The disk falls behind");
	LogCounter notSaved("[tapeloop] Replay %llu could not be saved: %s");
	std::vector<uint64_t> ids;
	for (int capture = 0; capture < 4; ++capture) {
		ids.push_back(manager.captureReplay());
		CHECK(ids.back() != 0);
		manager.finishWrites();
	}
	CHECK(behind.lines == 0);
	CHECK(notSaved.lines == 0);
	CHECK_FALSE(manager.writesDropped());
	for (const uint64_t id : ids) {
		CHECK(manager.library().find(id)->state == ReplayState::Stored);
	}
	manager.poll();
	CHECK(manager.buffer(uuid)->byteBudget() == manager.memoryBudget());
	manager.manualStop();
}

// A disk slow enough for the store to fall behind cannot be made from a test. Run with
// every fsync slowed down, as under strace -f -e trace=none -e inject=fsync:delay_exit=200000.
TEST_CASE_METHOD(ObsFixture, "captures that pile up on a slow disk say so once", "[.slow-disk]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 2); }, 60s));

	LogCounter behind("The disk falls behind");
	for (int capture = 0; capture < 6; ++capture) {
		manager.captureReplay();
	}
	CHECK(behind.lines == 1);
	manager.finishWrites();
	manager.captureReplay();
	manager.finishWrites();
	CHECK(behind.lines == 1);
	for (int capture = 0; capture < 6; ++capture) {
		manager.captureReplay();
	}
	CHECK(behind.lines == 2);
	manager.finishWrites();
	manager.manualStop();
}

TEST_CASE_METHOD(ObsFixture, "a poll without memory to look at the writes takes in what is written",
		 "[obs][manager][replay]")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail here");
	}
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 2); }, 60s));

	const uint64_t id = manager.captureReplay();
	REQUIRE(id != 0);
	// A poll looks at the writes first, so its first allocation is theirs.
	CHECK(waitFor(
		[&] {
			const tapeloop::test::AllocationFailure failure;
			manager.poll();
			return failure.triggered() && manager.library().find(id)->state == ReplayState::Stored;
		},
		10s));
	manager.manualStop();
}

#ifdef __linux__
namespace {

// Two sources buffered, the second with more in its buffer than the captures waiting to be
// written may keep beyond the buffers, and a store held up as a slow disk would: a tag edit
// on a stored replay whose manifest has a lease on it waits for the lease each time, and so
// do the captures behind it.
struct SlowDisk {
	SlowDisk()
	{
		settings.sources[freedUuid].selected = true;
		settings.startWithOutputs = false;
		settings.length = 60s;
		settings.bufferMemoryMiB = 1;
		manager.setSettings(settings);
		REQUIRE(manager.manualStart());
		const uint64_t bound = manager.memoryBudget() / 4;
		REQUIRE(waitFor([&] { return manager.buffer(freedUuid)->stats().bytes > bound + bound / 4; }, 60s));

		const uint64_t stored = manager.captureReplay();
		manager.finishWrites();
		REQUIRE(state(stored) == ReplayState::Stored);
		lease.emplace(manager.library().find(stored)->manifest, tapeloop::test::LeaseHolder::Kind::Write, 30s);
		if (!lease->held()) {
			SKIP("no lease can be taken here");
		}
		for (int edit = 0; edit < 4; ++edit) {
			CHECK(manager.tagReplay(stored, "Edit " + std::to_string(edit)));
		}
	}

	SlowDisk(const SlowDisk &) = delete;
	SlowDisk &operator=(const SlowDisk &) = delete;
	SlowDisk(SlowDisk &&) = delete;
	SlowDisk &operator=(SlowDisk &&) = delete;

	ReplayState state(uint64_t id) const { return manager.library().find(id)->state; }

	// Leaves what the captures hold of the second source to them alone.
	void deselectFreed()
	{
		settings.sources[freedUuid].selected = false;
		manager.setSettings(settings);
	}

	void finish()
	{
		lease->letGo();
		manager.finishWrites();
	}

	const OBSSourceAutoRelease kept = createTestPattern(320, 180, "Kept");
	const OBSSourceAutoRelease freed = createTestPattern(320, 180, "Freed");
	const std::string keptUuid = uuidOf(kept);
	const std::string freedUuid = uuidOf(freed);
	BufferSettings settings = selecting(keptUuid);
	FakeHost host;
	CaptureManager manager{host};
	std::optional<tapeloop::test::LeaseHolder> lease;
};

} // namespace

TEST_CASE_METHOD(ObsFixture, "captures waiting on a slow disk drop the oldest past a quarter of the budget",
		 "[obs][manager][replay]")
{
	SlowDisk disk;
	CaptureManager &manager = disk.manager;
	const tapeloop::obs::ManagerDockBackend backend(manager);
	LogCounter dropped("[tapeloop] Replay %llu could not be saved: %s");
	const uint64_t oldest = manager.captureReplay();
	REQUIRE(oldest != 0);
	disk.deselectFreed();
	manager.poll();
	// It is the newest too, and what it keeps takes nothing from the buffers.
	CHECK(disk.state(oldest) == ReplayState::Writing);
	CHECK_FALSE(backend.writesDropped());
	CHECK(manager.buffer(disk.keptUuid)->byteBudget() == manager.memoryBudget());

	uint64_t newest = 0;
	SECTION("as another is captured")
	{
		newest = manager.captureReplay();
		CHECK(backend.writesDropped());
	}
	SECTION("once it no longer plays")
	{
		disk.host.playing = oldest;
		newest = manager.captureReplay();
		manager.poll();
		CHECK(disk.state(oldest) == ReplayState::Writing);
		CHECK_FALSE(backend.writesDropped());
		disk.host.playing = 0;
	}
	REQUIRE(newest != 0);
	manager.poll();
	const Replay *lost = manager.library().find(oldest);
	CHECK(lost->state == ReplayState::NotSaved);
	CHECK(lost->error == tapeloop::ReplayStore::kDropped);
	CHECK(dropped.lines == 1);
	CHECK(backend.writesDropped());
	CHECK(disk.state(newest) == ReplayState::Writing);

	disk.finish();
	CHECK(disk.state(newest) == ReplayState::Stored);
	CHECK(dropped.lines == 1);
	manager.manualStop();
}

TEST_CASE_METHOD(ObsFixture, "a replay in the player leaves the captures waiting their part of the budget",
		 "[obs][manager][replay]")
{
	SlowDisk disk;
	CaptureManager &manager = disk.manager;
	const uint64_t older = manager.captureReplay();
	REQUIRE(older != 0);
	// What it keeps beyond the buffers once the second source goes: that footage, and its
	// own copy of the GOP the first one was building.
	uint64_t beyond = 0;
	const Replay *waiting = manager.library().find(older);
	REQUIRE(waiting->sources.size() == waiting->live.size());
	for (size_t i = 0; i < waiting->live.size(); ++i) {
		const auto &gops = waiting->live[i];
		REQUIRE_FALSE(gops.empty());
		const bool freed = waiting->sources[i].key == disk.freedUuid;
		for (size_t gop = freed ? 0 : gops.size() - 1; gop < gops.size(); ++gop) {
			const std::shared_ptr<const tapeloop::Gop> held = gops[gop].lock();
			REQUIRE(held);
			beyond += held->byteSize();
		}
	}
	// Within a quarter of this budget, but not of the half that playback leaves the buffers.
	constexpr uint64_t kMiB = uint64_t{1} << 20;
	disk.settings.bufferMemoryMiB = static_cast<int64_t>((4 * beyond + kMiB - 1) / kMiB);
	disk.deselectFreed();
	const uint64_t budget = manager.memoryBudget();
	manager.setPlaybackBytes(uint64_t{1} << 40);
	REQUIRE(manager.memoryBudget() == budget / 2);
	REQUIRE(beyond > manager.memoryBudget() / 4);
	REQUIRE(beyond <= budget / 4);

	const uint64_t newer = manager.captureReplay();
	REQUIRE(newer != 0);
	manager.poll();
	CHECK(disk.state(older) == ReplayState::Writing);
	CHECK_FALSE(manager.writesDropped());

	disk.finish();
	CHECK(disk.state(older) == ReplayState::Stored);
	manager.manualStop();
}

TEST_CASE_METHOD(ObsFixture, "captures a moment apart are not dropped as a buffer goes", "[obs][manager][replay]")
{
	SlowDisk disk;
	CaptureManager &manager = disk.manager;
	const uint64_t older = manager.captureReplay();
	const uint64_t newer = manager.captureReplay();
	REQUIRE(older != 0);
	REQUIRE(newer != 0);
	// Both keep the same footage of the second source, which no drop would free.
	disk.deselectFreed();
	manager.poll();
	CHECK(disk.state(older) == ReplayState::Writing);
	CHECK_FALSE(manager.writesDropped());
	CHECK(manager.buffer(disk.keptUuid)->byteBudget() == manager.memoryBudget());

	disk.finish();
	CHECK(disk.state(older) == ReplayState::Stored);
	CHECK(disk.state(newer) == ReplayState::Stored);
	manager.manualStop();
}
#endif

TEST_CASE("the advanced switch is saved with the settings", "[obs][manager]")
{
	BufferSettings settings;
	settings.showAdvanced = true;
	OBSDataAutoRelease data = createSettingsData(tapeloop::saveSettings(settings));
	CHECK(obs_data_get_bool(data, "show_advanced"));
	CHECK(readSettingsData(data).showAdvanced);
	// So is the memory the buffers may use, which settings saved before it leave
	// automatic.
	settings.bufferMemoryMiB = 3072;
	OBSDataAutoRelease budget = createSettingsData(tapeloop::saveSettings(settings));
	CHECK(obs_data_get_int(budget, "buffer_memory_mib") == 3072);
	CHECK(readSettingsData(budget).bufferMemoryMiB == 3072);
	obs_data_erase(budget, "buffer_memory_mib");
	CHECK(readSettingsData(budget).bufferMemoryMiB == 0);
	// Settings saved before it hide the advanced settings, as the switch did.
	obs_data_erase(data, "show_advanced");
	CHECK_FALSE(readSettingsData(data).showAdvanced);
}

TEST_CASE("the size of the decoded cache is saved with the settings", "[obs][manager]")
{
	BufferSettings settings;
	settings.decodedCacheMiB = 1536;
	OBSDataAutoRelease data = createSettingsData(tapeloop::saveSettings(settings));
	CHECK(obs_data_get_int(data, "decoded_cache_mib") == 1536);
	CHECK(readSettingsData(data).decodedCacheMiB == 1536);
	obs_data_set_int(data, "decoded_cache_mib", 64);
	CHECK(tapeloop::loadSettings(readSettingsData(data))->decodedCacheMiB == 128);
	// Settings saved before it keep the size every player had.
	obs_data_erase(data, "decoded_cache_mib");
	CHECK(tapeloop::loadSettings(readSettingsData(data))->decodedCacheMiB == 512);
}

TEST_CASE("how a replay plays its audio is saved with the settings", "[obs][manager]")
{
	const auto loaded = [](obs_data_t *data) {
		return tapeloop::loadSettings(readSettingsData(data)).value();
	};
	BufferSettings settings;
	settings.replayVolumeDb = -4.5;
	settings.slowMotionAudio = true;
	settings.replayTracks = 0b100010;
	OBSDataAutoRelease data = createSettingsData(tapeloop::saveSettings(settings));
	CHECK(obs_data_get_double(data, "replay_volume_db") == -4.5);
	CHECK(obs_data_get_bool(data, "slow_motion_audio"));
	CHECK(obs_data_get_int(data, "replay_tracks") == 0b100010);
	CHECK(loaded(data) == settings);
	obs_data_set_int(data, "replay_volume_db", 6);
	CHECK(loaded(data).replayVolumeDb == 6.0);
	obs_data_set_double(data, "replay_volume_db", std::numeric_limits<double>::infinity());
	CHECK(loaded(data).replayVolumeDb == 12.0);
	obs_data_set_int(data, "replay_tracks", 0);
	CHECK(loaded(data).replayTracks == 0);

	// What cannot be read, and settings saved before these.
	const BufferSettings defaults;
	obs_data_set_string(data, "replay_volume_db", "loud");
	obs_data_set_string(data, "slow_motion_audio", "yes");
	obs_data_set_string(data, "replay_tracks", "none");
	CHECK(loaded(data) == defaults);
	obs_data_set_double(data, "replay_tracks", 2.0);
	CHECK(loaded(data) == defaults);
	obs_data_erase(data, "replay_volume_db");
	obs_data_erase(data, "slow_motion_audio");
	obs_data_erase(data, "replay_tracks");
	CHECK(loaded(data) == defaults);
}

TEST_CASE("the mini player settings are saved with the settings", "[obs][manager]")
{
	BufferSettings settings;
	settings.playerPlace = tapeloop::PlayerPlace::Window;
	settings.playerShows = tapeloop::PlayerShows::Picture;
	settings.playerGeometry = "AdnQywADAAA=";
	OBSDataAutoRelease data = createSettingsData(tapeloop::saveSettings(settings));
	CHECK(std::string(obs_data_get_string(data, "player_place")) == "window");
	CHECK(std::string(obs_data_get_string(data, "player_shows")) == "picture");
	const std::optional<BufferSettings> loaded = tapeloop::loadSettings(readSettingsData(data));
	REQUIRE(loaded);
	CHECK(loaded->playerPlace == settings.playerPlace);
	CHECK(loaded->playerShows == settings.playerShows);
	CHECK(loaded->playerGeometry == settings.playerGeometry);
	// Settings saved before the mini player put it in the dock with both parts.
	obs_data_erase(data, "player_place");
	obs_data_erase(data, "player_shows");
	obs_data_erase(data, "player_geometry");
	const std::optional<BufferSettings> older = tapeloop::loadSettings(readSettingsData(data));
	REQUIRE(older);
	CHECK(older->playerPlace == tapeloop::PlayerPlace::Dock);
	CHECK(older->playerShows == tapeloop::PlayerShows::Both);
	CHECK(older->playerGeometry.empty());
}

TEST_CASE("the replay audio source is saved with the settings", "[obs][manager]")
{
	BufferSettings settings;
	settings.replayAudio = {"4f8beeda-0000-4000-8000-000000000001", "Micr\xC3\xB3"
									"fono"};
	OBSDataAutoRelease data = createSettingsData(tapeloop::saveSettings(settings));
	CHECK(obs_data_get_int(data, "version") == 1);
	CHECK(std::string(obs_data_get_string(data, "replay_audio_source")) == settings.replayAudio.uuid);
	CHECK(std::string(obs_data_get_string(data, "replay_audio_source_name")) == settings.replayAudio.name);
	CHECK(tapeloop::loadSettings(readSettingsData(data))->replayAudio == settings.replayAudio);
	// Settings saved before it have none.
	obs_data_erase(data, "replay_audio_source");
	obs_data_erase(data, "replay_audio_source_name");
	CHECK(tapeloop::loadSettings(readSettingsData(data))->replayAudio == ReplayAudioSource{});
}

TEST_CASE("what a replay with its audio does to the program is saved with the settings", "[obs][manager]")
{
	BufferSettings settings;
	settings.airAudioMode = tapeloop::AirAudioMode::PlayOver;
	OBSDataAutoRelease data = createSettingsData(tapeloop::saveSettings(settings));
	CHECK(obs_data_get_int(data, "version") == 1);
	CHECK(std::string(obs_data_get_string(data, "replay_audio_mode")) == "play_over");
	CHECK(tapeloop::loadSettings(readSettingsData(data)) == settings);
	// Settings saved before it mute the program.
	obs_data_erase(data, "replay_audio_mode");
	CHECK(tapeloop::loadSettings(readSettingsData(data)) == BufferSettings{});
}

TEST_CASE("settings saved before the other-adapter setting allow other adapters", "[obs][manager]")
{
	OBSDataAutoRelease data = createSettingsData(tapeloop::saveSettings(BufferSettings{}));
	obs_data_erase(data, "allow_other_adapters");
	CHECK(readSettingsData(data).allowOtherAdapters);
	obs_data_set_bool(data, "allow_other_adapters", false);
	CHECK_FALSE(readSettingsData(data).allowOtherAdapters);
}

TEST_CASE("the on-air settings are saved with the buffer settings", "[obs][manager]")
{
	BufferSettings settings;
	settings.air.intro = {tapeloop::AirMediaKind::Image, "/clips/intro.png", 2500ms};
	settings.air.into = {"Stinger", 900ms};
	settings.air.outro = {tapeloop::AirMediaKind::Video, "/clips/outro.mp4", 3000ms};
	settings.air.back = {"Swipe", 700ms};
	OBSDataAutoRelease data = createSettingsData(tapeloop::saveSettings(settings));
	CHECK(std::string(obs_data_get_string(data, "intro")) == "image");
	CHECK(std::string(obs_data_get_string(data, "intro_file")) == "/clips/intro.png");
	CHECK(obs_data_get_int(data, "intro_image_ms") == 2500);
	CHECK(std::string(obs_data_get_string(data, "intro_transition")) == "Stinger");
	CHECK(obs_data_get_int(data, "intro_transition_ms") == 900);
	CHECK(std::string(obs_data_get_string(data, "outro")) == "video");
	CHECK(std::string(obs_data_get_string(data, "back_transition")) == "Swipe");
	CHECK(obs_data_get_int(data, "back_transition_ms") == 700);
	CHECK(tapeloop::loadSettings(readSettingsData(data))->air == settings.air);

	// Settings saved before them put a replay on air with a fade and nothing around it.
	for (const char *key : {"intro", "intro_file", "intro_image_ms", "intro_transition", "intro_transition_ms",
				"outro", "outro_file", "outro_image_ms", "back_transition", "back_transition_ms"}) {
		obs_data_erase(data, key);
	}
	CHECK(tapeloop::loadSettings(readSettingsData(data))->air == tapeloop::AirSettings{});
}

TEST_CASE_METHOD(ObsFixture, "a stored replay exports to MP4 and as a replay file", "[obs][manager][replay][export]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host, [] { return std::make_unique<tapeloop::decode::Mp4Writer>(); });
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 3); }, 60s));
	const uint64_t id = manager.captureReplay();
	REQUIRE(id != 0);
	// Not before it is on disk.
	CHECK_FALSE(manager.exportReplay(id, ExportFormat::Mp4));
	manager.finishWrites();
	const Replay *replay = manager.library().find(id);
	REQUIRE(replay->state == ReplayState::Stored);
	const fs::path manifest = replay->manifest;
	const tapeloop::StoredSource source = replay->index->sources.front();

	CHECK(manager.canExport(ExportFormat::Mp4));
	LogCounter exported("[tapeloop] Exported '%s' to 1 file in '%s'");
	REQUIRE(manager.exportReplay(id, ExportFormat::Mp4));
	REQUIRE(manager.exportReplay(id, ExportFormat::Replay));
	CHECK_FALSE(manager.exportReplay(id + 100, ExportFormat::Mp4));
	REQUIRE(manager.exports().size() == 2);
	manager.finishExports();
	const std::vector<ExportStatus> exports = manager.exports();
	REQUIRE(exports.size() == 2);
	for (const ExportStatus &status : exports) {
		CHECK(status.replay == id);
		CHECK(status.state == ExportStatus::State::Done);
		CHECK(status.error.empty());
		CHECK(status.name == tapeloop::utf8FromPath(manifest.stem()));
	}
	CHECK(exported.lines == 2);
	const std::vector<tapeloop::ui::DockExport> shown = tapeloop::obs::ManagerDockBackend(manager).exports();
	REQUIRE(shown.size() == 2);
	CHECK(shown[0].state == tapeloop::ui::DockExport::State::Done);
	CHECK(shown[0].format == ExportFormat::Mp4);
	CHECK(shown[0].folder == tapeloop::utf8FromPath(manifest.parent_path() / "Export"));
	CHECK(shown[1].format == ExportFormat::Replay);
	CHECK(tapeloop::obs::ManagerDockBackend(manager).canExport(ExportFormat::Mp4));

	const fs::path folder = manifest.parent_path() / "Export";
	REQUIRE(exports[0].files.size() == 1);
	CHECK(exports[0].files[0] == folder / tapeloop::pathFromUtf8(exports[0].name + " - Pattern.mp4"));
	// Every frame through the out point, the frames before the in point in its GOP
	// included, as an independent reader finds them.
	const tapeloop::test::Mp4Track track = tapeloop::test::readMp4(tapeloop::test::fileBytes(exports[0].files[0]));
	size_t frames = 0;
	for (const tapeloop::Nanoseconds time : source.frameTimes) {
		frames += time <= source.out ? size_t{1} : size_t{0};
	}
	CHECK(track.samples.size() == frames);
	REQUIRE(exports[1].files.size() == 1);
	CHECK(exports[1].files[0] == folder / manifest.filename());
	const std::optional<tapeloop::ReplayIndex> copy = tapeloop::readReplayIndex(exports[1].files[0]);
	REQUIRE(copy);
	CHECK(tapeloop::selfContained(*copy));
	CHECK(copy->sources.front().frameTimes == source.frameTimes);
	manager.manualStop();
}

TEST_CASE_METHOD(ObsFixture, "every export asked for says what became of it when OBS closes",
		 "[obs][manager][replay][export]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host, [] { return std::make_unique<tapeloop::decode::Mp4Writer>(); });
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 3); }, 60s));
	const uint64_t id = manager.captureReplay();
	manager.finishWrites();
	const Replay *replay = manager.library().find(id);
	REQUIRE(replay->state == ReplayState::Stored);
	const fs::path folder = replay->manifest.parent_path() / "Export";

	// Each is done, stopped or not started, which one depending on how far the exports
	// got when OBS closed.
	LogCounter exported("[tapeloop] Exported '%s' to 1 file in '%s'");
	LogCounter stopped("[tapeloop] The export of '%s' failed: %s");
	LogCounter dropped("[tapeloop] The export of '%s' was not started, OBS is closing");
	constexpr int kExports = 20;
	for (int i = 0; i < kExports; ++i) {
		REQUIRE(manager.exportReplay(id, i % 2 == 0 ? ExportFormat::Mp4 : ExportFormat::Replay));
	}
	manager.onExit();
	CHECK(exported.lines + stopped.lines + dropped.lines == kExports);
	// OBS closing ends the manager twice, and the second time there is nothing left to say.
	manager.onExit();
	CHECK(exported.lines + stopped.lines + dropped.lines == kExports);
	CHECK_FALSE(manager.exportReplay(id, ExportFormat::Replay));
	// Only the exports that were done left a file.
	size_t files = 0;
	std::error_code error;
	for (const fs::directory_entry &entry : fs::directory_iterator(folder, error)) {
		CHECK(entry.path().extension() != ".tapeloop-part");
		++files;
	}
	CHECK(files == static_cast<size_t>(exported.lines));
}

TEST_CASE_METHOD(ObsFixture, "an export that fails says why", "[obs][manager][replay][export]")
{
	OBSSourceAutoRelease pattern = createTestPattern(320, 180, "Pattern");
	const std::string uuid = uuidOf(pattern);
	FakeHost host;
	CaptureManager manager(host);
	BufferSettings settings = selecting(uuid);
	settings.startWithOutputs = false;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(waitFor([&] { return hasGops(manager, uuid, 2); }, 60s));
	const uint64_t id = manager.captureReplay();
	manager.finishWrites();
	const Replay *replay = manager.library().find(id);
	REQUIRE(replay->state == ReplayState::Stored);
	// Without an MP4 writer only the replay file is there.
	CHECK_FALSE(manager.canExport(ExportFormat::Mp4));
	CHECK_FALSE(manager.exportReplay(id, ExportFormat::Mp4));

	// A file where the Export folder goes.
	tapeloop::File(replay->manifest.parent_path() / "Export", tapeloop::File::Mode::CreateNew).flush();
	LogCounter failed("[tapeloop] The export of '%s' failed: %s");
	REQUIRE(manager.exportReplay(id, ExportFormat::Replay));
	manager.finishExports();
	const std::vector<ExportStatus> exports = manager.exports();
	REQUIRE(exports.size() == 1);
	CHECK(exports[0].state == ExportStatus::State::Failed);
	CHECK_FALSE(exports[0].error.empty());
	CHECK(exports[0].files.empty());
	CHECK(failed.lines == 1);
	const std::vector<tapeloop::ui::DockExport> shown = tapeloop::obs::ManagerDockBackend(manager).exports();
	REQUIRE(shown.size() == 1);
	CHECK(shown[0].state == tapeloop::ui::DockExport::State::Failed);
	CHECK(shown[0].error == exports[0].error);
	CHECK(shown[0].folder.empty());
	manager.manualStop();
}
