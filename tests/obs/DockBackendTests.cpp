// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "../core/StoredReplays.hpp"
#include "../core/TempDirectory.hpp"
#include "LogCounter.hpp"
#include "ObsFixture.hpp"
#include "ProgramScenes.hpp"
#include "TestEncoders.hpp"
#include "TestPattern.hpp"
#include "UiTasks.hpp"
#include "ViewComputer.hpp"

#include "core/AudioIntake.hpp"
#include "core/DecodeFallback.hpp"
#include "core/FileIo.hpp"
#include "core/ReplayWriter.hpp"
#include "core/ViewMemory.hpp"
#include "decode/FFmpegDecoder.hpp"
#include "obs/AirComposition.hpp"
#include "obs/AirEvents.hpp"
#include "obs/CaptureManager.hpp"
#include "obs/GpuPictures.hpp"
#include "obs/ManagerDockBackend.hpp"
#include "obs/ProgramMuter.hpp"
#include "obs/ReplayHotkeys.hpp"
#include "obs/ReplaySource.hpp"
#include "obs/SequencePlayer.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <obs.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using tapeloop::AirAudioMode;
using tapeloop::AirMediaKind;
using tapeloop::AirPhase;
using tapeloop::AirRefusal;
using tapeloop::AirSilence;
using tapeloop::BufferSettings;
using tapeloop::obs::CaptureManager;
using tapeloop::SequenceEntry;
using tapeloop::ViewMemoryGate;
using tapeloop::obs::kReplayAudioSupported;
using tapeloop::obs::ManagerDockBackend;
using tapeloop::obs::ProgramMuter;
using tapeloop::obs::SequencePlayer;
using tapeloop::test::capturing;
using tapeloop::test::createTestPattern;
using tapeloop::test::ObsFixture;
using tapeloop::test::OnChannel;
using tapeloop::test::silence;
using tapeloop::test::ViewComputer;
using tapeloop::test::waitFor;
using tapeloop::ui::AudioSourceChoice;
using tapeloop::ui::DockMutedSource;
using tapeloop::ui::SourceState;

namespace {

class OfflineHost : public tapeloop::obs::CaptureHost {
public:
	bool streamingActive() const override { return false; }
	bool recordingActive() const override { return false; }
	void requestSave() override { ++saves; }
	std::string recordingFolder() const override { return tapeloop::utf8FromPath(dir.path()); }
	std::string sceneCollectionName() const override { return "Liga"; }
	void buffersStopped() override {}
	uint64_t replayPlaying() const override { return 0; }

	int saves = 0;
	tapeloop::test::TempDirectory dir;
};

// Runs the UI thread's tasks until the condition holds, as what the store read is taken
// in one.
bool runUntil(const std::function<bool()> &condition)
{
	return tapeloop::test::waitFor(
		[&] {
			tapeloop::test::UiTasks::run();
			return condition();
		},
		std::chrono::seconds(10));
}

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

std::string missingOf(const std::vector<tapeloop::ui::DockSource> &sources)
{
	std::string marks;
	for (const tapeloop::ui::DockSource &source : sources) {
		marks += source.missing ? 'm' : '.';
	}
	return marks;
}

OBSSourceAutoRelease createCamera(const char *name)
{
	return createTestPattern(320, 180, name);
}

// A source of a replay as its file names it.
tapeloop::CaptureSource storedAs(std::string key, std::string name, const tapeloop::test::Gops &gops)
{
	tapeloop::CaptureSource source = tapeloop::test::sourceOf(key, gops);
	source.name = std::move(name);
	return source;
}

// Writes a replay where the library finds it, captured that many seconds after the first.
void storeReplay(const OfflineHost &host, const std::string &stem, int64_t seconds,
		 std::vector<tapeloop::CaptureSource> sources)
{
	tapeloop::ReplayCapture capture = tapeloop::test::captureOf(
		host.dir.path() / "Tapeloop" / "Liga 2026-10-09 21-00", std::move(sources), stem);
	capture.capturedAtUtc += seconds * 1'000'000'000;
	tapeloop::ReplayWriter().write(capture);
}

uint64_t replayNamed(const ManagerDockBackend &backend, const std::string &stem)
{
	for (const auto &replay : backend.replays()) {
		if (replay.fileName == stem) {
			return replay.id;
		}
	}
	return 0;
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

TEST_CASE_METHOD(ObsFixture, "the dock sees what the video memory allows a source", "[obs][dock][view-memory]")
{
	OBSSourceAutoRelease large = createTestPattern(5120, 1440, "Large");
	OBSSourceAutoRelease small = createTestPattern(320, 180, "Small");
	OfflineHost host;
	ViewComputer computer;
	// The small source runs on whatever there is.
	computer.room = 0;
	CaptureManager manager(host, {}, computer.conditions());
	ManagerDockBackend backend(manager);
	backend.setSettings(capturing({obs_source_get_uuid(large), obs_source_get_uuid(small)}));
	REQUIRE(backend.toggleRunning());

	auto sources = backend.sources();
	REQUIRE(sources.size() == 2);
	CHECK(sources[0].state == SourceState::WaitingForVideoMemory);
	CHECK_FALSE(sources[0].lowVideoMemory);
	CHECK(sources[1].state == SourceState::Running);
	CHECK(sources[1].lowVideoMemory);

	computer.room = uint64_t{4} << 30;
	computer.now += ViewMemoryGate::kRecheck;
	manager.poll();
	sources = backend.sources();
	CHECK(sources[0].state == SourceState::Running);
	CHECK_FALSE(sources[1].lowVideoMemory);
}

TEST_CASE_METHOD(ObsFixture, "the dock sees a source too large to capture until it is smaller",
		 "[obs][dock][view-memory]")
{
	// What a hidden source reports: no size, or an old one.
	const char *hiddenSize = GENERATE("size_only_when_shown", "size_of_last_shown");
	CAPTURE(hiddenSize);
	OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_int(settings, "width", 8193);
	obs_data_set_int(settings, "height", 180);
	obs_data_set_bool(settings, hiddenSize, true);
	OBSSourceAutoRelease window = obs_source_create(tapeloop::test::kTestPatternId, "Window", settings, nullptr);
	OfflineHost host;
	CaptureManager manager(host);
	ManagerDockBackend backend(manager);
	const auto state = [&] {
		return backend.sources().front().state;
	};
	const auto turnsTo = [&](SourceState wanted) {
		return waitFor(
			[&] {
				manager.poll();
				return state() == wanted;
			},
			std::chrono::seconds(5));
	};
	backend.setSettings(capturing({obs_source_get_uuid(window)}));
	REQUIRE(backend.toggleRunning());
	REQUIRE(turnsTo(SourceState::TooLarge));

	obs_data_set_int(settings, "width", 320);
	obs_source_update(window, settings);
	// OBS hands the source its settings with a later frame.
	const uint32_t frames = obs_get_total_frames();
	REQUIRE(waitFor([&] { return obs_get_total_frames() - frames > 3; }, std::chrono::seconds(5)));
	manager.poll();
	CHECK(state() == SourceState::TooLarge);

	// Showing it once is enough: from then on its buffer shows it.
	obs_source_inc_showing(window);
	CHECK(turnsTo(SourceState::Running));
	obs_source_dec_showing(window);
	manager.poll();
	CHECK(state() == SourceState::Running);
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

	SequencePlayer sequence(manager.library(), manager.store());
	const ManagerDockBackend backend(manager, &sequence);
	CHECK(backend.transitions().empty());

	const Catalog catalog;
	sequence.setTransitions(&catalog);
	CHECK(backend.transitions() == std::vector<std::string>{"Swipe", "Ghost"});
	sequence.setTransitions(nullptr);
}

namespace {

constexpr const char *kAudioSceneId = "tapeloop_test_audio_scene";

// The one kind of public source with audio that is no input: libobs makes every filter
// private and takes no transition with audio of its own.
void registerAudioScene()
{
	static int scene = 0;
	obs_source_info info = {};
	info.id = kAudioSceneId;
	info.type = OBS_SOURCE_TYPE_SCENE;
	info.output_flags = OBS_SOURCE_AUDIO;
	info.get_name = [](void *) noexcept {
		return "Tapeloop test audio scene";
	};
	info.create = [](obs_data_t *, obs_source_t *) noexcept -> void * {
		return &scene;
	};
	info.destroy = [](void *) noexcept {
	};
	obs_register_source(&info);
}

OBSSourceAutoRelease createAudio(const char *name)
{
	return obs_source_create(tapeloop::test::kSilenceId, name, nullptr, nullptr);
}

std::vector<std::string> namesOf(const std::vector<AudioSourceChoice> &sources)
{
	std::vector<std::string> names;
	for (const AudioSourceChoice &source : sources) {
		names.push_back(source.name + (source.missing ? " (missing)" : ""));
	}
	return names;
}

// Sources on OBS's output channels, off them again at the end.
class Channels {
public:
	Channels() = default;
	~Channels()
	{
		for (const uint32_t channel : used_) {
			obs_set_output_source(channel, nullptr);
		}
	}
	Channels(const Channels &) = delete;
	Channels &operator=(const Channels &) = delete;
	Channels(Channels &&) = delete;
	Channels &operator=(Channels &&) = delete;

	void put(uint32_t channel, obs_source_t *source)
	{
		used_.push_back(channel);
		obs_set_output_source(channel, source);
	}

private:
	std::vector<uint32_t> used_;
};

} // namespace

TEST_CASE_METHOD(ObsFixture, "replay audio is offered from the global devices, then the other inputs by name",
		 "[obs][dock]")
{
	OBSSourceAutoRelease accented = createAudio("\xC3\x81rbitro");
	OBSSourceAutoRelease delta = createAudio("delta");
	OBSSourceAutoRelease charlie = createAudio("Charlie");
	OBSSourceAutoRelease echo = createAudio("Echo");
	OBSSourceAutoRelease alpha = createAudio("alpha");
	// With video too.
	OBSSourceAutoRelease bravo = obs_source_create(tapeloop::test::kToneId, "bravo", nullptr, nullptr);
	OBSSourceAutoRelease desktop = createAudio("Desktop Audio");
	OBSSourceAutoRelease secondDesktop = createAudio("Another Desktop");
	OBSSourceAutoRelease mic = createAudio("Mic/Aux");
	OBSSourceAutoRelease lastMic = createAudio("Booth");
	Channels channels;
	channels.put(1, desktop);
	channels.put(2, secondDesktop);
	channels.put(3, mic);
	// One source in two places is one choice.
	channels.put(4, mic);
	channels.put(6, lastMic);
	// Next to the global devices, where another plugin may put what it wants.
	channels.put(7, charlie);

	OfflineHost host;
	CaptureManager manager(host);
	ManagerDockBackend backend(manager);
	const std::vector<AudioSourceChoice> sources = backend.audioSources();
	CHECK(namesOf(sources) == std::vector<std::string>{"Desktop Audio", "Another Desktop", "Mic/Aux", "Booth",
							   "alpha", "bravo", "Charlie", "delta", "Echo",
							   "\xC3\x81rbitro"});
	CHECK(sources[0].uuid == obs_source_get_uuid(desktop));
	CHECK(sources[4].uuid == obs_source_get_uuid(alpha));
}

TEST_CASE_METHOD(ObsFixture, "only public inputs with audio are offered for replay audio", "[obs][dock]")
{
	registerAudioScene();
	tapeloop::obs::registerReplaySource({});
	OBSSourceAutoRelease mic = createAudio("Mic/Aux");
	OBSSourceAutoRelease removed = createAudio("Removed");
	obs_source_remove(removed);
	OBSSourceAutoRelease removedDevice = createAudio("Removed device");
	obs_source_remove(removedDevice);
	OBSSourceAutoRelease camera = createTestPattern(320, 180, "Camera");
	OBSSourceAutoRelease slides = createTestPattern(320, 180, "Slides");
	OBSSourceAutoRelease hidden = obs_source_create_private(tapeloop::test::kSilenceId, "Private", nullptr);
	OBSSourceAutoRelease audioScene = obs_source_create(kAudioSceneId, "Audio scene", nullptr, nullptr);
	REQUIRE((obs_source_get_output_flags(audioScene) & OBS_SOURCE_AUDIO) != 0);
	OBSSceneAutoRelease scene = obs_scene_create("Scene");
	obs_sceneitem_t *group = obs_scene_add_group(scene, "Group");
	REQUIRE(group);
	Channels channels;
	channels.put(1, camera);
	channels.put(2, obs_scene_get_source(scene));
	channels.put(3, hidden);
	channels.put(4, audioScene);
	channels.put(5, removedDevice);

	OfflineHost host;
	CaptureManager manager(host);
	const SequencePlayer sequence(manager.library(), manager.store());
	REQUIRE(sequence.source());
	CHECK(namesOf(ManagerDockBackend(manager).audioSources()) == std::vector<std::string>{"Mic/Aux"});

	obs_source_remove(obs_scene_get_source(scene));
}

TEST_CASE_METHOD(ObsFixture, "a replay audio source OBS no longer has is offered last, marked", "[obs][dock]")
{
	OBSSourceAutoRelease device = createAudio("Desktop Audio");
	Channels channels;
	channels.put(1, device);
	OBSSourceAutoRelease mic = createAudio("Commentary");
	const std::string uuid = obs_source_get_uuid(mic);
	OBSSourceAutoRelease other = createAudio("Studio");

	OfflineHost host;
	CaptureManager manager(host);
	ManagerDockBackend backend(manager);
	const std::vector<std::string> all{"Desktop Audio", "Commentary", "Studio"};
	CHECK(namesOf(backend.audioSources()) == all);
	BufferSettings settings = backend.settings();
	settings.replayAudio.uuid = uuid;
	backend.setSettings(settings);
	CHECK(namesOf(backend.audioSources()) == all);

	obs_source_remove(mic);
	mic = nullptr;
	const std::vector<AudioSourceChoice> sources = backend.audioSources();
	CHECK(namesOf(sources) == std::vector<std::string>{"Desktop Audio", "Studio", "Commentary (missing)"});
	CHECK(sources.back().uuid == uuid);

	// Another source of that name is another choice.
	OBSSourceAutoRelease again = createAudio("Commentary");
	CHECK(namesOf(backend.audioSources()) ==
	      std::vector<std::string>{"Desktop Audio", "Commentary", "Studio", "Commentary (missing)"});

	settings.replayAudio = {};
	backend.setSettings(settings);
	CHECK(namesOf(backend.audioSources()) == all);
}

TEST_CASE_METHOD(ObsFixture, "the dock hears that no replay audio is received", "[obs][dock][audio]")
{
	OfflineHost host;
	ViewComputer computer;
	CaptureManager manager(host, {}, computer.conditions());
	ManagerDockBackend backend(manager);
	BufferSettings settings;
	settings.replayAudio = {"4f8beeda-0000-4000-8000-000000000001", "Mic"};
	backend.setSettings(settings);
	REQUIRE(manager.manualStart());
	CHECK_FALSE(backend.noReplayAudioReceived());
	computer.now += tapeloop::kNoAudioAfter;
	CHECK(backend.noReplayAudioReceived());
	REQUIRE(manager.manualStop());
	CHECK_FALSE(backend.noReplayAudioReceived());
}

TEST_CASE_METHOD(ObsFixture, "how a replay goes on air reaches the sequence from the dock", "[obs][dock][air]")
{
	tapeloop::obs::registerReplaySource({});
	const tapeloop::test::UiTasks ui;
	OfflineHost host;
	CaptureManager manager(host);
	SequencePlayer sequence(manager.library(), manager.store());
	ManagerDockBackend backend(manager, &sequence);
	const std::filesystem::path outro = host.dir.path() / "outro.png";
	std::ofstream(outro) << "unread";

	BufferSettings settings = backend.settings();
	settings.air.outro.kind = AirMediaKind::Image;
	settings.air.outro.path = tapeloop::utf8FromPath(outro);
	backend.setSettings(settings);
	CHECK(runUntil([&] { return sequence.air().hasOutro(); }));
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
	SequencePlayer sequence(manager.library(), manager.store());
	ManagerDockBackend backend(manager, &sequence);
	const auto replays = backend.replays();
	REQUIRE(replays.size() == 1);

	CHECK(backend.airRefusal() == AirRefusal::None);
	CHECK_FALSE(sequence.putOnAir(replays[0].id));
	CHECK(backend.airRefusal() == AirRefusal::Damaged);
	// Without a sequence nothing goes on air, so nothing is refused.
	CHECK(ManagerDockBackend(manager).airRefusal() == AirRefusal::None);
}

TEST_CASE_METHOD(ObsFixture, "the dock's buttons put the current replay on air as their hotkeys do", "[obs][dock][air]")
{
	tapeloop::obs::registerReplaySource({});
	const tapeloop::test::UiTasks ui;
	OfflineHost host;
	const tapeloop::test::Gops gops = tapeloop::test::makeGops(120);
	storeReplay(host, "goal", 0, {tapeloop::test::sourceOf("a", gops)});
	CaptureManager manager(host);
	manager.loadLibrary();
	manager.finishWrites();
	std::optional<SequencePlayer> sequence(std::in_place, manager.library(), manager.store());
	ManagerDockBackend backend(manager, &*sequence);
	sequence->cueCurrent();
	const uint64_t replay = backend.currentReplay();
	REQUIRE(replay != 0);
	REQUIRE(runUntil([&] { return sequence->cuedReplay() == replay; }));
	backend.chooseNextAirAudio(AirAudioMode::PlayOver);

	const bool withAudio = GENERATE(false, true);
	const auto press = [&] {
		if (withAudio) {
			backend.putOnAirWithAudio();
		} else {
			backend.putOnAir();
		}
	};
	press();
	CHECK(sequence->state().phase() == AirPhase::Source);
	CHECK(sequence->replayPlaying() == replay);
	CHECK(backend.airRefusal() == AirRefusal::None);
	// Without a source chosen there is no audio to play, which only one of them asks for.
	const AirSilence none = kReplayAudioSupported ? AirSilence::NoAudioSource : AirSilence::Unsupported;
	CHECK(backend.airSilence() == (withAudio ? none : AirSilence::None));
	press();
	CHECK(backend.airRefusal() == AirRefusal::AlreadyOnAir);
	CHECK(backend.nextAirAudio() == AirAudioMode::PlayOver);

	backend.takeOffAir();
	CHECK(sequence->state().phase() == AirPhase::Live);
	CHECK(backend.airRefusal() == AirRefusal::None);
	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "the choice for the next replay with audio stays in its scene collection",
		 "[obs][dock][air]")
{
	tapeloop::obs::registerReplaySource({});
	const tapeloop::test::UiTasks ui;
	OfflineHost host;
	CaptureManager manager(host);
	SequencePlayer sequence(manager.library(), manager.store());
	ManagerDockBackend backend(manager, &sequence);
	CHECK(backend.nextAirAudio() == AirAudioMode::MuteProgram);
	BufferSettings settings = backend.settings();
	settings.airAudioMode = AirAudioMode::PlayOver;
	backend.setSettings(settings);
	CHECK(backend.nextAirAudio() == AirAudioMode::PlayOver);
	host.saves = 0;

	backend.chooseNextAirAudio(AirAudioMode::MuteProgram);
	CHECK(backend.nextAirAudio() == AirAudioMode::MuteProgram);
	CHECK(backend.settings().airAudioMode == AirAudioMode::PlayOver);
	CHECK(host.saves == 0);

	sequence.close();
	CHECK(backend.nextAirAudio() == AirAudioMode::PlayOver);
	// The dock can still be used while the next collection loads.
	backend.chooseNextAirAudio(AirAudioMode::MuteProgram);
	sequence.open();
	CHECK(backend.nextAirAudio() == AirAudioMode::PlayOver);
}

TEST_CASE_METHOD(ObsFixture, "without a sequence the dock's buttons put nothing on air", "[obs][dock][air]")
{
	OfflineHost host;
	CaptureManager manager(host);
	ManagerDockBackend backend(manager);
	backend.putOnAir();
	backend.putOnAirWithAudio();
	backend.takeOffAir();
	backend.chooseNextAirAudio(AirAudioMode::PlayOver);
	CHECK(backend.airRefusal() == AirRefusal::None);
	CHECK(backend.airSilence() == AirSilence::None);
	CHECK(backend.nextAirAudio() == AirAudioMode::MuteProgram);
}

TEST_CASE_METHOD(ObsFixture, "what is muted for a replay reaches the dock sorted by name", "[obs][dock][mute]")
{
	tapeloop::obs::registerReplaySource({});
	const tapeloop::test::UiTasks ui;
	OfflineHost host;
	CaptureManager manager(host);
	ProgramMuter muter(tapeloop::obs::kAirChannel, [] {});
	SequencePlayer sequence(manager.library(), manager.store());
	ManagerDockBackend backend(manager, &sequence);
	const std::array<OBSSourceAutoRelease, 3> sources{silence("1"), silence("2"), silence("3")};
	const OnChannel first(1, sources[0]);
	const OnChannel second(2, sources[1]);
	const OnChannel third(3, sources[2]);
	std::array<obs_source_t *, 3> expected{sources[0], sources[1], sources[2]};
	std::sort(expected.begin(), expected.end(), [](const obs_source_t *a, const obs_source_t *b) {
		return std::string_view(obs_source_get_uuid(a)) > obs_source_get_uuid(b);
	});
	// The muter has them by UUID, so by name they come the other way round.
	obs_source_set_name(expected[0], "Desktop");
	obs_source_set_name(expected[1], "microphone");
	obs_source_set_name(expected[2], "Music");

	muter.start();
	// Nobody has told the backend of a muter.
	CHECK(backend.mutedForReplay().empty());
	sequence.setMuter(&muter);
	const std::vector<DockMutedSource> listed = backend.mutedForReplay();
	REQUIRE(listed.size() == 3);
	for (size_t i = 0; i < expected.size(); ++i) {
		CHECK(listed[i].uuid == obs_source_get_uuid(expected[i]));
		CHECK(listed[i].name == obs_source_get_name(expected[i]));
		CHECK_FALSE(listed[i].leftMuted);
	}
	CHECK(ManagerDockBackend(manager).mutedForReplay().empty());
	muter.restore();
	CHECK(backend.mutedForReplay().empty());
}

TEST_CASE_METHOD(ObsFixture, "muted sources with the same name keep their order in the dock", "[obs][dock][mute]")
{
	tapeloop::obs::registerReplaySource({});
	const tapeloop::test::UiTasks ui;
	OfflineHost host;
	CaptureManager manager(host);
	ProgramMuter muter(tapeloop::obs::kAirChannel, [] {});
	SequencePlayer sequence(manager.library(), manager.store());
	sequence.setMuter(&muter);
	const ManagerDockBackend backend(manager, &sequence);
	const OBSSourceAutoRelease silent = silence("Effect");
	// Of another type, or it would pass for a copy of the first.
	const OBSSourceAutoRelease tone = obs_source_create_private(tapeloop::test::kToneId, "Effect", nullptr);
	const OnChannel first(1, silent);
	const OnChannel second(2, tone);

	muter.start();
	const std::vector<DockMutedSource> listed = backend.mutedForReplay();
	REQUIRE(listed.size() == 2);
	CHECK(listed[0].name == listed[1].name);
	CHECK(listed[0].uuid < listed[1].uuid);
	muter.restore();
}

TEST_CASE_METHOD(ObsFixture, "the dock leaves a source muted when the replay ends", "[obs][dock][mute]")
{
	tapeloop::obs::registerReplaySource({});
	const tapeloop::test::UiTasks ui;
	OfflineHost host;
	CaptureManager manager(host);
	ProgramMuter muter(tapeloop::obs::kAirChannel, [] {});
	SequencePlayer sequence(manager.library(), manager.store());
	ManagerDockBackend backend(manager, &sequence);
	const OBSSourceAutoRelease microphone = silence("Microphone");
	const OBSSourceAutoRelease desktop = silence("Desktop");
	const OnChannel first(1, microphone);
	const OnChannel second(2, desktop);
	const std::string uuid = obs_source_get_uuid(microphone);
	const auto isLeft = [&] {
		const std::vector<DockMutedSource> listed = backend.mutedForReplay();
		REQUIRE(listed.size() == 2);
		CHECK_FALSE(listed[0].leftMuted);
		return listed[1].leftMuted;
	};

	muter.start();
	// With no sequence and with no muter there is nobody to tell.
	ManagerDockBackend(manager).leaveMuted(uuid, true);
	backend.leaveMuted(uuid, true);
	sequence.setMuter(&muter);
	CHECK_FALSE(isLeft());
	backend.leaveMuted(uuid, true);
	CHECK(isLeft());
	backend.leaveMuted(uuid, false);
	CHECK_FALSE(isLeft());
	backend.leaveMuted(uuid, true);
	muter.restore();
	CHECK(obs_source_muted(microphone));
	CHECK_FALSE(obs_source_muted(desktop));
}

TEST_CASE_METHOD(ObsFixture, "an intro or outro whose file is missing reaches the dock", "[obs][dock][air]")
{
	tapeloop::obs::registerReplaySource({});
	const tapeloop::test::UiTasks ui;
	OfflineHost host;
	CaptureManager manager(host);
	SequencePlayer sequence(manager.library(), manager.store());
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
	CHECK(runUntil([&] { return backend.missingIntro() == settings.air.intro.path; }));
	CHECK(runUntil([&] { return backend.missingOutro() == settings.air.outro.path; }));
	// Without a sequence nothing goes on air, so nothing is missing.
	CHECK(ManagerDockBackend(manager).missingIntro().empty());
	CHECK(ManagerDockBackend(manager).missingOutro().empty());

	std::ofstream(intro) << "unread";
	backend.setSettings(settings);
	CHECK(runUntil([&] { return backend.missingIntro().empty(); }));
	CHECK(backend.missingOutro() == settings.air.outro.path);

	std::ofstream(outro) << "unread";
	backend.setSettings(settings);
	CHECK(runUntil([&] { return backend.missingOutro().empty(); }));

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
	REQUIRE(runUntil([&] { return !backend.missingIntro().empty() && !backend.missingOutro().empty(); }));
	// With the composition gone, nothing goes on air any more.
	sequence.destroyAir();
	CHECK(backend.missingIntro().empty());
	CHECK(backend.missingOutro().empty());
}

TEST_CASE_METHOD(ObsFixture, "an intro or outro that could not be played reaches the dock", "[obs][dock][air]")
{
	tapeloop::obs::registerReplaySource({});
	const tapeloop::test::UiTasks ui;
	OBSSourceAutoRelease camera = createTestPattern(320, 180, "Camera");
	OfflineHost host;
	CaptureManager manager(host);
	SequencePlayer sequence(manager.library(), manager.store());
	ManagerDockBackend backend(manager, &sequence);
	const std::filesystem::path intro = host.dir.path() / "intro.mp4";
	const std::filesystem::path outro = host.dir.path() / "outro.mp4";
	std::ofstream(intro) << tapeloop::test::kUnplayableFile;
	std::ofstream(outro) << tapeloop::test::kUnplayableFile;
	BufferSettings settings = backend.settings();
	settings.startWithOutputs = false;
	settings.sources[obs_source_get_uuid(camera)].selected = true;
	settings.air.intro.kind = AirMediaKind::Video;
	settings.air.intro.path = tapeloop::utf8FromPath(intro);
	settings.air.outro.kind = AirMediaKind::Video;
	settings.air.outro.path = tapeloop::utf8FromPath(outro);
	backend.setSettings(settings);
	REQUIRE(runUntil([&] { return sequence.air().hasIntro() && sequence.air().hasOutro(); }));
	REQUIRE(backend.toggleRunning());
	REQUIRE(tapeloop::test::waitFor(
		[&] {
			const tapeloop::SourceBuffer *buffer = manager.buffer(obs_source_get_uuid(camera));
			return buffer && buffer->stats().gopCount >= 2;
		},
		std::chrono::seconds(60)));
	const uint64_t replay = backend.captureReplay();
	REQUIRE(replay != 0);
	CHECK(backend.unplayableIntro().empty());
	CHECK(backend.unplayableOutro().empty());

	// An end before the video started counts for nothing.
	const auto endPart = [&](AirPhase part) {
		return runUntil([&] {
			if (sequence.state().phase() == part) {
				obs_source_media_ended(sequence.air().partSource(part));
			}
			return sequence.state().phase() != part;
		});
	};
	REQUIRE(sequence.putOnAir(replay));
	REQUIRE(sequence.state().phase() == AirPhase::Intro);
	REQUIRE(endPart(AirPhase::Intro));
	CHECK(backend.unplayableIntro() == settings.air.intro.path);
	CHECK(backend.unplayableOutro().empty());
	sequence.takeOffAir();
	REQUIRE(sequence.state().phase() == AirPhase::Outro);
	REQUIRE(endPart(AirPhase::Outro));
	CHECK(backend.unplayableIntro() == settings.air.intro.path);
	CHECK(backend.unplayableOutro() == settings.air.outro.path);
	// Without a sequence nothing goes on air, so nothing failed to play.
	CHECK(ManagerDockBackend(manager).unplayableIntro().empty());
	CHECK(ManagerDockBackend(manager).unplayableOutro().empty());

	// With the composition gone, nothing goes on air any more.
	sequence.destroyAir();
	CHECK(backend.unplayableIntro().empty());
	CHECK(backend.unplayableOutro().empty());
}

TEST_CASE_METHOD(ObsFixture, "a dock edit waits for the replay on air to go off air", "[obs][dock][air]")
{
	tapeloop::obs::registerReplaySource({});
	const tapeloop::test::UiTasks ui;
	OBSSourceAutoRelease camera = createTestPattern(320, 180, "Camera");
	OfflineHost host;
	CaptureManager manager(host);
	SequencePlayer sequence(manager.library(), manager.store());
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
	CHECK(runUntil([&] { return sequence.air().hasOutro(); }));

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
		SequencePlayer sequence(manager.library(), manager.store());
		sequence.setEntries({{"gone", true}, {uuidC, false}});
		ManagerDockBackend backend(manager, &sequence);
		// The replay's own source is private, so it is not listed.
		CHECK(namesOf(backend.sources()) == std::vector<std::string>{"C camera-", "A camera", "B camera"});

		// The sources it did not have yet join the sequence where the dock lists them.
		REQUIRE(backend.setShown(uuidB, false));
		CHECK(keysOf(sequence) == std::vector<std::string>{"gone", uuidC + "-", uuidA, uuidB + "-"});
		CHECK(host.saves == 1);
		CHECK(manager.settings().sequence ==
		      std::vector<SequenceEntry>(sequence.state().sequence().entries().begin(),
						 sequence.state().sequence().entries().end()));
		CHECK(namesOf(backend.sources()) == std::vector<std::string>{"C camera-", "A camera", "B camera-"});

		REQUIRE(backend.moveSource(uuidB, uuidC));
		CHECK(keysOf(sequence) == std::vector<std::string>{"gone", uuidB + "-", uuidC + "-", uuidA});
		CHECK(namesOf(backend.sources()) == std::vector<std::string>{"B camera-", "C camera-", "A camera"});
		REQUIRE(backend.moveSource(uuidB, uuidA));
		CHECK(keysOf(sequence) == std::vector<std::string>{"gone", uuidC + "-", uuidA, uuidB + "-"});

		CHECK(host.saves == 3);
		CHECK(manager.settings().sequence.size() == 4);
		CHECK(manager.settings().sequence[1] == SequenceEntry{uuidC, false});

		CHECK_FALSE(backend.moveSource(uuidA, "unknown"));
		CHECK_FALSE(backend.setShown("unknown", true));
		CHECK(host.saves == 3);
	}

	ManagerDockBackend alone(manager);
	CHECK(namesOf(alone.sources()) == std::vector<std::string>{"A camera", "B camera", "C camera"});
	CHECK_FALSE(alone.setShown(uuidA, false));
	CHECK_FALSE(alone.moveSource(uuidA, uuidB));
}

TEST_CASE_METHOD(ObsFixture, "the dock's list comes back with the scene collection", "[obs][dock]")
{
	tapeloop::obs::registerReplaySource({});
	OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_int(settings, "width", 320);
	obs_data_set_int(settings, "height", 180);
	OBSSourceAutoRelease a = obs_source_create(tapeloop::test::kTestPatternId, "A camera", settings, nullptr);
	OBSSourceAutoRelease c = obs_source_create(tapeloop::test::kTestPatternId, "C camera", settings, nullptr);
	const std::string uuidA = obs_source_get_uuid(a);
	const std::string uuidC = obs_source_get_uuid(c);
	OfflineHost host;
	OBSDataAutoRelease collection = obs_data_create();
	{
		OBSSourceAutoRelease b =
			obs_source_create(tapeloop::test::kTestPatternId, "B camera", settings, nullptr);
		CaptureManager manager(host);
		SequencePlayer sequence(manager.library(), manager.store());
		ManagerDockBackend backend(manager, &sequence);
		REQUIRE(backend.moveSource(obs_source_get_uuid(b), uuidA));
		REQUIRE(backend.moveSource(uuidC, uuidA));
		REQUIRE(backend.setShown(uuidA, false));
		CHECK(namesOf(backend.sources()) == std::vector<std::string>{"B camera", "C camera", "A camera-"});
		manager.save(collection);
	}

	// B camera is deleted since the save, and a source that sorts first is added.
	OBSSourceAutoRelease added = obs_source_create(tapeloop::test::kTestPatternId, "0 camera", settings, nullptr);
	CaptureManager manager(host);
	SequencePlayer sequence(manager.library(), manager.store());
	ProgramMuter muter(tapeloop::obs::kAirChannel, [] {});
	tapeloop::obs::loadCollection(collection, sequence, manager, muter);
	CHECK(keysOf(sequence) == std::vector<std::string>{uuidC, uuidA + "-"});
	ManagerDockBackend backend(manager, &sequence);
	CHECK(namesOf(backend.sources()) == std::vector<std::string>{"C camera", "A camera-", "0 camera"});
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
	SequencePlayer sequence(manager.library(), manager.store());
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
	SequencePlayer sequence(manager.library(), manager.store());
	ManagerDockBackend backend(manager, &sequence);
	REQUIRE(backend.setShown(uuidB, false));
	REQUIRE(keysOf(sequence) == std::vector<std::string>{uuidA, uuidB + "-"});

	OBSSourceAutoRelease c = obs_source_create(tapeloop::test::kTestPatternId, "C camera", settings, nullptr);
	const std::string uuidC = obs_source_get_uuid(c);
	REQUIRE(backend.moveSource(uuidC, uuidA));
	CHECK(keysOf(sequence) == std::vector<std::string>{uuidC, uuidA, uuidB + "-"});
	CHECK(namesOf(backend.sources()) == std::vector<std::string>{"C camera", "A camera", "B camera-"});
}

TEST_CASE_METHOD(ObsFixture, "the dock lists the sources that only the current replay has", "[obs][dock][missing]")
{
	tapeloop::obs::registerReplaySource({});
	const tapeloop::test::UiTasks ui;
	OBSSourceAutoRelease a = createCamera("A camera");
	OBSSourceAutoRelease c = createCamera("C camera");
	const std::string uuidA = obs_source_get_uuid(a);
	const std::string uuidC = obs_source_get_uuid(c);
	OfflineHost host;
	const tapeloop::test::Gops gops = tapeloop::test::makeGops(2);
	storeReplay(host, "older", 10, {storedAs("gone-d", "D camera", gops)});
	// A camera was renamed since. One frame cannot play, so it is not listed.
	storeReplay(host, "newer", 20,
		    {storedAs("gone-z", "Z camera", gops), storedAs(uuidA, "Old name", gops),
		     storedAs("gone-b", "b camera", gops),
		     tapeloop::CaptureSource{"gone-short", "Short",
					     tapeloop::Clip(gops, gops[0]->startTime(), gops[0]->startTime())}});
	CaptureManager manager(host);
	SequencePlayer sequence(manager.library(), manager.store());
	ManagerDockBackend backend(manager, &sequence);
	CHECK(missingOf(backend.sources()) == "..");
	manager.loadLibrary();
	manager.finishWrites();
	const uint64_t newer = replayNamed(backend, "newer");
	const uint64_t older = replayNamed(backend, "older");
	REQUIRE(backend.currentReplay() == newer);
	sequence.cueCurrent();
	// Nothing of it is known until the store has read it.
	CHECK(missingOf(backend.sources()) == "..");
	REQUIRE(runUntil([&] { return !sequence.replaySources().empty(); }));

	auto sources = backend.sources();
	CHECK(namesOf(sources) == std::vector<std::string>{"A camera", "b camera", "C camera", "Z camera"});
	REQUIRE(missingOf(sources) == ".m.m");
	CHECK(sources[1].uuid == "gone-b");
	CHECK_FALSE(sources[1].selected);
	// Listing them edits nothing.
	CHECK(keysOf(sequence).empty());
	CHECK(host.saves == 0);

	// Another replay lists its own instead, once it is read too.
	backend.pickReplay(older);
	CHECK(missingOf(backend.sources()) == "..");
	REQUIRE(runUntil([&] { return !sequence.replaySources().empty(); }));
	sources = backend.sources();
	CHECK(namesOf(sources) == std::vector<std::string>{"A camera", "C camera", "D camera"});
	CHECK(missingOf(sources) == "..m");

	// Without the replays there is nothing to miss.
	ManagerDockBackend alone(manager);
	CHECK(missingOf(alone.sources()) == "..");
}

TEST_CASE_METHOD(ObsFixture, "a missing source is hidden and moved like any other", "[obs][dock][missing]")
{
	tapeloop::obs::registerReplaySource({});
	const tapeloop::test::UiTasks ui;
	OBSSourceAutoRelease a = createCamera("A camera");
	OBSSourceAutoRelease c = createCamera("C camera");
	const std::string uuidA = obs_source_get_uuid(a);
	const std::string uuidC = obs_source_get_uuid(c);
	OfflineHost host;
	const tapeloop::test::Gops gops = tapeloop::test::makeGops(2);
	storeReplay(host, "replay", 10,
		    {storedAs("gone-b", "B camera", gops), storedAs(uuidA, "A camera", gops),
		     storedAs(uuidC, "C camera", gops)});
	CaptureManager manager(host);
	SequencePlayer sequence(manager.library(), manager.store());
	ManagerDockBackend backend(manager, &sequence);
	manager.loadLibrary();
	manager.finishWrites();
	sequence.cueCurrent();
	REQUIRE(runUntil([&] { return sequence.cuedSource() == uuidA; }));

	REQUIRE(backend.setShown("gone-b", false));
	CHECK(keysOf(sequence) == std::vector<std::string>{uuidA, "gone-b-", uuidC});
	CHECK(namesOf(backend.sources()) == std::vector<std::string>{"A camera", "B camera-", "C camera"});
	REQUIRE(backend.setShown("gone-b", true));
	REQUIRE(backend.setShown(uuidA, false));
	REQUIRE(backend.moveSource("gone-b", uuidA));
	CHECK(keysOf(sequence) == std::vector<std::string>{"gone-b", uuidA + "-", uuidC});
	CHECK(namesOf(backend.sources()) == std::vector<std::string>{"B camera", "A camera-", "C camera"});
	CHECK(missingOf(backend.sources()) == "m..");
	// The replay would start with it now.
	sequence.cueCurrent();
	CHECK(sequence.cuedSource() == "gone-b");
	REQUIRE(backend.moveSource("gone-b", uuidC));
	CHECK(namesOf(backend.sources()) == std::vector<std::string>{"A camera-", "C camera", "B camera"});
	REQUIRE(backend.moveSource(uuidC, uuidA));

	// The others are saved in the order the dock shows, without it.
	OBSDataAutoRelease collection = obs_data_create();
	manager.save(collection);
	ProgramMuter muter(tapeloop::obs::kAirChannel, [] {});
	tapeloop::obs::loadCollection(collection, sequence, manager, muter);
	CHECK(keysOf(sequence) == std::vector<std::string>{uuidC, uuidA + "-"});
}

TEST_CASE_METHOD(ObsFixture, "a missing source is hidden and moved while its replay is on air", "[obs][dock][missing]")
{
	tapeloop::obs::registerReplaySource({});
	const tapeloop::test::UiTasks ui;
	OBSSourceAutoRelease a = createCamera("A camera");
	const std::string uuidA = obs_source_get_uuid(a);
	OfflineHost host;
	const tapeloop::test::Gops gops = tapeloop::test::makeGops(120);
	storeReplay(host, "other", 10, {storedAs("gone-x", "X camera", gops)});
	storeReplay(host, "replay", 20,
		    {storedAs(uuidA, "A camera", gops), storedAs("gone-b", "B camera", gops),
		     storedAs("gone-c", "C camera", gops), storedAs("gone-d", "D camera", gops)});
	CaptureManager manager(host);
	std::optional<SequencePlayer> sequence(std::in_place, manager.library(), manager.store());
	ManagerDockBackend backend(manager, &*sequence);
	manager.loadLibrary();
	manager.finishWrites();
	sequence->cueCurrent();
	REQUIRE(runUntil([&] { return sequence->cuedReplay() != 0; }));
	REQUIRE(sequence->putOnAir(replayNamed(backend, "replay")));
	CHECK(namesOf(backend.sources()) == std::vector<std::string>{"A camera", "B camera", "C camera", "D camera"});
	CHECK(missingOf(backend.sources()) == ".mmm");

	REQUIRE(backend.setShown("gone-b", false));
	REQUIRE(backend.moveSource("gone-d", "gone-c"));
	CHECK(namesOf(backend.sources()) == std::vector<std::string>{"A camera", "B camera-", "D camera", "C camera"});
	sequence->skip();
	CHECK(sequence->state().source() == "gone-d");

	// The replay on air is the current one, whatever the list has picked and the store read.
	const uint64_t reads = manager.store().readsDone();
	backend.pickReplay(replayNamed(backend, "other"));
	REQUIRE(runUntil([&] { return manager.store().readsDone() > reads; }));
	tapeloop::test::UiTasks::run();
	CHECK(namesOf(backend.sources()) == std::vector<std::string>{"A camera", "B camera-", "D camera", "C camera"});

	sequence.reset();
	obs_wait_for_destroy_queue();
}

TEST_CASE_METHOD(ObsFixture, "a missing source that OBS gets back is an ordinary one again", "[obs][dock][missing]")
{
	tapeloop::obs::registerReplaySource({});
	const tapeloop::test::UiTasks ui;
	OBSSourceAutoRelease a = createCamera("A camera");
	const std::string uuidA = obs_source_get_uuid(a);
	OBSSourceAutoRelease b = createCamera("B camera");
	const std::string uuidB = obs_source_get_uuid(b);
	OfflineHost host;
	const tapeloop::test::Gops gops = tapeloop::test::makeGops(2);
	storeReplay(host, "replay", 10, {storedAs(uuidA, "A camera", gops), storedAs(uuidB, "B camera", gops)});
	CaptureManager manager(host);
	SequencePlayer sequence(manager.library(), manager.store());
	ManagerDockBackend backend(manager, &sequence);
	manager.loadLibrary();
	manager.finishWrites();
	sequence.cueCurrent();
	REQUIRE(runUntil([&] { return sequence.replaySources().size() == 2; }));
	CHECK(missingOf(backend.sources()) == "..");

	// As the frontend does to undo a deletion.
	OBSDataAutoRelease saved = obs_save_source(b);
	b = nullptr;
	obs_wait_for_destroy_queue();
	CHECK(namesOf(backend.sources()) == std::vector<std::string>{"A camera", "B camera"});
	REQUIRE(missingOf(backend.sources()) == ".m");
	REQUIRE(backend.moveSource(uuidB, uuidA));
	REQUIRE(backend.setShown(uuidB, false));

	b = obs_load_source(saved);
	REQUIRE(b);
	REQUIRE(obs_source_get_uuid(b) == uuidB);
	CHECK(namesOf(backend.sources()) == std::vector<std::string>{"B camera-", "A camera"});
	CHECK(missingOf(backend.sources()) == "..");
}

TEST_CASE_METHOD(ObsFixture, "whatever a replay names its sources, the dock lists them", "[obs][dock][missing]")
{
	tapeloop::obs::registerReplaySource({});
	const tapeloop::test::UiTasks ui;
	OfflineHost host;
	const tapeloop::test::Gops gops = tapeloop::test::makeGops(2);
	storeReplay(host, "hostile", 20,
		    {storedAs("empty", "", gops), storedAs("spaces", "  ", gops), storedAs("lines", "one\ntwo", gops),
		     storedAs("long", std::string(5'000, 'x'), gops), storedAs("key\xFF", "zz\xFF", gops)});
	std::vector<tapeloop::CaptureSource> many;
	for (int i = 0; i < 70; ++i) {
		const std::string number = std::to_string(100 + i);
		many.push_back(storedAs("key-" + number, "Camera " + number, gops));
	}
	storeReplay(host, "many", 10, std::move(many));
	CaptureManager manager(host);
	SequencePlayer sequence(manager.library(), manager.store());
	ManagerDockBackend backend(manager, &sequence);
	manager.loadLibrary();
	manager.finishWrites();
	sequence.cueCurrent();
	REQUIRE(runUntil([&] { return !sequence.replaySources().empty(); }));

	auto sources = backend.sources();
	// Not made fit to show, which is the dock's part, but no longer than a replay keeps.
	CHECK(namesOf(sources) == std::vector<std::string>{"", "  ", "one\ntwo",
							   std::string(tapeloop::kMaxSourceNameBytes, 'x'), "zz\xFF"});
	REQUIRE(missingOf(sources) == "mmmmm");
	REQUIRE(sources[4].uuid == "key\xFF");
	REQUIRE(backend.moveSource(sources[4].uuid, sources[0].uuid));
	REQUIRE(backend.setShown("key\xFF", false));
	CHECK(namesOf(backend.sources()).front() == "zz\xFF-");

	backend.pickReplay(replayNamed(backend, "many"));
	REQUIRE(runUntil([&] { return !sequence.replaySources().empty(); }));
	sources = backend.sources();
	REQUIRE(sources.size() == 64);
	CHECK(sources.back().name == "Camera 163");
}

TEST_CASE_METHOD(ObsFixture, "what the dock logs goes to the log of OBS as it is", "[obs][dock]")
{
	OfflineHost host;
	CaptureManager manager(host);
	const tapeloop::test::LogCounter said("[tapeloop] %s");
	// Not taken for a format.
	ManagerDockBackend(manager).log("The dock could not update the sources: 100%s %n");
	CHECK(said.lines == 1);
}

TEST_CASE_METHOD(ObsFixture, "the dock gets a picture of the replay player when there is one", "[obs][dock]")
{
	tapeloop::obs::registerReplaySource({});
	OfflineHost host;
	CaptureManager manager(host);
	CHECK(ManagerDockBackend(manager).pictureSurface() == nullptr);

	std::optional<SequencePlayer> sequence(std::in_place, manager.library(), manager.store());
	ManagerDockBackend backend(manager, &*sequence);
	std::unique_ptr<tapeloop::ui::PictureSurface> picture = backend.pictureSurface();
	CHECK(picture != nullptr);
	// Unattached, it outlives the player.
	sequence.reset();
	obs_wait_for_destroy_queue();
	picture.reset();
}

namespace {

// Never given a picture on the GPU, for a decoder that has none.
class UnusedGpuPictures final : public tapeloop::obs::GpuPictures {
public:
	bool prepare(uint32_t, uint32_t) noexcept override { return false; }
	tapeloop::DecodeFallback refusal() const noexcept override { return tapeloop::DecodeFallback::None; }
	bool publish(const tapeloop::decode::Picture &, Tag) noexcept override { return false; }
	std::optional<Tag> latch() noexcept override { return std::nullopt; }
	bool draw(tapeloop::obs::PictureRenderer &, uint32_t, uint32_t) noexcept override { return false; }
	uint64_t generation() const noexcept override { return 0; }
};

} // namespace

TEST_CASE_METHOD(ObsFixture, "the dock's player controls act on the cued replay and on air", "[obs][dock][replay]")
{
	using tapeloop::DecodeFallback;
	using tapeloop::ui::DockPlayer;
	using tapeloop::ui::PlayerControl;
	tapeloop::obs::registerReplaySource(
		[](bool) { return std::make_unique<tapeloop::decode::FFmpegDecoder>(); }, std::nullopt,
		[]() -> std::unique_ptr<tapeloop::obs::GpuPictures> { return std::make_unique<UnusedGpuPictures>(); });
	const tapeloop::test::UiTasks ui;
	OBSSourceAutoRelease camera = createTestPattern(320, 180, "Camera");
	OfflineHost host;
	CaptureManager manager(host);
	CHECK_FALSE(ManagerDockBackend(manager).player().loaded);
	SequencePlayer sequence(manager.library(), manager.store());
	ManagerDockBackend backend(manager, &sequence);
	CHECK_FALSE(backend.player().loaded);
	// Without a replay the controls reach nothing.
	backend.controlPlayer(PlayerControl::Faster, true);
	backend.seekPlayer(std::chrono::seconds(1), backend.player().clip);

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
	CHECK(player.fallback == DecodeFallback::None);
	CHECK(player.clip != 0);
	CHECK(player.clip == sequence.player()->state().clip);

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
	backend.seekPlayer(player.length + std::chrono::seconds(5), player.clip);
	REQUIRE(playerUntil([](const DockPlayer &state) { return state.position == state.length; }));
	backend.seekPlayer(tapeloop::Nanoseconds{0}, player.clip);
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
	REQUIRE(playerUntil([](const DockPlayer &state) { return state.fallback == DecodeFallback::NotDecodedOnGpu; }));

	// The keys and the dock each let go of their own hold only, and the scrub goes on the
	// way of the one still held.
	using tapeloop::obs::HotkeyAction;
	using tapeloop::obs::runHotkey;
	const auto scrubbing = [&] {
		return sequence.player()->state().scrubbing;
	};
	const auto stillScrubbing = [&] {
		return !tapeloop::test::waitFor([&] { return !scrubbing(); }, std::chrono::milliseconds(500));
	};
	backend.controlPlayer(PlayerControl::ScrubForward, true);
	runHotkey(HotkeyAction::ScrubBackward, true, manager, sequence);
	REQUIRE(tapeloop::test::waitFor(scrubbing, std::chrono::seconds(10)));
	runHotkey(HotkeyAction::ScrubBackward, false, manager, sequence);
	const tapeloop::Nanoseconds turned = backend.player().position;
	REQUIRE(tapeloop::test::waitFor([&] { return scrubbing() && backend.player().position > turned; },
					std::chrono::seconds(10)));
	runHotkey(HotkeyAction::ScrubForward, true, manager, sequence);
	backend.controlPlayer(PlayerControl::ScrubForward, false);
	CHECK(stillScrubbing());
	backend.controlPlayer(PlayerControl::ScrubBackward, true);
	runHotkey(HotkeyAction::ScrubForward, false, manager, sequence);
	CHECK(stillScrubbing());
	backend.controlPlayer(PlayerControl::ScrubBackward, false);
	REQUIRE(tapeloop::test::waitFor([&] { return !scrubbing(); }, std::chrono::seconds(10)));
	sequence.takeOffAir();

	// Why it was decoded in memory stays with no replay loaded.
	REQUIRE(sequence.setShown(obs_source_get_uuid(camera), false));
	player = backend.player();
	CHECK_FALSE(player.loaded);
	CHECK(player.fallback == DecodeFallback::NotDecodedOnGpu);
	sequence.close();
	CHECK(backend.player().fallback == DecodeFallback::None);

	REQUIRE(backend.toggleRunning());
	manager.finishWrites();
}
