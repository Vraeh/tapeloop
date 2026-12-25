// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "../core/StoredReplays.hpp"
#include "../core/TempDirectory.hpp"
#include "ObsFixture.hpp"
#include "TestEncoders.hpp"
#include "TestPattern.hpp"
#include "UiTasks.hpp"

#include "core/FileIo.hpp"
#include "core/ReplayWriter.hpp"
#include "obs/CaptureManager.hpp"
#include "obs/Composition.hpp"
#include "obs/ManagerDockBackend.hpp"
#include "obs/ReplaySource.hpp"
#include "obs/ReplayView.hpp"
#include "obs/SequencePlayer.hpp"

#include <catch2/catch_test_macros.hpp>
#include <obs.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

using tapeloop::AirMediaKind;
using tapeloop::AirRefusal;
using tapeloop::BufferSettings;
using tapeloop::obs::CaptureManager;
using tapeloop::SequenceEntry;
using tapeloop::obs::ManagerDockBackend;
using tapeloop::obs::SequencePlayer;
using tapeloop::test::createTestPattern;
using tapeloop::test::ObsFixture;
using tapeloop::ui::SourceState;
using namespace std::chrono_literals;

namespace {

class OfflineHost : public tapeloop::obs::CaptureHost {
public:
	bool streamingActive() const override { return false; }
	bool recordingActive() const override { return false; }
	void requestSave() override { ++saves; }
	std::string recordingFolder() const override { return tapeloop::utf8FromPath(dir.path()); }
	std::string sceneCollectionName() const override { return "Liga"; }
	void buffersStopped() override {}

	int saves = 0;
	tapeloop::test::TempDirectory dir;
};

std::vector<std::string> namesOf(const std::vector<tapeloop::ui::DockSource> &sources)
{
	std::vector<std::string> names;
	for (const tapeloop::ui::DockSource &source : sources) {
		names.push_back(source.name + (source.shown ? "" : "-"));
	}
	return names;
}

std::vector<std::string> keysOf(const SequencePlayer &sequence)
{
	std::vector<std::string> keys;
	for (const SequenceEntry &entry : sequence.state().sequence().entries()) {
		keys.push_back(entry.sourceKey + (entry.shown ? "" : "-"));
	}
	return keys;
}

} // namespace

TEST_CASE_METHOD(ObsFixture, "the dock sees the video inputs of the scene collection", "[obs][dock]")
{
	OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_int(settings, "width", 320);
	obs_data_set_int(settings, "height", 180);
	OBSSourceAutoRelease second = obs_source_create(tapeloop::test::kTestPatternId, "B camera", settings, nullptr);
	OBSSourceAutoRelease first = obs_source_create(tapeloop::test::kTestPatternId, "a camera", settings, nullptr);
	OBSSourceAutoRelease audio = obs_source_create(tapeloop::test::kSilenceId, "Microphone", nullptr, nullptr);
	OBSSceneAutoRelease scene = obs_scene_create("Scene");

	OfflineHost host;
	CaptureManager manager(host);
	ManagerDockBackend backend(manager);

	auto sources = backend.sources();
	// Audio inputs and scenes are not listed; names sort regardless of case.
	REQUIRE(sources.size() == 2);
	CHECK(sources[0].name == "a camera");
	CHECK(sources[1].name == "B camera");
	CHECK(sources[0].uuid == obs_source_get_uuid(first));
	CHECK_FALSE(sources[0].selected);

	BufferSettings selected = backend.settings();
	selected.sources[sources[1].uuid].selected = true;
	backend.setSettings(selected);
	CHECK(backend.manualControlEnabled());
	REQUIRE(backend.toggleRunning());
	CHECK(backend.running());

	sources = backend.sources();
	CHECK(sources[1].selected);
	CHECK(sources[1].state == SourceState::Running);
	CHECK(sources[0].state == SourceState::Stopped);
	// The harness has no hardware encoder, so the dock hears of x264.
	CHECK(sources[1].encoderPath == tapeloop::EncoderPath::Software);
	// The frames OBS gives the encoder are counted from its start, skipped ones apart.
	CHECK(sources[0].totalFrames == 0);
	REQUIRE(tapeloop::test::waitFor([&] { return backend.sources()[1].totalFrames > 0; }, 30s));
	const auto frames = backend.sources()[1];
	CHECK(frames.skippedFrames <= frames.totalFrames);

	REQUIRE(backend.toggleRunning());
	CHECK_FALSE(backend.running());
	CHECK(backend.sources()[1].state == SourceState::Stopped);

	// The encoders a replay can use, as OBS names them, and none that encodes what a
	// replay cannot hold.
	const auto choices = backend.encoderChoices();
	const auto x264 = std::find_if(choices.begin(), choices.end(), [](const tapeloop::ui::EncoderChoice &choice) {
		return choice.id == "obs_x264";
	});
	REQUIRE(x264 != choices.end());
	CHECK_FALSE(x264->name.empty());
	CHECK(x264->name != x264->id);
	CHECK(std::none_of(choices.begin(), choices.end(), [](const tapeloop::ui::EncoderChoice &choice) {
		return choice.id == tapeloop::test::kAv1EncoderId;
	}));

	// The main canvas keeps its scenes until they are removed, as the frontend does
	// before shutting down; libobs frees source types before canvases.
	obs_source_remove(obs_scene_get_source(scene));
}

TEST_CASE_METHOD(ObsFixture, "the dock sees a source waiting for its size", "[obs][dock]")
{
	OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_int(settings, "width", 320);
	obs_data_set_int(settings, "height", 180);
	obs_data_set_bool(settings, "size_only_when_shown", true);
	OBSSourceAutoRelease display = obs_source_create(tapeloop::test::kTestPatternId, "Display", settings, nullptr);

	OfflineHost host;
	CaptureManager manager(host);
	ManagerDockBackend backend(manager);
	BufferSettings selected = backend.settings();
	selected.startWithOutputs = false;
	selected.sources[obs_source_get_uuid(display)].selected = true;
	backend.setSettings(selected);
	REQUIRE(backend.toggleRunning());

	const auto sources = backend.sources();
	REQUIRE(sources.size() == 1);
	CHECK(sources[0].state == SourceState::Waiting);
	REQUIRE(backend.toggleRunning());
}

TEST_CASE_METHOD(ObsFixture, "the dock sees a source left out of activation", "[obs][dock]")
{
	OBSSourceAutoRelease camera = createTestPattern(320, 180, "Camera");
	OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_int(settings, "width", 320);
	obs_data_set_int(settings, "height", 180);
	OBSSourceAutoRelease clip = obs_source_create(tapeloop::test::kMediaStandInId, "Clip", settings, nullptr);

	OfflineHost host;
	CaptureManager manager(host);
	ManagerDockBackend backend(manager);
	BufferSettings selected = backend.settings();
	selected.startWithOutputs = false;
	selected.activateOffAir = true;
	selected.sources[obs_source_get_uuid(camera)].selected = true;
	selected.sources[obs_source_get_uuid(clip)].selected = true;
	backend.setSettings(selected);
	REQUIRE(backend.toggleRunning());

	const auto sources = backend.sources();
	REQUIRE(sources.size() == 2);
	CHECK_FALSE(sources[0].activationLeftOut);
	CHECK(sources[1].activationLeftOut);
	REQUIRE(backend.toggleRunning());
}

TEST_CASE_METHOD(ObsFixture, "every settings change from the dock asks the host for one save", "[obs][dock]")
{
	OBSSourceAutoRelease camera = createTestPattern(320, 180, "Camera");
	OfflineHost host;
	CaptureManager manager(host);
	ManagerDockBackend backend(manager);

	BufferSettings settings = backend.settings();
	settings.startWithOutputs = false;
	settings.sources[obs_source_get_uuid(camera)].selected = true;
	backend.setSettings(settings);
	CHECK(host.saves == 1);
	settings.length = std::chrono::seconds(90);
	backend.setSettings(settings);
	CHECK(host.saves == 2);

	// Starting and stopping the buffers is not an edit of the settings.
	REQUIRE(backend.toggleRunning());
	CHECK(host.saves == 2);

	// Nor is what an edit starts or stops while the buffers run.
	settings.sources[obs_source_get_uuid(camera)].selected = false;
	backend.setSettings(settings);
	CHECK(host.saves == 3);
	settings.sources[obs_source_get_uuid(camera)].selected = true;
	backend.setSettings(settings);
	CHECK(host.saves == 4);
	REQUIRE(backend.toggleRunning());
	CHECK(host.saves == 4);
}

TEST_CASE_METHOD(ObsFixture, "the dock tells the scene collection open from the one before", "[obs][dock]")
{
	OfflineHost host;
	CaptureManager manager(host);
	ManagerDockBackend backend(manager);
	const uint64_t opened = backend.collectionId();

	BufferSettings settings = backend.settings();
	settings.length = std::chrono::seconds(90);
	backend.setSettings(settings);
	CHECK(backend.collectionId() == opened);

	manager.onSceneCollectionCleanup();
	const uint64_t next = backend.collectionId();
	CHECK(next != opened);
	manager.onSceneCollectionCleanup();
	CHECK(backend.collectionId() != next);
	CHECK(backend.collectionId() != opened);
}

TEST_CASE_METHOD(ObsFixture, "the dock is offered the transitions the sequence knows of", "[obs][dock][air]")
{
	class Catalog final : public tapeloop::obs::TransitionCatalog {
	public:
		std::optional<tapeloop::obs::TransitionTemplate> find(const std::string &) const override
		{
			return std::nullopt;
		}
		std::vector<std::string> names() const override { return {"Swipe", "Ghost"}; }
	};

	tapeloop::obs::registerReplaySource({});
	OfflineHost host;
	CaptureManager manager(host);
	CHECK(ManagerDockBackend(manager).transitions().empty());

	SequencePlayer sequence(manager.library());
	const ManagerDockBackend backend(manager, &sequence);
	CHECK(backend.transitions().empty());

	const Catalog catalog;
	sequence.setTransitions(&catalog);
	CHECK(backend.transitions() == std::vector<std::string>{"Swipe", "Ghost"});
	sequence.setTransitions(nullptr);
}

TEST_CASE_METHOD(ObsFixture, "how a replay goes on air reaches the sequence from the dock", "[obs][dock][air]")
{
	tapeloop::obs::registerReplaySource({});
	OfflineHost host;
	CaptureManager manager(host);
	SequencePlayer sequence(manager.library());
	ManagerDockBackend backend(manager, &sequence);
	const std::filesystem::path outro = host.dir.path() / "outro.png";
	std::ofstream(outro) << "unread";

	BufferSettings settings = backend.settings();
	settings.air.outro.kind = AirMediaKind::Image;
	settings.air.outro.path = tapeloop::utf8FromPath(outro);
	backend.setSettings(settings);
	CHECK(sequence.air().hasOutro());
	CHECK(host.saves == 1);

	settings.air.outro = {};
	backend.setSettings(settings);
	CHECK_FALSE(sequence.air().hasOutro());
}

TEST_CASE_METHOD(ObsFixture, "why a replay did not go on air reaches the dock", "[obs][dock][air]")
{
	tapeloop::obs::registerReplaySource({});
	OfflineHost host;
	const std::filesystem::path broadcast = host.dir.path() / "Tapeloop" / "Liga 2026-10-09 21-00";
	std::filesystem::create_directories(broadcast);
	tapeloop::File(broadcast / "broken.tplp", tapeloop::File::Mode::CreateNew)
		.writeAt(0, std::vector<uint8_t>(100, 1));
	CaptureManager manager(host);
	manager.loadLibrary();
	manager.finishWrites();
	SequencePlayer sequence(manager.library());
	ManagerDockBackend backend(manager, &sequence);
	const auto replays = backend.replays();
	REQUIRE(replays.size() == 1);

	CHECK(backend.airRefusal() == AirRefusal::None);
	CHECK_FALSE(sequence.putOnAir(replays[0].id));
	CHECK(backend.airRefusal() == AirRefusal::Damaged);
	// Without a sequence nothing goes on air, so nothing is refused.
	CHECK(ManagerDockBackend(manager).airRefusal() == AirRefusal::None);
}

TEST_CASE_METHOD(ObsFixture, "an intro or outro whose file is missing reaches the dock", "[obs][dock][air]")
{
	tapeloop::obs::registerReplaySource({});
	OfflineHost host;
	CaptureManager manager(host);
	SequencePlayer sequence(manager.library());
	ManagerDockBackend backend(manager, &sequence);
	const std::filesystem::path intro = host.dir.path() / "intro.png";
	const std::filesystem::path outro = host.dir.path() / "outro.png";
	CHECK(backend.missingIntro().empty());
	CHECK(backend.missingOutro().empty());

	BufferSettings settings = backend.settings();
	settings.air.intro.kind = AirMediaKind::Image;
	settings.air.intro.path = tapeloop::utf8FromPath(intro);
	settings.air.outro.kind = AirMediaKind::Image;
	settings.air.outro.path = tapeloop::utf8FromPath(outro);
	backend.setSettings(settings);
	CHECK(backend.missingIntro() == settings.air.intro.path);
	CHECK(backend.missingOutro() == settings.air.outro.path);
	// Without a sequence nothing goes on air, so nothing is missing.
	CHECK(ManagerDockBackend(manager).missingIntro().empty());
	CHECK(ManagerDockBackend(manager).missingOutro().empty());

	std::ofstream(intro) << "unread";
	backend.setSettings(settings);
	CHECK(backend.missingIntro().empty());
	CHECK(backend.missingOutro() == settings.air.outro.path);

	std::ofstream(outro) << "unread";
	backend.setSettings(settings);
	CHECK(backend.missingOutro().empty());

	std::filesystem::remove(intro);
	std::filesystem::remove(outro);
	// A path left under no kind asks for nothing, so its file is not missing.
	settings.air.intro.kind = AirMediaKind::None;
	settings.air.outro.kind = AirMediaKind::None;
	backend.setSettings(settings);
	CHECK(backend.missingIntro().empty());
	CHECK(backend.missingOutro().empty());

	settings.air.intro.kind = AirMediaKind::Image;
	settings.air.outro.kind = AirMediaKind::Image;
	backend.setSettings(settings);
	REQUIRE_FALSE(backend.missingIntro().empty());
	REQUIRE_FALSE(backend.missingOutro().empty());
	// With the composition gone, nothing goes on air any more.
	sequence.destroyAir();
	CHECK(backend.missingIntro().empty());
	CHECK(backend.missingOutro().empty());
}

TEST_CASE_METHOD(ObsFixture, "a dock edit waits for the replay on air to go off air", "[obs][dock][air]")
{
	tapeloop::obs::registerReplaySource({});
	const tapeloop::test::UiTasks ui;
	OBSSourceAutoRelease camera = createTestPattern(320, 180, "Camera");
	OfflineHost host;
	CaptureManager manager(host);
	SequencePlayer sequence(manager.library());
	ManagerDockBackend backend(manager, &sequence);
	BufferSettings settings = backend.settings();
	settings.startWithOutputs = false;
	settings.sources[obs_source_get_uuid(camera)].selected = true;
	backend.setSettings(settings);
	REQUIRE(backend.toggleRunning());
	REQUIRE(tapeloop::test::waitFor(
		[&] {
			const tapeloop::SourceBuffer *buffer = manager.buffer(obs_source_get_uuid(camera));
			return buffer && buffer->stats().gopCount >= 2;
		},
		std::chrono::seconds(60)));
	const uint64_t replay = backend.captureReplay();
	REQUIRE(replay != 0);
	// Cued as it is captured, and put on air from there.
	CHECK(sequence.cuedReplay() == replay);
	REQUIRE(sequence.putOnAir(replay));
	REQUIRE(sequence.air().onAir());

	const std::filesystem::path outro = host.dir.path() / "outro.png";
	std::ofstream(outro) << "unread";
	settings.air.outro.kind = AirMediaKind::Image;
	settings.air.outro.path = tapeloop::utf8FromPath(outro);
	backend.setSettings(settings);
	CHECK_FALSE(sequence.air().hasOutro());
	CHECK(backend.settings().air.outro.kind == AirMediaKind::Image);

	sequence.takeOffAir();
	CHECK_FALSE(sequence.air().onAir());
	CHECK(sequence.air().hasOutro());

	REQUIRE(backend.toggleRunning());
	manager.finishWrites();
}

TEST_CASE_METHOD(ObsFixture, "the dock captures replays through the manager", "[obs][dock][replay]")
{
	OBSSourceAutoRelease camera = createTestPattern(320, 180, "Camera");
	OfflineHost host;
	CaptureManager manager(host);
	ManagerDockBackend backend(manager);
	BufferSettings settings = backend.settings();
	settings.startWithOutputs = false;
	settings.sources[obs_source_get_uuid(camera)].selected = true;
	backend.setSettings(settings);
	CHECK(backend.captureReplay() == 0);
	CHECK(backend.replays().empty());

	REQUIRE(backend.toggleRunning());
	const tapeloop::SourceBuffer *buffer = nullptr;
	REQUIRE(tapeloop::test::waitFor(
		[&] {
			buffer = manager.buffer(obs_source_get_uuid(camera));
			return buffer && buffer->stats().gopCount >= 2;
		},
		std::chrono::seconds(60)));
	const uint64_t first = backend.captureReplay();
	const uint64_t second = backend.captureReplay();
	REQUIRE(first != 0);
	REQUIRE(second != 0);
	const auto replays = backend.replays();
	REQUIRE(replays.size() == 2);
	CHECK(replays[0].id == second);
	CHECK(replays[0].sources == 1);
	CHECK(replays[0].capturedAt.time_since_epoch().count() != 0);
	CHECK(backend.currentReplay() == second);
	backend.pickReplay(first);
	CHECK(backend.currentReplay() == first);
	CHECK(backend.tagReplay(first, "goal"));
	CHECK_FALSE(backend.tagReplay(first, " "));
	CHECK(backend.replayTags() == std::vector<std::string>{"goal"});
	const auto tagged = backend.replays("goal");
	REQUIRE(tagged.size() == 1);
	CHECK(tagged[0].id == first);
	CHECK(tagged[0].tags == std::vector<std::string>{"goal"});
	CHECK(backend.lastCapture() == second);
	REQUIRE(backend.toggleRunning());
	manager.finishWrites();
	for (const tapeloop::ui::DockReplay &replay : backend.replays()) {
		CHECK(replay.state == tapeloop::ReplayState::Stored);
		CHECK(replay.broadcast.starts_with("Liga 20"));
		CHECK_FALSE(replay.fileName.empty());
	}
	// Picking one keeps the last capture where it was.
	backend.pickReplay(first);
	CHECK(backend.lastCapture() == second);
}

TEST_CASE_METHOD(ObsFixture, "the dock lists the replays on disk by broadcast", "[obs][dock][replay]")
{
	OfflineHost host;
	const std::filesystem::path base = host.dir.path() / "Tapeloop";
	// Two broadcasts whose replays interleave in time, as after a clock was set back.
	tapeloop::ReplayWriter writer;
	const tapeloop::test::Gops gops = tapeloop::test::makeGops(2);
	for (const auto &[folder, stem, seconds] :
	     {std::tuple{"Liga 2026-10-09 21-00", "early", 10}, std::tuple{"Copa 2026-10-10 18-30", "middle", 20},
	      std::tuple{"Liga 2026-10-09 21-00", "late", 30}}) {
		tapeloop::ReplayCapture capture =
			tapeloop::test::captureOf(base / folder, {tapeloop::test::sourceOf("a", gops)}, stem);
		capture.capturedAtUtc += int64_t{seconds} * 1'000'000'000;
		writer.write(capture);
	}
	tapeloop::File(base / "Copa 2026-10-10 18-30" / "broken.tplp", tapeloop::File::Mode::CreateNew)
		.writeAt(0, std::vector<uint8_t>(100, 1));

	CaptureManager manager(host);
	ManagerDockBackend backend(manager);
	manager.loadLibrary();
	manager.finishWrites();
	const auto replays = backend.replays();
	REQUIRE(replays.size() == 4);
	CHECK(replays[0].fileName == "late");
	CHECK(replays[0].broadcast == "Liga 2026-10-09 21-00");
	CHECK(replays[1].fileName == "early");
	CHECK(replays[1].broadcast == "Liga 2026-10-09 21-00");
	CHECK(replays[2].fileName == "middle");
	CHECK(replays[2].broadcast == "Copa 2026-10-10 18-30");
	CHECK(replays[2].sources == 1);
	CHECK(replays[2].state == tapeloop::ReplayState::Stored);
	CHECK(replays[3].fileName == "broken");
	CHECK(replays[3].state == tapeloop::ReplayState::Damaged);
	CHECK(backend.currentReplay() == replays[0].id);
	CHECK(backend.lastCapture() == 0);
}

TEST_CASE_METHOD(ObsFixture, "the dock lists the sources in the order of the replay", "[obs][dock]")
{
	tapeloop::obs::registerReplaySource({});
	OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_int(settings, "width", 320);
	obs_data_set_int(settings, "height", 180);
	OBSSourceAutoRelease a = obs_source_create(tapeloop::test::kTestPatternId, "A camera", settings, nullptr);
	OBSSourceAutoRelease b = obs_source_create(tapeloop::test::kTestPatternId, "B camera", settings, nullptr);
	OBSSourceAutoRelease c = obs_source_create(tapeloop::test::kTestPatternId, "C camera", settings, nullptr);
	const std::string uuidA = obs_source_get_uuid(a);
	const std::string uuidB = obs_source_get_uuid(b);
	const std::string uuidC = obs_source_get_uuid(c);
	OfflineHost host;
	CaptureManager manager(host);

	{
		SequencePlayer sequence(manager.library());
		sequence.setEntries({{"gone", true}, {uuidC, false}});
		ManagerDockBackend backend(manager, &sequence);
		// The replay's own source is private, so it is not listed.
		CHECK(namesOf(backend.sources()) == std::vector<std::string>{"C camera-", "A camera", "B camera"});

		// The sources it did not have yet join the sequence where the dock lists them.
		REQUIRE(backend.setShown(uuidB, false));
		CHECK(keysOf(sequence) == std::vector<std::string>{"gone", uuidC + "-", uuidA, uuidB + "-"});
		CHECK(namesOf(backend.sources()) == std::vector<std::string>{"C camera-", "A camera", "B camera-"});

		REQUIRE(backend.moveSource(uuidB, uuidC));
		CHECK(keysOf(sequence) == std::vector<std::string>{"gone", uuidB + "-", uuidC + "-", uuidA});
		CHECK(namesOf(backend.sources()) == std::vector<std::string>{"B camera-", "C camera-", "A camera"});
		REQUIRE(backend.moveSource(uuidB, uuidA));
		CHECK(keysOf(sequence) == std::vector<std::string>{"gone", uuidC + "-", uuidA, uuidB + "-"});

		CHECK_FALSE(backend.moveSource(uuidA, "unknown"));
		CHECK_FALSE(backend.setShown("unknown", true));
	}

	ManagerDockBackend alone(manager);
	CHECK(namesOf(alone.sources()) == std::vector<std::string>{"A camera", "B camera", "C camera"});
	CHECK_FALSE(alone.setShown(uuidA, false));
	CHECK_FALSE(alone.moveSource(uuidA, uuidB));
}

TEST_CASE_METHOD(ObsFixture, "a drag moves the source the dock showed, though the list changed since", "[obs][dock]")
{
	tapeloop::obs::registerReplaySource({});
	OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_int(settings, "width", 320);
	obs_data_set_int(settings, "height", 180);
	OBSSourceAutoRelease a = obs_source_create(tapeloop::test::kTestPatternId, "A camera", settings, nullptr);
	OBSSourceAutoRelease b = obs_source_create(tapeloop::test::kTestPatternId, "B camera", settings, nullptr);
	OBSSourceAutoRelease c = obs_source_create(tapeloop::test::kTestPatternId, "C camera", settings, nullptr);
	OfflineHost host;
	CaptureManager manager(host);
	SequencePlayer sequence(manager.library());
	ManagerDockBackend backend(manager, &sequence);

	// The dock shows what it was given last; a source that sorts first comes after that.
	const std::vector<tapeloop::ui::DockSource> rows = backend.sources();
	REQUIRE(namesOf(rows) == std::vector<std::string>{"A camera", "B camera", "C camera"});
	OBSSourceAutoRelease added = obs_source_create(tapeloop::test::kTestPatternId, "0 camera", settings, nullptr);

	REQUIRE(backend.moveSource(rows[2].uuid, rows[0].uuid));
	CHECK(namesOf(backend.sources()) == std::vector<std::string>{"0 camera", "C camera", "A camera", "B camera"});
	CHECK(keysOf(sequence) == std::vector<std::string>{obs_source_get_uuid(added), obs_source_get_uuid(c),
							   obs_source_get_uuid(a), obs_source_get_uuid(b)});
}

TEST_CASE_METHOD(ObsFixture, "a source created since the list was last set can be dragged", "[obs][dock]")
{
	tapeloop::obs::registerReplaySource({});
	OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_int(settings, "width", 320);
	obs_data_set_int(settings, "height", 180);
	OBSSourceAutoRelease a = obs_source_create(tapeloop::test::kTestPatternId, "A camera", settings, nullptr);
	OBSSourceAutoRelease b = obs_source_create(tapeloop::test::kTestPatternId, "B camera", settings, nullptr);
	const std::string uuidA = obs_source_get_uuid(a);
	const std::string uuidB = obs_source_get_uuid(b);
	OfflineHost host;
	CaptureManager manager(host);
	SequencePlayer sequence(manager.library());
	ManagerDockBackend backend(manager, &sequence);
	REQUIRE(backend.setShown(uuidB, false));
	REQUIRE(keysOf(sequence) == std::vector<std::string>{uuidA, uuidB + "-"});

	OBSSourceAutoRelease c = obs_source_create(tapeloop::test::kTestPatternId, "C camera", settings, nullptr);
	const std::string uuidC = obs_source_get_uuid(c);
	REQUIRE(backend.moveSource(uuidC, uuidA));
	CHECK(keysOf(sequence) == std::vector<std::string>{uuidC, uuidA, uuidB + "-"});
	CHECK(namesOf(backend.sources()) == std::vector<std::string>{"C camera", "A camera", "B camera-"});
}

TEST_CASE_METHOD(ObsFixture, "the dock is offered the user's scenes and told which hold a replay view",
		 "[obs][dock][air]")
{
	class Catalog final : public tapeloop::obs::SceneCatalog {
	public:
		std::vector<tapeloop::OverlayScene> scenes() const override
		{
			return {{"9f1c0a7e-0000-4000-8000-000000000007", "Match"}};
		}
	};

	tapeloop::obs::registerReplaySource({});
	tapeloop::obs::registerReplayView("Replay view");
	const tapeloop::test::UiTasks ui;
	OfflineHost host;
	CaptureManager manager(host);
	CHECK(ManagerDockBackend(manager).scenes().empty());
	const Catalog catalog;
	SequencePlayer sequence(manager.library());
	ManagerDockBackend backend(manager, &sequence, &catalog);
	CHECK(backend.scenes() == catalog.scenes());

	const OBSSceneAutoRelease plain = obs_scene_create("Plain");
	const OBSSceneAutoRelease direct = obs_scene_create("Direct");
	const OBSSceneAutoRelease hidden = obs_scene_create("Hidden");
	const OBSSceneAutoRelease nesting = obs_scene_create("Nesting");
	const OBSSceneAutoRelease grouping = obs_scene_create("Grouping");
	const OBSSourceAutoRelease view = obs_source_create(tapeloop::obs::kReplayViewId, "View", nullptr, nullptr);
	const OBSSourceAutoRelease input = createTestPattern(64, 36, "Input");
	obs_scene_add(plain, input);
	obs_scene_add(direct, view);
	obs_sceneitem_set_visible(obs_scene_add(hidden, view), false);
	obs_scene_add(nesting, obs_scene_get_source(direct));
	obs_sceneitem_t *group = obs_scene_add_group(grouping, "Group");
	obs_sceneitem_group_add_item(group, obs_scene_add(grouping, view));
	const auto holds = [&backend](obs_scene_t *scene) {
		return backend.sceneHoldsReplay(obs_source_get_uuid(obs_scene_get_source(scene)));
	};
	CHECK_FALSE(holds(plain));
	CHECK(holds(direct));
	CHECK(holds(hidden));
	CHECK(holds(nesting));
	CHECK(holds(grouping));
	CHECK_FALSE(backend.sceneHoldsReplay(obs_source_get_uuid(input)));
	CHECK_FALSE(backend.sceneHoldsReplay(obs_source_get_uuid(view)));
	CHECK_FALSE(backend.sceneHoldsReplay("9f1c0a7e-0000-4000-8000-000000000008"));
	CHECK_FALSE(backend.sceneHoldsReplay(""));
	CHECK_FALSE(backend.sceneHoldsReplay(std::string(obs_source_get_uuid(obs_scene_get_source(direct))) + "0"));

	BufferSettings settings = backend.settings();
	settings.overlays.mode = tapeloop::OverlayMode::Scene;
	settings.overlays.scene = {obs_source_get_uuid(obs_scene_get_source(direct)), "Direct"};
	backend.setSettings(settings);
	CHECK(backend.missingScene().empty());
	obs_source_remove(obs_scene_get_source(direct));
	CHECK_FALSE(holds(direct));
	CHECK(backend.missingScene() == "Direct");
	// Without a sequence nothing goes on air, so nothing is missing.
	CHECK(ManagerDockBackend(manager).missingScene().empty());

	obs_source_remove(obs_sceneitem_get_source(group));
	for (obs_scene_t *scene : {plain.Get(), hidden.Get(), nesting.Get(), grouping.Get()}) {
		obs_source_remove(obs_scene_get_source(scene));
	}
}

TEST_CASE_METHOD(ObsFixture, "the dock is offered the sources an overlay can show and opens their properties",
		 "[obs][dock][air]")
{
	class Opener final : public tapeloop::obs::PropertiesOpener {
	public:
		void openProperties(obs_source_t *source) override { opened.emplace_back(obs_source_get_name(source)); }
		std::vector<std::string> opened;
	};

	tapeloop::obs::registerReplaySource({});
	tapeloop::obs::registerReplayView("Replay view");
	const tapeloop::test::UiTasks ui;
	OfflineHost host;
	CaptureManager manager(host);
	Opener opener;
	ManagerDockBackend backend(manager, nullptr, nullptr, &opener);

	const OBSSourceAutoRelease logo = createTestPattern(64, 36, "logo");
	const OBSSourceAutoRelease board = createTestPattern(320, 90, "Board");
	const OBSSourceAutoRelease audio =
		obs_source_create(tapeloop::test::kSilenceId, "Microphone", nullptr, nullptr);
	const OBSSourceAutoRelease view = obs_source_create(tapeloop::obs::kReplayViewId, "View", nullptr, nullptr);
	const OBSSourceAutoRelease hidden =
		obs_source_create_private(tapeloop::test::kTestPatternId, "Private", nullptr);
	const OBSSceneAutoRelease scene = obs_scene_create("Graphics");
	const OBSSceneAutoRelease grouping = obs_scene_create("Grouping");
	obs_sceneitem_t *group = obs_scene_add_group(grouping, "Group");

	const auto sources = backend.overlaySources();
	std::vector<std::tuple<std::string, bool, uint32_t, uint32_t>> listed;
	for (const tapeloop::ui::OverlaySource &source : sources) {
		listed.emplace_back(source.name, source.scene, source.width, source.height);
	}
	const tapeloop::CanvasSize canvas = backend.canvas();
	using Listed = std::tuple<std::string, bool, uint32_t, uint32_t>;
	CHECK(listed ==
	      std::vector<Listed>{
		      {"Board", false, 320, 90},
		      {"Graphics", true, static_cast<uint32_t>(canvas.width), static_cast<uint32_t>(canvas.height)},
		      {"Grouping", true, static_cast<uint32_t>(canvas.width), static_cast<uint32_t>(canvas.height)},
		      {"logo", false, 64, 36}});
	CHECK(sources[0].uuid == obs_source_get_uuid(board));
	CHECK(canvas == tapeloop::obs::mainCanvas());

	CHECK(backend.openProperties(obs_source_get_uuid(logo)));
	CHECK(opener.opened == std::vector<std::string>{"logo"});
	CHECK_FALSE(backend.openProperties("9f1c0a7e-0000-4000-8000-000000000009"));
	CHECK_FALSE(backend.openProperties(""));
	obs_source_remove(board);
	CHECK_FALSE(backend.openProperties(obs_source_get_uuid(board)));
	CHECK(opener.opened.size() == 1);
	CHECK(backend.overlaySources().size() == 3);
	// Without an opener nothing opens.
	CHECK_FALSE(ManagerDockBackend(manager).openProperties(obs_source_get_uuid(logo)));

	obs_source_remove(obs_sceneitem_get_source(group));
	obs_source_remove(obs_scene_get_source(grouping));
	obs_source_remove(obs_scene_get_source(scene));
}

TEST_CASE_METHOD(ObsFixture, "the dock gets a picture of the replay player when there is one", "[obs][dock]")
{
	tapeloop::obs::registerReplaySource({});
	OfflineHost host;
	CaptureManager manager(host);
	CHECK(ManagerDockBackend(manager).pictureSurface() == nullptr);

	std::optional<SequencePlayer> sequence(std::in_place, manager.library());
	ManagerDockBackend backend(manager, &*sequence);
	std::unique_ptr<tapeloop::ui::PictureSurface> picture = backend.pictureSurface();
	CHECK(picture != nullptr);
	// Unattached, it outlives the player.
	sequence.reset();
	obs_wait_for_destroy_queue();
	picture.reset();
}

TEST_CASE_METHOD(ObsFixture, "the dock's player controls act on the cued replay and on air", "[obs][dock][replay]")
{
	using tapeloop::ui::DockPlayer;
	using tapeloop::ui::PlayerControl;
	tapeloop::obs::registerReplaySource({});
	const tapeloop::test::UiTasks ui;
	OBSSourceAutoRelease camera = createTestPattern(320, 180, "Camera");
	OfflineHost host;
	CaptureManager manager(host);
	CHECK_FALSE(ManagerDockBackend(manager).player().loaded);
	SequencePlayer sequence(manager.library());
	ManagerDockBackend backend(manager, &sequence);
	CHECK_FALSE(backend.player().loaded);
	// Without a replay the controls reach nothing.
	backend.controlPlayer(PlayerControl::Faster, true);
	backend.seekPlayer(std::chrono::seconds(1));

	BufferSettings settings = backend.settings();
	settings.startWithOutputs = false;
	settings.sources[obs_source_get_uuid(camera)].selected = true;
	backend.setSettings(settings);
	REQUIRE(backend.toggleRunning());
	REQUIRE(tapeloop::test::waitFor(
		[&] {
			const tapeloop::SourceBuffer *buffer = manager.buffer(obs_source_get_uuid(camera));
			return buffer && buffer->stats().gopCount >= 2;
		},
		std::chrono::seconds(60)));
	REQUIRE(backend.captureReplay() != 0);
	const auto playerUntil = [&](bool (*condition)(const DockPlayer &)) {
		return tapeloop::test::waitFor([&] { return condition(backend.player()); }, std::chrono::seconds(10));
	};
	REQUIRE(playerUntil([](const DockPlayer &state) { return state.loaded && state.length.count() > 0; }));
	DockPlayer player = backend.player();
	CHECK_FALSE(player.onAir);
	CHECK_FALSE(player.playing);
	CHECK(player.position.count() == 0);

	backend.controlPlayer(PlayerControl::Faster, true);
	REQUIRE(playerUntil([](const DockPlayer &state) { return state.rate == 2000; }));
	backend.controlPlayer(PlayerControl::Reverse, true);
	REQUIRE(playerUntil([](const DockPlayer &state) { return state.rate == -2000; }));
	// Normal speed keeps the direction.
	backend.controlPlayer(PlayerControl::NormalSpeed, true);
	REQUIRE(playerUntil([](const DockPlayer &state) { return state.rate == -1000; }));
	backend.controlPlayer(PlayerControl::Reverse, true);
	REQUIRE(playerUntil([](const DockPlayer &state) { return state.rate == 1000; }));
	// The last frame is as far as a seek goes, and the clip's length is where it is.
	backend.seekPlayer(player.length + std::chrono::seconds(5));
	REQUIRE(playerUntil([](const DockPlayer &state) { return state.position == state.length; }));
	backend.seekPlayer(tapeloop::Nanoseconds{0});
	REQUIRE(playerUntil([](const DockPlayer &state) { return state.position.count() == 0; }));
	backend.controlPlayer(PlayerControl::NextFrame, true);
	REQUIRE(playerUntil([](const DockPlayer &state) { return state.position.count() > 0; }));

	REQUIRE(sequence.putOnAir(backend.currentReplay()));
	REQUIRE(playerUntil([](const DockPlayer &state) { return state.onAir && state.playing; }));
	// Paused, so that the clip, a few seconds long, stays on air.
	backend.controlPlayer(PlayerControl::PlayPause, true);
	REQUIRE(playerUntil([](const DockPlayer &state) { return state.onAir && !state.playing; }));
	backend.controlPlayer(PlayerControl::ScrubForward, true);
	REQUIRE(tapeloop::test::waitFor([&] { return sequence.player()->state().scrubbing; },
					std::chrono::seconds(10)));
	backend.controlPlayer(PlayerControl::ScrubForward, false);
	REQUIRE(tapeloop::test::waitFor([&] { return !sequence.player()->state().scrubbing; },
					std::chrono::seconds(10)));
	sequence.takeOffAir();

	REQUIRE(backend.toggleRunning());
	manager.finishWrites();
}
