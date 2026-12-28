// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "../core/AllocationCounter.hpp"
#include "LogCounter.hpp"
#include "ObsFixture.hpp"
#include "ProgramScenes.hpp"
#include "TestPattern.hpp"
#include "UiTasks.hpp"

#include "obs/AirComposition.hpp"
#include "obs/AirEvents.hpp"
#include "obs/CaptureManager.hpp"
#include "obs/ProgramMuter.hpp"
#include "obs/ReplaySource.hpp"
#include "obs/SequencePlayer.hpp"
#include "obs/SettingsData.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <obs.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::BufferSettings;
using tapeloop::KeptSource;
using tapeloop::ProgramMuteMode;
using tapeloop::obs::AirEvent;
using tapeloop::obs::CaptureManager;
using tapeloop::obs::kAirChannel;
using tapeloop::obs::kMutedKey;
using tapeloop::obs::ProgramMuter;
using tapeloop::obs::SequencePlayer;
using tapeloop::test::AllocationCounter;
using tapeloop::test::AllocationFailure;
using tapeloop::test::kToneId;
using tapeloop::test::LogCounter;
using tapeloop::test::ObsFixture;
using tapeloop::test::OnChannel;
using tapeloop::test::plainTransition;
using tapeloop::test::Scene;
using tapeloop::test::silence;
using tapeloop::test::UiTasks;
using tapeloop::test::waitFor;
using tapeloop::test::WalkWatch;

namespace {

using Names = std::vector<std::string>;

// OBS says which sources went live or off air on the frame after, as it looks at each. All of
// them have been looked at since the call once the second frame from it begins.
void waitForFrame()
{
	std::atomic<int> begun{0};
	const auto begins = [](void *param, float) noexcept {
		++*static_cast<std::atomic<int> *>(param);
	};
	obs_add_tick_callback(begins, &begun);
	const bool seen = waitFor([&] { return begun >= 2; }, 10s);
	obs_remove_tick_callback(begins, &begun);
	CHECK(seen);
}

// The UI thread, which runs what waits for it before it goes.
class UiThread {
public:
	UiThread() = default;
	~UiThread() { runPasses(); }

	UiThread(const UiThread &) = delete;
	UiThread &operator=(const UiThread &) = delete;
	UiThread(UiThread &&) = delete;
	UiThread &operator=(UiThread &&) = delete;

	// How many passes the changes so far have asked for.
	static size_t pendingPasses()
	{
		waitForFrame();
		obs_wait_for_destroy_queue();
		return UiTasks::pending();
	}
	static void runPasses()
	{
		waitForFrame();
		obs_wait_for_destroy_queue();
		UiTasks::run();
	}

private:
	UiTasks tasks_;
};

// A match on air: a camera in the program's scene, a guest in one nested in it, the sound
// of the desktop on a channel of its own, and the replay.
struct Match {
	const Scene scene{"Match"};
	const Scene nested{"Nested"};
	OBSSourceAutoRelease camera;
	const OBSSourceAutoRelease guest = silence("Guest");
	const OBSSourceAutoRelease desktop = silence("Desktop");
	const OBSSourceAutoRelease replay = silence("Replay");
	const OnChannel program{0, scene.source()};
	const OnChannel globalDevice{3, desktop};
	const OnChannel air{kAirChannel, replay};

	explicit Match(OBSSourceAutoRelease onCamera = silence("Camera")) : camera(std::move(onCamera))
	{
		scene.add(camera);
		nested.add(guest);
		scene.add(nested.source());
		// A muter that starts right away would hear that they went live.
		waitForFrame();
	}
};

// The channel of a device that the user turns on in the settings of OBS.
constexpr uint32_t kOtherDevice = 5;

// Has the program show its scene through a transition, as the frontend does.
void showThrough(obs_source_t *transition, const Scene &scene)
{
	obs_transition_set(transition, scene.source());
	obs_set_output_source(0, transition);
}

// Until it is off air, where the audio thread takes a source that has sound.
void hide(obs_sceneitem_t *item)
{
	obs_sceneitem_set_visible(item, false);
	const obs_source_t *source = obs_sceneitem_get_source(item);
	REQUIRE(waitFor([&] { return !obs_source_active(source); }, 10s));
	waitForFrame();
}

// Starts one that is not over before the test is.
void goTo(const Scene &scene, obs_source_t *transition)
{
	CHECK(obs_transition_start(transition, OBS_TRANSITION_MODE_AUTO, 3600000, scene.source()));
}

// Every source of the scene collection that OBS shows as muted.
Names muted()
{
	Names names;
	obs_enum_sources(
		[](void *param, obs_source_t *source) {
			if (obs_source_muted(source)) {
				static_cast<Names *>(param)->emplace_back(obs_source_get_name(source));
			}
			return true;
		},
		&names);
	std::sort(names.begin(), names.end());
	return names;
}

// What someone does here or on a thread of their own, as a script does.
void doOn(bool anotherThread, const std::function<void()> &change)
{
	if (anotherThread) {
		std::thread(change).join();
	} else {
		change();
	}
}

// Answers a change of a source's mute to a given value, the first time.
class Answer {
public:
	Answer(obs_source_t *source, bool to, std::function<void()> answer) : to_(to), answer_(std::move(answer))
	{
		signal_.Connect(obs_source_get_signal_handler(source), "mute", heard, this);
	}

private:
	static void heard(void *param, calldata_t *data) noexcept
	{
		auto &self = *static_cast<Answer *>(param);
		if (calldata_bool(data, "muted") == self.to_ && self.answer_) {
			std::exchange(self.answer_, nullptr)();
		}
	}

	bool to_;
	std::function<void()> answer_;
	OBSSignal signal_;
};

KeptSource toKeep(obs_source_t *source)
{
	return {.uuid = obs_source_get_uuid(source), .name = obs_source_get_name(source)};
}

// A private copy of the scene and of what is in it, as studio mode shows.
OBSSceneAutoRelease copyOf(const Scene &scene)
{
	return obs_scene_duplicate(obs_scene_from_source(scene.source()), obs_source_get_name(scene.source()),
				   OBS_SCENE_DUP_PRIVATE_COPY);
}

// Listens to what the program mixes.
class ProgramSound {
public:
	ProgramSound() { obs_add_raw_audio_callback(0, nullptr, mixed, this); }
	~ProgramSound() { obs_remove_raw_audio_callback(0, mixed, this); }

	ProgramSound(const ProgramSound &) = delete;
	ProgramSound &operator=(const ProgramSound &) = delete;
	ProgramSound(ProgramSound &&) = delete;
	ProgramSound &operator=(ProgramSound &&) = delete;

	// Whether that is what it comes to once what was done so far has reached the mix.
	bool settles(bool heard) const
	{
		const int before = blocks_;
		REQUIRE(waitFor([&] { return blocks_ >= before + 20; }, 30s));
		// Later on a machine under load, for which OBS holds more sound back.
		return waitFor([&] { return heard ? run_ >= 10 : run_ <= -10; }, 5s);
	}

private:
	static void mixed(void *param, size_t, audio_data *data) noexcept
	{
		auto &sound = *static_cast<ProgramSound *>(param);
		const auto *samples = reinterpret_cast<const float *>(data->data[0]);
		const bool loud = std::any_of(samples, samples + data->frames,
					      [](float sample) { return std::fabs(sample) > 0.01f; });
		const int run = sound.run_;
		sound.run_ = loud ? std::max(run, 0) + 1 : std::min(run, 0) - 1;
		++sound.blocks_;
	}

	std::atomic<int> blocks_{0};
	// How many blocks in a row have had sound, or how many less than none have been silent.
	std::atomic<int> run_{0};
};

// Removes the source from OBS and returns what undoing that needs.
OBSDataAutoRelease removeSource(OBSSourceAutoRelease &source)
{
	OBSDataAutoRelease saved = obs_save_source(source);
	const OBSWeakSourceAutoRelease removed = obs_source_get_weak_source(source);
	obs_source_remove(source);
	source = nullptr;
	REQUIRE(waitFor([&] { return obs_weak_source_expired(removed); }, 10s));
	obs_wait_for_destroy_queue();
	return saved;
}

obs_hotkey_id hotkeyOf(obs_source_t *source, const char *name)
{
	struct Wanted {
		obs_source_t *source;
		std::string name;
		obs_hotkey_id id = OBS_INVALID_HOTKEY_ID;
	} wanted{source, name};
	obs_enum_hotkeys(
		[](void *param, obs_hotkey_id id, obs_hotkey_t *hotkey) {
			auto &looked = *static_cast<Wanted *>(param);
			if (obs_hotkey_get_registerer_type(hotkey) != OBS_HOTKEY_REGISTERER_SOURCE ||
			    looked.name != obs_hotkey_get_name(hotkey) ||
			    !obs_weak_source_references_source(
				    static_cast<obs_weak_source_t *>(obs_hotkey_get_registerer(hotkey)),
				    looked.source)) {
				return true;
			}
			looked.id = id;
			return false;
		},
		&wanted);
	REQUIRE(wanted.id != OBS_INVALID_HOTKEY_ID);
	return wanted.id;
}

// A scene collection in its file. OBS writes the sources first and then has the rest
// written, and reads them in the same order.
class CollectionFile {
public:
	void save(const std::function<void(obs_data_t *)> &saveRest)
	{
		sources_.clear();
		obs_enum_sources(
			[](void *param, obs_source_t *source) {
				// What the plugin has on air is private, and no file has it.
				if (std::string_view(obs_source_get_name(source)) != "Replay") {
					static_cast<std::vector<OBSDataAutoRelease> *>(param)->emplace_back(
						obs_save_source(source));
				}
				return true;
			},
			&sources_);
		saveRest(data_);
	}
	void save(ProgramMuter &muter)
	{
		save([&](obs_data_t *data) { muter.save(data); });
	}

	// The sources of the file, once those of before are gone. A duplicate has the names
	// and new UUIDs.
	std::vector<OBSSourceAutoRelease> open(bool asDuplicate = false)
	{
		obs_wait_for_destroy_queue();
		std::vector<OBSSourceAutoRelease> sources;
		for (const OBSDataAutoRelease &source : sources_) {
			if (asDuplicate) {
				obs_data_erase(source, "uuid");
			}
			sources.emplace_back(obs_load_source(source));
		}
		data_ = obs_data_create_from_json(obs_data_get_json(data_));
		return sources;
	}

	// What the load has from the file, which is also what OBS hands to the saves after it.
	obs_data_t *data() const { return data_; }
	void edit(const std::string &json)
	{
		data_ = obs_data_create_from_json(json.c_str());
		REQUIRE(data_);
	}

private:
	std::vector<OBSDataAutoRelease> sources_;
	OBSDataAutoRelease data_ = obs_data_create();
};

// The names in the journal that the data has.
Names journalIn(obs_data_t *data)
{
	const OBSDataArrayAutoRelease journal = obs_data_get_array(data, kMutedKey);
	if (!journal) {
		return {"no journal"};
	}
	Names names;
	for (size_t i = 0; i < obs_data_array_count(journal); ++i) {
		const OBSDataAutoRelease entry = obs_data_array_item(journal, i);
		names.emplace_back(obs_data_get_string(entry, "name"));
	}
	std::sort(names.begin(), names.end());
	return names;
}

// The file of a match that OBS saved with a replay on air, before a crash. The music was
// muted by the user, and the rest for the replay.
CollectionFile crashOnAir()
{
	const Match match;
	const OBSSourceAutoRelease music = silence("Music");
	match.scene.add(music);
	obs_source_set_muted(music, true);
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	CollectionFile file;
	file.save(muter);
	return file;
}

const Names kLeftByCrash{"Camera", "Desktop", "Guest", "Music"};

obs_source_t *named(const std::vector<OBSSourceAutoRelease> &sources, const std::string &name)
{
	const auto found = std::find_if(sources.begin(), sources.end(), [&](const OBSSourceAutoRelease &source) {
		return name == obs_source_get_name(source);
	});
	REQUIRE(found != sources.end());
	return *found;
}

// Loads the collection with no memory for the journal.
void loadWithoutMemory(ProgramMuter &muter, obs_data_t *data, size_t skip = 0)
{
	const AllocationFailure failure(skip);
	muter.load(data);
}

class OfflineHost final : public tapeloop::obs::CaptureHost {
public:
	bool streamingActive() const override { return false; }
	bool recordingActive() const override { return false; }
	void requestSave() override {}
	std::string recordingFolder() const override { return {}; }
	std::string sceneCollectionName() const override { return "Liga"; }
	void buffersStopped() override {}
	uint64_t replayPlaying() const override { return 0; }
};

// What the plugin has in OBS, but for the frontend.
struct Plugin {
	Plugin() { sequence.setMuter(&muter); }

	OfflineHost host;
	CaptureManager manager{host};
	ProgramMuter muter{kAirChannel, [] {},
			   [this] {
				   return manager.settings().keptDuringReplay();
			   }};
	SequencePlayer sequence{manager.library(), manager.store()};

	void load(obs_data_t *data) { loadCollection(data, sequence, manager, muter); }
	void save(CollectionFile &file)
	{
		file.save([&](obs_data_t *data) { saveCollection(data, manager, muter); });
	}
	void answer(AirEvent event) { handleAirEvent(event, sequence, manager, muter); }
	void poll() { pollReplays(sequence, manager, muter); }
};

} // namespace

TEST_CASE_METHOD(ObsFixture, "a replay with sound mutes the program and gives it back", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	const OBSSourceAutoRelease music = silence("Music");
	const OBSSourceAutoRelease monitor = silence("Monitor");
	const OBSSourceAutoRelease offAir = silence("Off air");
	match.scene.add(music);
	match.scene.add(monitor);
	obs_source_set_muted(music, true);
	obs_source_set_monitoring_type(monitor, OBS_MONITORING_TYPE_MONITOR_ONLY);
	const LogCounter mutedLines("Muted %s");
	const LogCounter unmutedLines("Unmuted %s");
	ProgramMuter muter(kAirChannel, [] {});

	muter.start();
	CHECK(muted() == Names{"Camera", "Desktop", "Guest", "Music"});
	CHECK(mutedLines.lines == 1);
	CHECK(mutedLines.lastLine() == "[tapeloop] Muted 'Camera', 'Guest', 'Desktop'");
	muter.poll();
	muter.poll();
	CHECK(muted() == Names{"Camera", "Desktop", "Guest", "Music"});
	CHECK(mutedLines.lines == 1);
	CHECK(unmutedLines.lines == 0);

	// Nothing of it is in the collection's file.
	muter.restore();
	CHECK(muted() == Names{"Music"});
	CHECK(unmutedLines.lines == 1);
	CHECK(unmutedLines.lastHolds("'Camera'"));
	CHECK(unmutedLines.lastHolds("'Guest'"));
	CHECK(unmutedLines.lastHolds("'Desktop'"));

	muter.restore();
	muter.poll();
	CHECK(muted() == Names{"Music"});
	CHECK(mutedLines.lines == 1);
	CHECK(unmutedLines.lines == 1);
	// None of it was taken for a change of the user's.
	CHECK(UiThread::pendingPasses() == 0);
}

TEST_CASE_METHOD(ObsFixture, "a silent replay leaves the program alone", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	ProgramMuter muter(kAirChannel, [] {});
	size_t allocations = 0;
	{
		const AllocationCounter counter;
		muter.walkAgain();
		muter.poll();
		muter.restore();
		allocations = counter.count();
	}
	CHECK(allocations == 0);
	CHECK(muted() == Names{});
	obs_source_set_muted(match.camera, true);
	CHECK(UiThread::pendingPasses() == 0);
}

TEST_CASE_METHOD(ObsFixture, "what goes live during a replay with sound is muted too", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	const OBSSourceAutoRelease late = silence("Late");
	const LogCounter mutedLines("Muted %s");
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	match.scene.add(late);
	CHECK(muted() == Names{"Camera", "Desktop", "Guest"});
	SECTION("at the next poll")
	{
		muter.poll();
	}
	SECTION("when someone says so")
	{
		muter.walkAgain();
	}
	CHECK(muted() == Names{"Camera", "Desktop", "Guest", "Late"});
	CHECK(mutedLines.lines == 2);
	CHECK(mutedLines.lastLine() == "[tapeloop] Muted 'Late'");
	muter.restore();
	CHECK(muted() == Names{});

	const OBSSourceAutoRelease later = silence("Later");
	match.scene.add(later);
	size_t allocations = 0;
	{
		const AllocationCounter counter;
		muter.poll();
		allocations = counter.count();
	}
	CHECK(allocations == 0);
	muter.walkAgain();
	CHECK(muted() == Names{});
}

TEST_CASE_METHOD(ObsFixture, "what is added or shown during a replay with sound is muted at once", "[obs][mute]")
{
	const bool anotherThread = GENERATE(false, true);
	const bool deep = GENERATE(false, true);
	CAPTURE(anotherThread, deep);
	const UiThread ui;
	const Match match;
	const Scene &scene = deep ? match.nested : match.scene;
	const OBSSourceAutoRelease late = silence("Late");
	const OBSSourceAutoRelease hidden = silence("Hidden");
	obs_sceneitem_t *item = scene.add(hidden);
	hide(item);
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	CHECK(UiThread::pendingPasses() == 0);
	Names all{"Camera", "Desktop", "Guest"};
	REQUIRE(muted() == all);

	SECTION("added")
	{
		doOn(anotherThread, [&] { scene.add(late); });
		all.emplace_back("Late");
	}
	SECTION("shown")
	{
		doOn(anotherThread, [&] { obs_sceneitem_set_visible(item, true); });
		all.emplace_back("Hidden");
	}
	SECTION("added once the preview shows it")
	{
		obs_source_inc_showing(late);
		CHECK(UiThread::pendingPasses() == 0);
		doOn(anotherThread, [&] { scene.add(late); });
		obs_source_dec_showing(late);
		all.emplace_back("Late");
	}
	CHECK(UiThread::pendingPasses() == 1);
	UiThread::runPasses();
	CHECK(muted() == all);
	CHECK(UiThread::pendingPasses() == 0);
	muter.restore();
	CHECK(muted() == Names{});
}

TEST_CASE_METHOD(ObsFixture, "what a transition brings during a replay with sound is muted as it starts", "[obs][mute]")
{
	const bool anotherThread = GENERATE(false, true);
	CAPTURE(anotherThread);
	const UiThread ui;
	const Match match;
	const Scene interval("Interval");
	const OBSSourceAutoRelease music = silence("Music");
	interval.add(music);
	const Scene studio("Studio");
	const OBSSourceAutoRelease commentator = silence("Commentator");
	studio.add(commentator);
	const OBSSourceAutoRelease users = plainTransition("User's");
	showThrough(users, match.scene);
	const OBSSourceAutoRelease scenesOwn = plainTransition("Scene's own");
	const LogCounter mutedLines("Muted %s");
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	REQUIRE(muted() == Names{"Camera", "Desktop", "Guest"});

	obs_source_t *running = nullptr;
	SECTION("the transition that the program has")
	{
		running = users;
		doOn(anotherThread, [&] { goTo(interval, users); });
	}
	SECTION("one that takes its place for a scene of its own")
	{
		running = scenesOwn;
		doOn(anotherThread, [&] {
			showThrough(scenesOwn, match.scene);
			goTo(interval, scenesOwn);
		});
	}
	CHECK(UiThread::pendingPasses() == 1);
	UiThread::runPasses();
	CHECK(muted() == Names{"Camera", "Desktop", "Guest", "Music"});

	doOn(anotherThread, [&] { goTo(studio, running); });
	CHECK(UiThread::pendingPasses() == 1);
	UiThread::runPasses();
	CHECK(muted() == Names{"Camera", "Commentator", "Desktop", "Guest", "Music"});
	CHECK(obs_transition_get_time(running) < 0.5f);
	muter.poll();
	muter.poll();
	CHECK(UiThread::pendingPasses() == 0);
	CHECK(mutedLines.lines == 3);

	muter.restore();
	CHECK(muted() == Names{});
}

// The copies that studio mode shows are private.
TEST_CASE_METHOD(ObsFixture, "a private copy that a transition brings is muted as it starts", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	const Scene interval("Interval");
	const OBSSourceAutoRelease music = silence("Music");
	interval.add(music);
	const OBSSceneAutoRelease copy = copyOf(interval);
	obs_source_t *musicsCopy = obs_sceneitem_get_source(obs_scene_find_source(copy, "Music"));
	REQUIRE(musicsCopy != music.Get());
	const OBSSourceAutoRelease users = plainTransition("User's");
	showThrough(users, match.scene);
	waitForFrame();
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	obs_transition_start(users, OBS_TRANSITION_MODE_AUTO, 3600000, obs_scene_get_source(copy));
	CHECK(UiThread::pendingPasses() == 1);
	UiThread::runPasses();
	CHECK(obs_source_muted(musicsCopy));
	CHECK_FALSE(obs_source_muted(music));
	muter.restore();
	CHECK_FALSE(obs_source_muted(musicsCopy));
	CHECK(muted() == Names{});
}

TEST_CASE_METHOD(ObsFixture, "what comes on a channel of its own during a replay with sound is muted", "[obs][mute]")
{
	const bool anotherThread = GENERATE(false, true);
	CAPTURE(anotherThread);
	const UiThread ui;
	const Match match;
	const OBSSourceAutoRelease microphone = silence("Microphone");
	const OBSSourceAutoRelease before = silence("Before");
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	doOn(anotherThread, [&] {
		obs_set_output_source(kOtherDevice, before);
		obs_set_output_source(kOtherDevice, microphone);
	});
	const OnChannel other(kOtherDevice, microphone);
	CHECK(UiThread::pendingPasses() == 1);
	UiThread::runPasses();
	CHECK(muted() == Names{"Camera", "Desktop", "Guest", "Microphone"});

	// The replay changes its own at each of its parts, all of them private.
	const OBSSourceAutoRelease outro = obs_source_create_private(kToneId, "Outro", nullptr);
	doOn(anotherThread, [&] { obs_set_output_source(kAirChannel, outro); });
	CHECK(UiThread::pendingPasses() == 0);
	muter.poll();
	CHECK_FALSE(obs_source_muted(outro));
	muter.restore();
	CHECK(muted() == Names{});
}

TEST_CASE_METHOD(ObsFixture, "what goes live as the program is looked at is muted too", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	// OBS does not say when a private source goes live, only that the channel changed.
	const bool isPrivate = GENERATE(false, true);
	CAPTURE(isPrivate);
	const OBSSourceAutoRelease microphone = isPrivate ? OBSSourceAutoRelease(obs_source_create_private(
								    tapeloop::test::kSilenceId, "Microphone", nullptr))
							  : silence("Microphone");
	const OBSSourceAutoRelease other = silence("Other");
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	// On a channel that the walk has been through when it comes to this one.
	bool turnOn = false;
	const WalkWatch watch(kOtherDevice + 1, [&] {
		if (std::exchange(turnOn, false)) {
			obs_set_output_source(kOtherDevice, microphone);
		}
	});
	UiThread::runPasses();
	obs_set_output_source(kOtherDevice, other);
	REQUIRE(UiThread::pendingPasses() == 1);
	turnOn = true;
	UiThread::runPasses();
	REQUIRE_FALSE(turnOn);
	// The pass it asked for may have come in time to run with the first.
	UiThread::runPasses();
	CHECK(obs_source_muted(microphone));
	CHECK(UiThread::pendingPasses() == 0);
	muter.restore();
	CHECK(muted() == Names{});
	obs_set_output_source(kOtherDevice, nullptr);
}

TEST_CASE_METHOD(ObsFixture, "OBS says what else goes live during a replay with sound", "[obs][mute]")
{
	const UiThread ui;
	tapeloop::obs::registerReplaySource({});
	const Match match;
	const OBSSourceAutoRelease late = silence("Late");
	Plugin plugin;
	int walks = 0;
	const WalkWatch watch(kOtherDevice, [&] { ++walks; });
	const AirEvent event = GENERATE(AirEvent::ProgramTransitionStopped, AirEvent::ProgramChanged);
	CAPTURE(static_cast<int>(event));
	plugin.answer(event);
	CHECK(walks == 0);

	plugin.muter.start();
	match.scene.add(late);
	REQUIRE_FALSE(obs_source_muted(late));
	plugin.answer(event);
	CHECK(muted() == Names{"Camera", "Desktop", "Guest", "Late"});
	plugin.muter.restore();
	CHECK(muted() == Names{});

	walks = 0;
	plugin.answer(event);
	CHECK(walks == 0);
	CHECK(muted() == Names{});
}

TEST_CASE_METHOD(ObsFixture, "the muter hears the program only during a replay with sound", "[obs][mute]")
{
	const UiThread ui;
	tapeloop::obs::registerReplaySource({});
	Plugin plugin;
	OBSWeakSourceAutoRelease transition;
	{
		const Match match;
		const Scene interval("Interval");
		const OBSSourceAutoRelease users = plainTransition("User's");
		transition = obs_source_get_weak_source(users);
		const OBSSourceAutoRelease music = silence("Music");
		obs_sceneitem_t *item = interval.add(music);
		showThrough(users, match.scene);
		const auto passesAfterStart = [&] {
			goTo(interval, users);
			return UiThread::pendingPasses();
		};
		// Of one that is live already.
		const auto passesAfterChange = [&] {
			const OnChannel other(kOtherDevice, match.desktop);
			return UiThread::pendingPasses();
		};
		const auto passesAfterShow = [&] {
			hide(item);
			obs_sceneitem_set_visible(item, true);
			return UiThread::pendingPasses();
		};
		CHECK(passesAfterStart() == 0);
		CHECK(passesAfterChange() == 0);
		CHECK(passesAfterShow() == 0);
		for (const bool again : {false, true}) {
			CAPTURE(again);
			plugin.muter.start();
			CHECK(passesAfterStart() == 1);
			UiThread::runPasses();
			CHECK(passesAfterChange() == 1);
			UiThread::runPasses();
			CHECK(passesAfterShow() == 1);
			UiThread::runPasses();
			if (!again) {
				plugin.muter.restore();
				CHECK(passesAfterStart() == 0);
				CHECK(passesAfterChange() == 0);
				CHECK(passesAfterShow() == 0);
			}
		}
		const bool released = GENERATE(false, true);
		CAPTURE(released);
		if (released) {
			plugin.muter.release();
		} else {
			plugin.answer(GENERATE(AirEvent::CollectionChanging, AirEvent::ScriptingShutdown,
					       AirEvent::CollectionCleanup, AirEvent::Exit));
		}
		CHECK(passesAfterStart() == 0);
		CHECK(passesAfterChange() == 0);
		CHECK(passesAfterShow() == 0);
	}
	obs_wait_for_destroy_queue();
	CHECK(obs_weak_source_expired(transition));
}

TEST_CASE_METHOD(ObsFixture, "a replay leaves alone the sources the user keeps", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	const Scene interval("Interval");
	const OBSSourceAutoRelease music = silence("Music");
	const OBSSourceAutoRelease jingle = silence("Jingle");
	interval.add(music);
	interval.add(jingle);
	const OBSSceneAutoRelease copy = copyOf(interval);
	obs_source_t *musicsCopy = obs_sceneitem_get_source(obs_scene_find_source(copy, "Music"));
	obs_source_t *jinglesCopy = obs_sceneitem_get_source(obs_scene_find_source(copy, "Jingle"));
	REQUIRE(musicsCopy != music.Get());
	const OBSSourceAutoRelease users = plainTransition("User's");
	showThrough(users, match.scene);
	waitForFrame();
	std::vector<KeptSource> kept{toKeep(match.guest), toKeep(music)};
	SECTION("told by their UUIDs") {}
	SECTION("told by their names, whether they are on the program or not")
	{
		kept[0].uuid = "gone";
		kept[1].uuid = "gone too";
	}
	ProgramMuter muter(kAirChannel, [] {}, [&] { return kept; });
	muter.start();
	CHECK(muted() == Names{"Camera", "Desktop"});

	const OBSSourceAutoRelease late = silence("Late");
	match.scene.add(late);
	match.scene.add(music);
	UiThread::runPasses();
	CHECK(muted() == Names{"Camera", "Desktop", "Late"});

	CHECK(obs_transition_start(users, OBS_TRANSITION_MODE_AUTO, 3600000, obs_scene_get_source(copy)));
	UiThread::runPasses();
	CHECK_FALSE(obs_source_muted(musicsCopy));
	CHECK(obs_source_muted(jinglesCopy));
	CHECK(muted() == Names{"Camera", "Desktop", "Late"});
	muter.restore();
	CHECK_FALSE(obs_source_muted(jinglesCopy));
	CHECK(muted() == Names{});
}

TEST_CASE_METHOD(ObsFixture, "what to leave alone is asked once for each replay on air", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	std::vector<KeptSource> kept{toKeep(match.camera)};
	int asked = 0;
	ProgramMuter muter(
		kAirChannel, [] {},
		[&] {
			++asked;
			return kept;
		});
	SECTION("whatever is changed while it is on air")
	{
		muter.start();
		CHECK(muted() == Names{"Desktop", "Guest"});
		kept = {toKeep(match.guest)};
		muter.poll();
		muter.programChanged();
		muter.start();
		CHECK(muted() == Names{"Desktop", "Guest"});
		CHECK(asked == 1);
		muter.restore();
	}
	SECTION("even one given back as it starts")
	{
		const Answer answer(match.desktop, true, [&] { muter.restore(); });
		muter.start();
		CHECK(muted() == Names{});
		CHECK(asked == 1);
		kept = {toKeep(match.guest)};
	}
	SECTION("in another scene collection too")
	{
		muter.start();
		muter.restore();
		muter.start();
		CHECK(asked == 2);
		// Without the way back, as when OBS changes the collection on air.
		muter.release();
		for (obs_source_t *source : {match.desktop.Get(), match.guest.Get()}) {
			obs_source_set_muted(source, false);
		}
		asked = 1;
		kept = {toKeep(match.guest)};
	}
	muter.start();
	CHECK(muted() == Names{"Camera", "Desktop"});
	CHECK(asked == 2);
	muter.restore();
	CHECK(muted() == Names{});
}

TEST_CASE_METHOD(ObsFixture, "a replay mutes nothing until it knows what to leave alone", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	bool fails = true;
	ProgramMuter muter(
		kAirChannel, [] {},
		[&] {
			if (fails) {
				throw std::bad_alloc();
			}
			return std::vector<KeptSource>{toKeep(match.camera)};
		});
	muter.start();
	muter.poll();
	CHECK(muted() == Names{});
	SECTION("and then mutes the rest")
	{
		fails = false;
		muter.poll();
		CHECK(muted() == Names{"Desktop", "Guest"});
		muter.restore();
	}
	SECTION("and not once it is over")
	{
		muter.restore();
		fails = false;
		muter.poll();
	}
	CHECK(muted() == Names{});
}

TEST_CASE_METHOD(ObsFixture, "a copy made during the replay is given back too", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	// As studio mode does, which copies the mute as well.
	const OBSSourceAutoRelease copy = obs_source_duplicate(match.camera, "Camera", true);
	REQUIRE(obs_source_muted(copy));
	SECTION("put on the program before the way back")
	{
		match.scene.add(copy);
		muter.restore();
	}
	SECTION("put on the program after it")
	{
		muter.restore();
		match.scene.add(copy);
		CHECK(obs_source_muted(copy));
		muter.walkAgain();
	}
	CHECK_FALSE(obs_source_muted(copy));
	CHECK(muted() == Names{});
}

TEST_CASE_METHOD(ObsFixture, "a copy of a source the user muted before removing it stays muted", "[obs][mute]")
{
	const UiThread ui;
	Match match;
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	obs_source_set_muted(match.camera, false);
	obs_source_set_muted(match.camera, true);
	muter.poll();
	const OBSSourceAutoRelease copy = obs_source_duplicate(match.camera, "Camera", true);
	REQUIRE(obs_source_muted(copy));
	removeSource(match.camera);
	match.scene.add(copy);
	muter.poll();
	muter.restore();
	CHECK(obs_source_muted(copy));
}

TEST_CASE_METHOD(ObsFixture, "what the user does to a mute on air stays theirs", "[obs][mute]")
{
	const bool scripted = GENERATE(false, true);
	const bool passesRun = GENERATE(false, true);
	const bool startedAgain = GENERATE(false, true);
	CAPTURE(scripted, passesRun, startedAgain);
	const UiThread ui;
	const Match match;
	const OBSSourceAutoRelease monitor = silence("Monitor");
	match.scene.add(monitor);
	obs_source_set_monitoring_type(monitor, OBS_MONITORING_TYPE_MONITOR_ONLY);
	waitForFrame();
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	REQUIRE(muted() == Names{"Camera", "Desktop", "Guest"});

	doOn(scripted, [&] {
		// Opens one, mutes another, which it is already, and opens and mutes the last.
		obs_source_set_muted(match.guest, false);
		obs_source_set_muted(match.desktop, true);
		obs_source_set_muted(match.camera, false);
		obs_source_set_muted(match.camera, true);
		// This one ends as it was.
		obs_source_set_muted(monitor, true);
		obs_source_set_muted(monitor, false);
	});
	// However many the changes.
	CHECK(UiThread::pendingPasses() == 1);
	if (passesRun) {
		UiThread::runPasses();
	}
	obs_source_set_monitoring_type(monitor, OBS_MONITORING_TYPE_NONE);
	if (startedAgain) {
		muter.start();
	} else {
		muter.poll();
	}
	CHECK(muted() == Names{"Camera", "Desktop"});
	muter.restore();
	CHECK(muted() == Names{"Camera", "Desktop"});

	// The next airing starts anew.
	muter.start();
	CHECK(muted() == Names{"Camera", "Desktop", "Guest", "Monitor"});
	muter.restore();
	CHECK(muted() == Names{"Camera", "Desktop"});

	UiThread::runPasses();
	obs_source_set_muted(match.camera, false);
	CHECK(UiThread::pendingPasses() == 1);
}

TEST_CASE_METHOD(ObsFixture, "a mute set on another thread while the program is given back stays", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	const LogCounter mutedLines("Muted %s");
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();

	// The user opens the camera, and while OBS signals that a script mutes it, whose signal
	// waits for this one. Before that comes, the program is given back over the script's.
	std::thread script;
	bool mutedByScript = false;
	const Answer answer(match.camera, false, [&] {
		script = std::thread([&] { obs_source_set_muted(match.camera, true); });
		mutedByScript = waitFor([&] { return obs_source_muted(match.camera); }, 10s);
		muter.restore();
	});
	obs_source_set_muted(match.camera, false);
	REQUIRE(script.joinable());
	script.join();
	REQUIRE(mutedByScript);
	REQUIRE(muted() == Names{});

	SECTION("once the UI thread hears of it")
	{
		UiThread::runPasses();
	}
	SECTION("and calls back on hearing of that")
	{
		const Answer again(match.camera, true, [&] {
			muter.poll();
			muter.restore();
		});
		UiThread::runPasses();
	}
	SECTION("at the next poll")
	{
		muter.poll();
	}
	SECTION("when the scene collection goes")
	{
		muter.release();
	}
	CHECK(muted() == Names{"Camera"});
	CHECK(mutedLines.lines == 2);
	CHECK(mutedLines.lastLine() == "[tapeloop] Muted 'Camera'");
	muter.poll();
	muter.restore();
	UiThread::runPasses();
	CHECK(muted() == Names{"Camera"});
}

// OBS holds the lock of a signal while it calls who listens to it, and connecting and
// disconnecting wait for it.
TEST_CASE_METHOD(ObsFixture, "the muter never blocks a thread whose signal it waits for", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	const OBSSourceAutoRelease late = silence("Late");
	ProgramMuter muter(kAirChannel, [] {});
	std::atomic<bool> signaling{false};
	const auto takeAWhile = [&] {
		signaling = true;
		// Enough for the UI thread to come to wait for the signal.
		std::this_thread::sleep_for(100ms);
	};
	std::thread script;
	const auto setMeanwhile = [&](bool mute) {
		script = std::thread([&late, mute] { obs_source_set_muted(late, mute); });
		CHECK(waitFor([&] { return signaling.load(); }, 10s));
	};

	SECTION("as it begins to listen")
	{
		muter.start();
		match.scene.add(late);
		const Answer answer(late, true, [&] {
			takeAWhile();
			// One that the muter listens to already.
			obs_source_set_muted(match.camera, true);
		});
		setMeanwhile(true);
		muter.poll();
		script.join();
		muter.restore();
		CHECK(muted() == Names{"Camera", "Late"});
	}
	SECTION("as it lets go of a source that was removed")
	{
		match.scene.add(late);
		const Answer answer(late, false, takeAWhile);
		muter.start();
		setMeanwhile(false);
		obs_source_remove(late);
		muter.poll();
		script.join();
		CHECK(muted() == Names{"Camera", "Desktop", "Guest"});
	}
	SECTION("as it lets go of the scene collection")
	{
		match.scene.add(late);
		const Answer answer(late, false, takeAWhile);
		muter.start();
		setMeanwhile(false);
		muter.release();
		script.join();
		CHECK(muted() == Names{"Camera", "Desktop", "Guest"});
	}
}

TEST_CASE_METHOD(ObsFixture, "looking at the program again waits for no signal it hears", "[obs][mute]")
{
	const bool ofTransition = GENERATE(false, true);
	CAPTURE(ofTransition);
	const UiThread ui;
	const Match match;
	const Scene interval("Interval");
	const OBSSourceAutoRelease users = plainTransition("User's");
	showThrough(users, match.scene);
	waitForFrame();
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();

	// As a script does that has the UI thread do something and waits for it.
	struct Script {
		std::atomic<bool> signaling{false};
		std::atomic<bool> looked{false};
		std::atomic<bool> gaveUp{false};
	} script;
	const OBSSignal waits(
		obs_source_get_signal_handler(ofTransition ? users : match.camera),
		ofTransition ? "transition_start" : "mute",
		[](void *param, calldata_t *) noexcept {
			auto &waiting = *static_cast<Script *>(param);
			waiting.signaling = true;
			waiting.gaveUp = !waitFor([&] { return waiting.looked.load(); }, 10s);
		},
		&script);
	std::thread thread([&] {
		if (ofTransition) {
			goTo(interval, users);
		} else {
			obs_source_set_muted(match.camera, false);
		}
	});
	CHECK(waitFor([&] { return script.signaling.load(); }, 10s));
	muter.poll();
	script.looked = true;
	thread.join();
	CHECK_FALSE(script.gaveUp);
	muter.restore();
	CHECK(muted() == Names{});
}

// The same of what OBS signals of the program, for which it can hold the lock of the
// channels too.
TEST_CASE_METHOD(ObsFixture, "the muter never blocks a thread that changes the program", "[obs][mute]")
{
	const std::string change = GENERATE("channel_change", "transition_start", "source_activate");
	CAPTURE(change);
	const bool byTransition = change == "transition_start";
	const UiThread ui;
	const Match match;
	const Scene interval("Interval");
	const OBSSourceAutoRelease music = silence("Music");
	interval.add(music);
	const OBSSourceAutoRelease users = plainTransition("User's");
	showThrough(users, match.scene);
	const OBSSourceAutoRelease microphone = silence("Microphone");
	waitForFrame();
	ProgramMuter muter(kAirChannel, [] {});

	// Listens before the muter does, which is told once this returns.
	std::atomic<bool> signaling{false};
	const OBSSignal slow(
		byTransition ? obs_source_get_signal_handler(users) : obs_get_signal_handler(), change.c_str(),
		[](void *param, calldata_t *) noexcept {
			if (!static_cast<std::atomic<bool> *>(param)->exchange(true)) {
				// Enough for the UI thread to come to wait for the signal.
				std::this_thread::sleep_for(100ms);
			}
		},
		&signaling);
	std::thread script;
	const auto changeMeanwhile = [&] {
		script = std::thread([&] {
			if (byTransition) {
				goTo(interval, users);
			} else if (change == "channel_change") {
				obs_set_output_source(kOtherDevice, microphone);
			} else {
				match.scene.add(microphone);
			}
		});
		CHECK(waitFor([&] { return signaling.load(); }, 10s));
	};
	const std::string brought = byTransition ? "Music" : "Microphone";

	SECTION("as it begins to listen")
	{
		changeMeanwhile();
		muter.start();
		script.join();
		UiThread::runPasses();
		CHECK(muted() == Names{"Camera", "Desktop", "Guest", brought});
		muter.restore();
		CHECK(muted() == Names{});
	}
	SECTION("as it looks at the program")
	{
		muter.start();
		changeMeanwhile();
		muter.poll();
		script.join();
		UiThread::runPasses();
		CHECK(muted() == Names{"Camera", "Desktop", "Guest", brought});
		muter.restore();
		CHECK(muted() == Names{});
	}
	SECTION("as the program is given back")
	{
		muter.start();
		changeMeanwhile();
		muter.restore();
		script.join();
		UiThread::runPasses();
		CHECK(muted() == Names{});
	}
	SECTION("as it lets go of the scene collection")
	{
		muter.start();
		changeMeanwhile();
		muter.release();
		script.join();
		UiThread::runPasses();
		CHECK(muted() == Names{"Camera", "Desktop", "Guest"});
	}
	obs_set_output_source(kOtherDevice, nullptr);
}

TEST_CASE_METHOD(ObsFixture, "a change made on hearing a mute of ours stands", "[obs][mute]")
{
	const bool heardFirst = GENERATE(false, true);
	CAPTURE(heardFirst);
	const UiThread ui;
	OBSSourceAutoRelease tone = obs_source_create(kToneId, "Camera", nullptr, nullptr);
	REQUIRE(tone);
	const Match match(std::move(tone));
	const ProgramSound sound;
	REQUIRE(sound.settles(true));
	ProgramMuter muter(kAirChannel, [] {});
	if (!heardFirst) {
		// The muter listens from its first airing.
		muter.start();
		muter.restore();
	}
	const auto set = [&](bool mute) {
		obs_source_set_muted(match.camera, mute);
	};

	SECTION("opened as the replay starts")
	{
		const Answer answer(match.camera, true, [&] { set(false); });
		muter.start();
		CHECK(muted() == Names{"Desktop", "Guest"});
		CHECK(sound.settles(true));
		muter.poll();
		muter.restore();
		CHECK(muted() == Names{});
	}
	SECTION("opened and muted as the replay starts")
	{
		const Answer answer(match.camera, true, [&] {
			set(false);
			set(true);
		});
		muter.start();
		CHECK(muted() == Names{"Camera", "Desktop", "Guest"});
		muter.restore();
		CHECK(muted() == Names{"Camera"});
		CHECK(sound.settles(false));
	}
	SECTION("muted as the program is given back")
	{
		muter.start();
		const Answer answer(match.camera, false, [&] { set(true); });
		muter.restore();
		CHECK(muted() == Names{"Camera"});
		CHECK(sound.settles(false));
		muter.restore();
		UiThread::runPasses();
		CHECK(muted() == Names{"Camera"});
	}
	SECTION("of another source")
	{
		const Answer answer(match.camera, true, [&] { obs_source_set_muted(match.desktop, true); });
		muter.start();
		CHECK(muted() == Names{"Camera", "Desktop", "Guest"});
		muter.restore();
		CHECK(muted() == Names{"Desktop"});
	}
}

TEST_CASE_METHOD(ObsFixture, "whoever hears a mute of ours can give the program back", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	ProgramMuter muter(kAirChannel, [] {});
	SECTION("as the replay starts")
	{
		const Answer answer(match.camera, true, [&] { muter.restore(); });
		muter.start();
		CHECK(muted() == Names{});
		muter.poll();
	}
	SECTION("and let go of the scene collection")
	{
		const Answer answer(match.camera, true, [&] {
			muter.restore();
			muter.release();
		});
		muter.start();
		CHECK(muted() == Names{});
		obs_source_set_muted(match.camera, true);
		CHECK(UiThread::pendingPasses() == 0);
		obs_source_set_muted(match.camera, false);
	}
	SECTION("and start another replay as it is given back")
	{
		muter.start();
		const Answer answer(match.camera, false, [&] { muter.start(); });
		muter.restore();
		CHECK(muted() == Names{"Camera", "Desktop", "Guest"});
		muter.poll();
		muter.restore();
	}
	CHECK(muted() == Names{});
}

TEST_CASE_METHOD(ObsFixture, "whoever hears a source given back can end the replay as it starts", "[obs][mute]")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this configuration");
	}
	const UiThread ui;
	CollectionFile file = crashOnAir();
	const std::vector<OBSSourceAutoRelease> sources = file.open();
	const Scene scene("Match");
	for (const OBSSourceAutoRelease &source : sources) {
		scene.add(source);
	}
	const OnChannel program(0, scene.source());
	const OBSSourceAutoRelease camera = obs_get_source_by_name("Camera");
	int asked = 0;
	std::vector<KeptSource> kept;
	ProgramMuter muter(
		kAirChannel, [] {},
		[&] {
			++asked;
			return kept;
		});
	loadWithoutMemory(muter, file.data());
	REQUIRE(muted() == kLeftByCrash);

	{
		// The start reads the journal that the load could not.
		const Answer answer(camera, false, [&] { muter.restore(); });
		muter.start();
	}
	CHECK(muted() == Names{"Music"});
	muter.poll();
	muter.poll();
	CHECK(muted() == Names{"Music"});

	// The next replay is another, with a list of its own.
	kept = {toKeep(camera)};
	asked = 0;
	muter.start();
	CHECK(asked == 1);
	CHECK(muted() == Names{"Desktop", "Guest", "Music"});
	muter.restore();
	CHECK(muted() == Names{"Music"});
}

TEST_CASE_METHOD(ObsFixture, "a source brought back by undo during the replay is given back", "[obs][mute]")
{
	const bool walkedWithoutIt = GENERATE(false, true);
	CAPTURE(walkedWithoutIt);
	const UiThread ui;
	Match match;
	const std::string uuid = obs_source_get_uuid(match.camera);
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();

	const auto removeAndUndo = [&] {
		const OBSDataAutoRelease saved = removeSource(match.camera);
		if (walkedWithoutIt) {
			muter.poll();
		}
		match.camera = obs_load_source(saved);
		REQUIRE(match.camera);
		REQUIRE(uuid == obs_source_get_uuid(match.camera));
		REQUIRE(obs_source_muted(match.camera));
		match.scene.add(match.camera);
	};
	SECTION("untouched")
	{
		removeAndUndo();
		muter.restore();
		CHECK(muted() == Names{});
	}
	SECTION("unless the user muted it before removing it")
	{
		obs_source_set_muted(match.camera, false);
		obs_source_set_muted(match.camera, true);
		removeAndUndo();
		muter.restore();
		CHECK(muted() == Names{"Camera"});
	}
	SECTION("unless the user mutes the one that came back")
	{
		removeAndUndo();
		muter.poll();
		UiThread::runPasses();
		obs_source_set_muted(match.camera, false);
		obs_source_set_muted(match.camera, true);
		CHECK(UiThread::pendingPasses() == 1);
		muter.restore();
		CHECK(muted() == Names{"Camera"});
	}
}

TEST_CASE_METHOD(ObsFixture, "the muter keeps no source from being destroyed", "[obs][mute]")
{
	const UiThread ui;
	Match match;
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	const std::string camera = obs_source_get_uuid(match.camera);
	SECTION("with a replay on air")
	{
		removeSource(match.camera);
	}
	SECTION("with a change waiting to be told")
	{
		obs_source_set_muted(match.camera, true);
		removeSource(match.camera);
	}
	SECTION("with the program given back")
	{
		muter.restore();
		removeSource(match.camera);
	}
	CHECK(obs_get_source_by_uuid(camera.c_str()) == nullptr);
	muter.poll();
	muter.restore();
	UiThread::runPasses();
	CHECK(muted() == Names{});
}

TEST_CASE_METHOD(ObsFixture, "a source that was removed is not given back, even if someone holds it", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	const LogCounter unmutedLines("Unmuted %s");
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	obs_source_remove(match.desktop);
	muter.restore();
	CHECK(muted() == Names{"Desktop"});
	CHECK(unmutedLines.lines == 1);
	CHECK_FALSE(unmutedLines.lastHolds("'Desktop'"));
}

TEST_CASE_METHOD(ObsFixture, "the muter forgets a scene collection it is told to release", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	obs_source_set_muted(match.camera, false);
	muter.poll();
	SECTION("given back")
	{
		muter.restore();
	}
	SECTION("still on air") {}
	UiThread::runPasses();
	muter.release();

	const Names left = muted();
	size_t allocations = 0;
	{
		const AllocationCounter counter;
		muter.poll();
		muter.walkAgain();
		muter.restore();
		allocations = counter.count();
	}
	CHECK(allocations == 0);
	CHECK(muted() == left);
	for (obs_source_t *source : {match.camera.Get(), match.guest.Get(), match.desktop.Get()}) {
		obs_source_set_muted(source, true);
		obs_source_set_muted(source, false);
	}
	CHECK(UiThread::pendingPasses() == 0);

	// What the user opened in the one before is a source like any other in the next.
	muter.start();
	CHECK(muted() == Names{"Camera", "Desktop", "Guest"});
	muter.restore();
	CHECK(muted() == Names{});
}

TEST_CASE_METHOD(ObsFixture, "a pass that comes once the muter is gone does nothing", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	auto muter = std::make_unique<ProgramMuter>(kAirChannel, [] {});
	muter->start();
	obs_source_set_muted(match.camera, false);
	REQUIRE(UiThread::pendingPasses() == 1);
	muter->restore();
	muter.reset();
	UiThread::runPasses();
	CHECK(muted() == Names{});
	obs_source_set_muted(match.camera, true);
	CHECK(UiThread::pendingPasses() == 0);
}

// OBS lets the mute hotkeys of a source go only when its destruction thread gets to it.
TEST_CASE_METHOD(ObsFixture, "a hotkey can change the mute of a source on its way out", "[obs][mute]")
{
	const UiThread ui;
	Match match;
	const obs_hotkey_id unmute = hotkeyOf(match.camera, "libobs.unmute");
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();

	std::promise<void> held;
	std::promise<void> letGo;
	struct Hold {
		std::promise<void> &held;
		std::future<void> letGo;
	} hold{held, letGo.get_future()};
	obs_queue_task(
		OBS_TASK_DESTROY,
		[](void *param) noexcept {
			auto &here = *static_cast<Hold *>(param);
			here.held.set_value();
			here.letGo.wait();
		},
		&hold, false);
	held.get_future().wait();
	const OBSWeakSourceAutoRelease camera = obs_source_get_weak_source(match.camera);
	obs_source_remove(match.camera);
	match.camera = nullptr;
	const bool gone = waitFor([&] { return obs_weak_source_expired(camera); }, 10s);

	size_t passes = 0;
	obs_hotkey_enable_callback_rerouting(true);
	SECTION("the muter still listening")
	{
		passes = 1;
		obs_hotkey_trigger_routed_callback(unmute, true);
		muter.poll();
	}
	SECTION("after a walk without it")
	{
		muter.poll();
		obs_hotkey_trigger_routed_callback(unmute, true);
	}
	SECTION("after the collection went")
	{
		muter.restore();
		muter.release();
		obs_hotkey_trigger_routed_callback(unmute, true);
	}
	obs_hotkey_enable_callback_rerouting(false);
	letGo.set_value();
	CHECK(gone);
	CHECK(UiThread::pendingPasses() == passes);
	UiThread::runPasses();
	muter.restore();
	CHECK(muted() == Names{});
}

TEST_CASE_METHOD(ObsFixture, "a lack of memory leaves nothing muted and loses no change", "[obs][mute]")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this configuration");
	}
	const UiThread ui;
	const Match match;
	const OBSSourceAutoRelease monitor = silence("Monitor");
	match.scene.add(monitor);
	const auto setMonitorOnly = [&](bool only) {
		obs_source_set_monitoring_type(monitor,
					       only ? OBS_MONITORING_TYPE_MONITOR_ONLY : OBS_MONITORING_TYPE_NONE);
	};
	std::vector<KeptSource> kept;
	// Calls it with every allocation it makes failing in turn, and gives a new muter to each.
	const auto withEachFailing = [&](const std::function<void(ProgramMuter &)> &before,
					 void (*call)(ProgramMuter &),
					 const std::function<void(ProgramMuter &)> &after) {
		for (size_t skip = 0;; ++skip) {
			CAPTURE(skip);
			ProgramMuter muter(kAirChannel, [] {}, [&] { return kept; });
			before(muter);
			bool triggered = false;
			{
				// Nothing of the test's own may allocate in here, but for the list.
				const AllocationFailure failure(skip);
				call(muter);
				triggered = failure.triggered();
			}
			after(muter);
			CHECK(muted() == Names{});
			if (!triggered) {
				CHECK(skip > 0);
				break;
			}
		}
	};

	SECTION("at the start")
	{
		withEachFailing([](ProgramMuter &) {}, [](ProgramMuter &muter) { muter.start(); },
				[](ProgramMuter &muter) {
					muter.poll();
					CHECK(muted() == Names{"Camera", "Desktop", "Guest", "Monitor"});
					muter.restore();
				});
	}
	SECTION("at the start, with a source to keep")
	{
		kept = {toKeep(match.guest)};
		withEachFailing([](ProgramMuter &) {}, [](ProgramMuter &muter) { muter.start(); },
				[&](ProgramMuter &muter) {
					CHECK_FALSE(obs_source_muted(match.guest));
					muter.poll();
					CHECK(muted() == Names{"Camera", "Desktop", "Monitor"});
					muter.restore();
				});
	}
	SECTION("on the way back")
	{
		withEachFailing([](ProgramMuter &muter) { muter.start(); },
				[](ProgramMuter &muter) { muter.restore(); }, [](ProgramMuter &) {});
	}
	SECTION("with a change waiting")
	{
		withEachFailing(
			[&](ProgramMuter &muter) {
				setMonitorOnly(true);
				muter.start();
				obs_source_set_muted(monitor, true);
				obs_source_set_muted(monitor, false);
			},
			[](ProgramMuter &muter) { muter.poll(); },
			[&](ProgramMuter &muter) {
				setMonitorOnly(false);
				muter.poll();
				// The user opened it.
				CHECK(muted() == Names{"Camera", "Desktop", "Guest"});
				muter.restore();
			});
	}
	SECTION("as the user makes a change")
	{
		ProgramMuter muter(kAirChannel, [] {});
		muter.start();
		{
			const AllocationFailure failure;
			obs_source_set_muted(match.camera, false);
			CHECK(failure.triggered());
		}
		CHECK(UiThread::pendingPasses() == 0);
		muter.poll();
		CHECK(muted() == Names{"Desktop", "Guest", "Monitor"});
		obs_source_set_muted(match.guest, false);
		CHECK(UiThread::pendingPasses() == 1);
		muter.restore();
		CHECK(muted() == Names{});
	}
}

TEST_CASE_METHOD(ObsFixture, "the program is muted and given back while other threads change it", "[obs][mute]")
{
	// The muter lets the scene collection go after each replay.
	const bool releasing = GENERATE(false, true);
	const bool lastWord = GENERATE(false, true);
	CAPTURE(releasing, lastWord);
	const UiThread ui;
	const Match match;
	const OBSSourceAutoRelease users = silence("User's");
	match.scene.add(users);
	const Scene interval("Interval");
	const OBSSourceAutoRelease transition = plainTransition("Program");
	showThrough(transition, match.scene);
	const OBSSourceAutoRelease microphone = silence("Microphone");
	ProgramMuter muter(kAirChannel, [] {});

	std::atomic<bool> stop{false};
	std::atomic<int> running{5};
	std::thread mutes([&] {
		for (bool mute = true; !stop; mute = !mute) {
			obs_source_set_muted(users, mute);
			std::this_thread::sleep_for(700us);
		}
		obs_source_set_muted(users, lastWord);
		--running;
	});
	// One that is in no scene. Renaming a source renames the hotkeys of its scene items, which OBS looks up
	// without their lock, while the graphics thread may be freeing those of the item that is passing.
	std::thread renames([&] {
		for (int round = 0; !stop; ++round) {
			obs_source_set_name(match.desktop, std::to_string(round).c_str());
			std::this_thread::sleep_for(300us);
		}
		--running;
	});
	std::thread comesAndGoes([&] {
		while (!stop) {
			const OBSSourceAutoRelease passing = obs_source_create(kToneId, "Passing", nullptr, nullptr);
			match.scene.add(passing);
			std::this_thread::sleep_for(3ms);
			obs_source_set_muted(passing, false);
			obs_source_set_muted(passing, true);
			obs_source_remove(passing);
		}
		--running;
	});

	std::thread devices([&] {
		while (!stop) {
			const OnChannel device(kOtherDevice, microphone);
			std::this_thread::sleep_for(500us);
		}
		--running;
	});
	std::thread cuts([&] {
		for (bool away = true; !stop; away = !away) {
			obs_transition_start(transition, OBS_TRANSITION_MODE_AUTO, 3600000,
					     away ? interval.source() : match.scene.source());
			std::this_thread::sleep_for(2ms);
		}
		--running;
	});

	const auto end = std::chrono::steady_clock::now() + 1s;
	int airings = 0;
	bool allMuted = true;
	while (running > 0) {
		muter.start();
		allMuted = allMuted && obs_source_muted(match.camera) && obs_source_muted(match.guest) &&
			   obs_source_muted(match.desktop);
		UiTasks::run();
		muter.poll();
		muter.walkAgain();
		muter.restore();
		UiTasks::run();
		if (releasing) {
			muter.release();
		}
		++airings;
		stop = std::chrono::steady_clock::now() > end;
	}
	mutes.join();
	renames.join();
	comesAndGoes.join();
	devices.join();
	cuts.join();
	CHECK(airings > 10);
	CHECK(allMuted);
	muter.poll();
	CHECK_FALSE(obs_source_muted(match.camera));
	CHECK_FALSE(obs_source_muted(match.guest));
	CHECK_FALSE(obs_source_muted(match.desktop));
	// One that came as the muter let go of the source has nobody to tell.
	if (!releasing) {
		CHECK(obs_source_muted(users) == lastWord);
	}
}

TEST_CASE_METHOD(ObsFixture, "what a crash left muted is given back when the collection loads", "[obs][mute]")
{
	const UiThread ui;
	CollectionFile file = crashOnAir();
	CHECK(journalIn(file.data()) == Names{"Camera", "Desktop", "Guest"});
	std::vector<OBSSourceAutoRelease> sources = file.open();
	REQUIRE(muted() == kLeftByCrash);
	const LogCounter unmutedLines("Unmuted %s");
	int saves = 0;
	{
		ProgramMuter muter(kAirChannel, [&] { ++saves; });
		muter.load(file.data());
		CHECK(muted() == Names{"Music"});
		CHECK(unmutedLines.lines == 1);
		CHECK(unmutedLines.lastHolds("'Camera'"));
		CHECK(unmutedLines.lastHolds("'Guest'"));
		CHECK(unmutedLines.lastHolds("'Desktop'"));
		CHECK_FALSE(unmutedLines.lastHolds("'Music'"));

		// OBS has saving off while it loads, so what is asked for can come to nothing.
		CHECK(saves == 0);
		muter.poll();
		CHECK(saves == 1);
		muter.poll();
		CHECK(saves == 2);
		file.save(muter);
		CHECK(journalIn(file.data()) == Names{});
		muter.poll();
		CHECK(saves == 2);
		CHECK(UiThread::pendingPasses() == 0);

		// Now it is the user who mutes the camera.
		obs_source_set_muted(named(sources, "Camera"), true);
		file.save(muter);
	}
	sources.clear();
	const std::vector<OBSSourceAutoRelease> again = file.open();
	ProgramMuter muter(kAirChannel, [&] { ++saves; });
	muter.load(file.data());
	muter.poll();
	CHECK(muted() == Names{"Camera", "Music"});
	CHECK(unmutedLines.lines == 1);
	CHECK(saves == 2);
}

TEST_CASE_METHOD(ObsFixture, "a save is asked for once the file's mutes are given back", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	int saves = 0;
	ProgramMuter muter(kAirChannel, [&] { ++saves; });
	CollectionFile file;
	muter.start();
	SECTION("only if the file has any")
	{
		muter.restore();
		muter.poll();
		CHECK(saves == 0);
	}
	SECTION("until it comes")
	{
		file.save(muter);
		muter.poll();
		CHECK(saves == 0);
		muter.restore();
		muter.restore();
		muter.poll();
		CHECK(saves == 1);
		file.save(muter);
		CHECK(journalIn(file.data()) == Names{});
		muter.poll();
		CHECK(saves == 1);
	}
	SECTION("only once for what a load found")
	{
		file.save(muter);
		muter.restore();
		muter.load(file.data());
		muter.poll();
		CHECK(saves == 1);
		file.save(muter);
		muter.start();
		muter.restore();
		muter.poll();
		CHECK(saves == 1);
	}
	SECTION("not for a collection that is gone")
	{
		file.save(muter);
		muter.restore();
		muter.release();
		muter.poll();
		CHECK(saves == 0);
	}
	SECTION("even if asking fails")
	{
		int asked = 0;
		ProgramMuter other(kAirChannel, [&] {
			++asked;
			throw std::bad_alloc();
		});
		muter.restore();
		other.start();
		file.save(other);
		other.restore();
		other.poll();
		other.poll();
		CHECK(asked == 2);
	}
}

TEST_CASE_METHOD(ObsFixture, "a change made while OBS saves is not lost in a crash", "[obs][mute]")
{
	const UiThread ui;
	CollectionFile file;
	{
		const Match match;
		ProgramMuter muter(kAirChannel, [] {});
		muter.start();
		// OBS has written the camera as muted by then.
		file.save([&](obs_data_t *data) {
			doOn(true, [&] { obs_source_set_muted(match.camera, false); });
			muter.save(data);
		});
	}
	const std::vector<OBSSourceAutoRelease> sources = file.open();
	REQUIRE(muted() == Names{"Camera", "Desktop", "Guest"});
	ProgramMuter muter(kAirChannel, [] {});
	muter.load(file.data());
	CHECK(muted() == Names{});
}

TEST_CASE_METHOD(ObsFixture, "a source the user mutes on air stays muted after a crash", "[obs][mute]")
{
	const bool anotherThread = GENERATE(false, true);
	CAPTURE(anotherThread);
	const UiThread ui;
	CollectionFile file;
	{
		const Match match;
		const OBSSourceAutoRelease late = silence("Late");
		int saves = 0;
		ProgramMuter muter(kAirChannel, [&] { ++saves; });
		const auto takeOver = [&](obs_source_t *source) {
			doOn(anotherThread, [&] {
				obs_source_set_muted(source, false);
				obs_source_set_muted(source, true);
			});
		};
		muter.start();
		SECTION("before the save")
		{
			takeOver(match.camera);
			ui.runPasses();
			file.save(muter);
		}
		SECTION("after it")
		{
			file.save(muter);
			REQUIRE(journalIn(file.data()) == Names{"Camera", "Desktop", "Guest"});
			muter.poll();
			REQUIRE(saves == 0);
			takeOver(match.camera);
			ui.runPasses();
			muter.poll();
			muter.poll();
			CHECK(saves == 2);
			file.save(muter);
		}
		SECTION("right before it, when nobody has said so yet")
		{
			takeOver(match.camera);
			file.save(muter);
			muter.poll();
			CHECK(saves == 1);
			file.save(muter);
		}
		CHECK(journalIn(file.data()) == Names{"Desktop", "Guest"});
		saves = 0;
		muter.poll();
		CHECK(saves == 0);

		// The file has it as theirs by now, or never had it as anything else.
		takeOver(match.camera);
		match.scene.add(late);
		muter.poll();
		REQUIRE(muted() == Names{"Camera", "Desktop", "Guest", "Late"});
		takeOver(late);
		muter.poll();
		CHECK(saves == 0);
	}
	const std::vector<OBSSourceAutoRelease> sources = file.open();
	ProgramMuter muter(kAirChannel, [] {});
	muter.load(file.data());
	CHECK(muted() == Names{"Camera"});
}

TEST_CASE_METHOD(ObsFixture, "a duplicated collection gives back what its original had muted", "[obs][mute]")
{
	const UiThread ui;
	CollectionFile file = crashOnAir();
	const std::vector<OBSSourceAutoRelease> sources = file.open(true);
	REQUIRE(muted() == kLeftByCrash);
	ProgramMuter muter(kAirChannel, [] {});
	muter.load(file.data());
	CHECK(muted() == Names{"Music"});
}

TEST_CASE_METHOD(ObsFixture, "a load opens nothing that the user muted", "[obs][mute]")
{
	const UiThread ui;
	CollectionFile file = crashOnAir();
	const std::vector<OBSSourceAutoRelease> sources = file.open();
	// The name of a source that still has its UUID says nothing of another.
	obs_source_set_name(named(sources, "Camera"), "Old camera");
	const OBSSourceAutoRelease camera = silence("Camera");
	obs_source_set_muted(camera, true);
	ProgramMuter muter(kAirChannel, [] {});
	muter.load(file.data());
	CHECK(muted() == Names{"Camera", "Music"});
}

TEST_CASE_METHOD(ObsFixture, "a damaged journal opens only what it names", "[obs][mute]")
{
	const UiThread ui;
	CollectionFile file = crashOnAir();
	const std::vector<OBSSourceAutoRelease> sources = file.open();
	const std::string guest = obs_source_get_uuid(named(sources, "Guest"));
	const Scene scene("Match");
	const std::string sceneUuid = obs_source_get_uuid(scene.source());
	std::string journal;
	Names left = kLeftByCrash;
	SECTION("not an array")
	{
		journal = GENERATE(R"("Camera")", "7", "true", "null", R"({"uuid": "a", "name": "Camera"})");
	}
	SECTION("nothing in it that names a source")
	{
		journal = GENERATE(R"([null, 7, true, "Camera", ["Camera"], {}])",
				   R"([{"uuid": 7, "name": ["Camera"]}, {"uuid": {}, "name": null}])",
				   R"([{"uuid": "", "name": ""}, {"UUID": "a", "Name": "Camera"}])",
				   R"([{"uuid": "a", "name": "Referee"}, {"uuid": "a"}])");
	}
	SECTION("some that does")
	{
		// The names of the desktop and the music go with the UUIDs of others, which are there.
		journal = R"([7, {"name": "Camera"}, {"uuid": 7, "name": "Camera"}, {"uuid": ")" + guest +
			  R"("}, {"uuid": ")" + guest + R"(", "name": "Desktop"}, {"uuid": ")" + sceneUuid +
			  R"(", "name": "Music"}])";
		left = {"Desktop", "Music"};
	}
	CAPTURE(journal);
	file.edit(R"({"tapeloop_muted": )" + journal + "}");
	ProgramMuter muter(kAirChannel, [] {});
	muter.load(file.data());
	muter.poll();
	CHECK(muted() == left);
	file.save(muter);
	CHECK(journalIn(file.data()) == Names{});
}

TEST_CASE_METHOD(ObsFixture, "a collection with nothing of the plugin's in it can be loaded", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	int saves = 0;
	ProgramMuter muter(kAirChannel, [&] { ++saves; });
	muter.start();
	// OBS has no data to hand over then.
	muter.load(nullptr);
	obs_source_set_muted(match.camera, false);
	muter.poll();
	CHECK(muted() == Names{"Desktop", "Guest"});
	CHECK(UiThread::pendingPasses() == 0);
	CHECK(saves == 0);
	CollectionFile file;
	file.save(muter);
	CHECK(journalIn(file.data()) == Names{});
}

TEST_CASE_METHOD(ObsFixture, "a change of collection takes no mutes from one to the other", "[obs][mute]")
{
	const UiThread ui;
	tapeloop::obs::registerReplaySource({});
	Plugin plugin;
	CollectionFile match;
	{
		const Match onAir;
		plugin.muter.start();
		plugin.save(match);
		plugin.answer(AirEvent::CollectionChanging);
		plugin.answer(AirEvent::CollectionCleanup);
	}
	obs_wait_for_destroy_queue();
	CollectionFile studio;
	{
		const OBSSourceAutoRelease camera = silence("Camera");
		obs_source_set_muted(camera, true);
		const bool isNew = GENERATE(false, true);
		CAPTURE(isNew);
		if (!isNew) {
			plugin.load(studio.data());
		}
		plugin.answer(AirEvent::CollectionChanged);
		plugin.poll();
		CHECK(muted() == Names{"Camera"});
		plugin.save(studio);
		CHECK(journalIn(studio.data()) == Names{});
		plugin.answer(AirEvent::CollectionChanging);
		plugin.answer(AirEvent::CollectionCleanup);
	}
	const std::vector<OBSSourceAutoRelease> sources = match.open();
	REQUIRE(muted() == Names{"Camera", "Desktop", "Guest"});
	plugin.load(match.data());
	plugin.answer(AirEvent::CollectionChanged);
	CHECK(muted() == Names{});
}

TEST_CASE_METHOD(ObsFixture, "the last save of a collection has the program given back", "[obs][mute]")
{
	const UiThread ui;
	tapeloop::obs::registerReplaySource({});
	Plugin plugin;
	CollectionFile match;
	{
		const Match onAir;
		plugin.muter.start();
		REQUIRE(muted() == Names{"Camera", "Desktop", "Guest"});
		plugin.answer(AirEvent::CollectionChanging);
		plugin.save(match);
		plugin.answer(AirEvent::CollectionCleanup);
	}
	CHECK(journalIn(match.data()) == Names{});
	const std::vector<OBSSourceAutoRelease> sources = match.open();
	CHECK(muted() == Names{});
}

TEST_CASE_METHOD(ObsFixture, "the settings are saved with the collection", "[obs][mute]")
{
	const UiThread ui;
	tapeloop::obs::registerReplaySource({});
	Plugin plugin;
	const tapeloop::BufferSettings before = plugin.manager.settings();
	tapeloop::BufferSettings changed = before;
	changed.startWithOutputs = !before.startWithOutputs;
	plugin.manager.setSettings(changed);
	CollectionFile file;
	plugin.save(file);

	plugin.manager.setSettings(before);
	plugin.load(file.data());
	CHECK(plugin.manager.settings().startWithOutputs == changed.startWithOutputs);
}

TEST_CASE_METHOD(ObsFixture, "a replay leaves alone what the collection's settings say", "[obs][mute]")
{
	const UiThread ui;
	tapeloop::obs::registerReplaySource({});
	Plugin plugin;
	const bool asDuplicate = GENERATE(false, true);
	const ProgramMuteMode mode = GENERATE(ProgramMuteMode::AllSources, ProgramMuteMode::AllButKept);
	CAPTURE(asDuplicate, static_cast<int>(mode));
	CollectionFile file;
	{
		const OBSSourceAutoRelease microphone = silence("Microphone");
		const OBSSourceAutoRelease desktop = silence("Desktop");
		BufferSettings settings = plugin.manager.settings();
		settings.programMute = mode;
		settings.keptSources = {toKeep(microphone)};
		plugin.manager.setSettings(settings);
		plugin.save(file);
	}
	const std::vector<OBSSourceAutoRelease> sources = file.open(asDuplicate);
	plugin.load(file.data());
	const OnChannel microphone{3, named(sources, "Microphone")};
	const OnChannel desktop{4, named(sources, "Desktop")};
	plugin.muter.start();
	CHECK(muted() == (mode == ProgramMuteMode::AllSources ? Names{"Desktop", "Microphone"} : Names{"Desktop"}));
	plugin.muter.restore();
	CHECK(muted() == Names{});
}

// Studio mode goes on showing the copy it made, and OBS can save the collection meanwhile.
TEST_CASE_METHOD(ObsFixture, "a copy from before a source to keep was renamed is left alone", "[obs][mute]")
{
	const UiThread ui;
	tapeloop::obs::registerReplaySource({});
	Plugin plugin;
	const Scene interval("Interval");
	const OBSSourceAutoRelease music = silence("Music");
	interval.add(music);
	const OBSSceneAutoRelease copy = copyOf(interval);
	obs_source_t *shown = obs_sceneitem_get_source(obs_scene_find_source(copy, "Music"));
	BufferSettings settings = plugin.manager.settings();
	settings.programMute = ProgramMuteMode::AllButKept;
	settings.keptSources = {toKeep(music)};
	plugin.manager.setSettings(settings);

	obs_source_set_name(music, "Song");
	CollectionFile file;
	plugin.save(file);
	const OnChannel program{0, obs_scene_get_source(copy)};
	plugin.muter.start();
	CHECK_FALSE(obs_source_muted(shown));
	plugin.muter.restore();
}

TEST_CASE_METHOD(ObsFixture, "a device that comes back is left alone under a new name too", "[obs][mute]")
{
	const UiThread ui;
	tapeloop::obs::registerReplaySource({});
	Plugin plugin;
	OBSSourceAutoRelease device = silence("Mic/Aux");
	BufferSettings settings = plugin.manager.settings();
	settings.programMute = ProgramMuteMode::AllButKept;
	settings.keptSources = {toKeep(device)};
	plugin.manager.setSettings(settings);
	CollectionFile file;
	plugin.save(file);

	const OBSDataAutoRelease removed = removeSource(device);
	plugin.save(file);
	device = silence("Mic/Aux");
	const OnChannel globalDevice{3, device};
	plugin.save(file);
	obs_source_set_name(device, "Commentator");
	plugin.save(file);
	const auto mutedByReplay = [&] {
		plugin.muter.start();
		Names names = muted();
		plugin.muter.restore();
		return names;
	};
	CHECK(mutedByReplay() == Names{});

	SECTION("and after a load")
	{
		const std::vector<KeptSource> only = {toKeep(device)};
		plugin.load(file.data());
		CHECK(plugin.manager.settings().keptSources == only);
		CHECK(mutedByReplay() == Names{});
	}
	SECTION("and so is the first when its removal is undone")
	{
		const OBSSourceAutoRelease undone = obs_load_source(removed);
		const OnChannel otherDevice{kOtherDevice, undone};
		CHECK(mutedByReplay() == Names{});
		plugin.save(file);
		plugin.load(file.data());
		CHECK(mutedByReplay() == Names{});
	}
	SECTION("but not another that takes the name it had")
	{
		const OBSSourceAutoRelease other = silence("Mic/Aux");
		const OnChannel otherDevice{kOtherDevice, other};
		CHECK(mutedByReplay() == Names{"Mic/Aux"});
		plugin.save(file);
		plugin.load(file.data());
		CHECK(mutedByReplay() == Names{"Mic/Aux"});
	}
}

TEST_CASE_METHOD(ObsFixture, "a source to keep that is gone is found by the last name it had", "[obs][mute]")
{
	const UiThread ui;
	tapeloop::obs::registerReplaySource({});
	Plugin plugin;
	OBSSourceAutoRelease microphone = silence("Mic");
	const std::string uuid = obs_source_get_uuid(microphone);
	BufferSettings settings = plugin.manager.settings();
	settings.programMute = ProgramMuteMode::AllButKept;
	settings.keptSources = {toKeep(microphone)};
	plugin.manager.setSettings(settings);
	obs_source_set_name(microphone, "Commentator");
	CollectionFile file;
	plugin.save(file);

	const OBSSourceAutoRelease other = silence("Mic");
	const OnChannel otherDevice{kOtherDevice, other};
	removeSource(microphone);
	plugin.save(file);
	const OBSDataAutoRelease written = obs_data_get_obj(file.data(), tapeloop::obs::kSettingsKey);
	CHECK(tapeloop::obs::readSettingsData(written).keptSources == std::vector<KeptSource>{{uuid, "Commentator"}});

	const OBSSourceAutoRelease again = silence("Commentator");
	const OnChannel globalDevice{3, again};
	const bool loaded = GENERATE(false, true);
	CAPTURE(loaded);
	if (loaded) {
		plugin.load(file.data());
	}
	plugin.muter.start();
	CHECK(muted() == Names{"Mic"});
	plugin.muter.restore();
}

TEST_CASE_METHOD(ObsFixture, "nothing is left on the sources of a collection that ends", "[obs][mute]")
{
	const UiThread ui;
	tapeloop::obs::registerReplaySource({});
	Plugin plugin;
	const AirEvent event = GENERATE(AirEvent::CollectionCleanup, AirEvent::Exit);
	CAPTURE(static_cast<int>(event));
	OBSWeakSourceAutoRelease camera;
	{
		const Match onAir;
		camera = obs_source_get_weak_source(onAir.camera);
		plugin.muter.start();
		plugin.answer(event);
		UiThread::runPasses();
		CHECK(muted() == Names{});
		for (obs_source_t *source : {onAir.camera.Get(), onAir.guest.Get(), onAir.desktop.Get()}) {
			obs_source_set_muted(source, true);
		}
		CHECK(UiThread::pendingPasses() == 0);
	}
	obs_wait_for_destroy_queue();
	CHECK(obs_weak_source_expired(camera));
}

TEST_CASE_METHOD(ObsFixture, "settings that cannot be read leave nothing muted", "[obs][mute]")
{
	const UiThread ui;
	tapeloop::obs::registerReplaySource({});
	CollectionFile file = crashOnAir();
	const std::vector<OBSSourceAutoRelease> sources = file.open();
	SECTION("of another version")
	{
		const OBSDataAutoRelease future = obs_data_create();
		obs_data_set_int(future, "version", 1000);
		obs_data_set_obj(file.data(), "tapeloop", future);
	}
	SECTION("damaged")
	{
		obs_data_set_string(file.data(), "tapeloop", "settings");
	}
	Plugin plugin;
	plugin.load(file.data());
	CHECK(muted() == Names{"Music"});
	plugin.save(file);
	CHECK(journalIn(file.data()) == Names{});
}

TEST_CASE_METHOD(ObsFixture, "a journal that could not be read is kept until it is", "[obs][mute]")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this configuration");
	}
	const UiThread ui;
	CollectionFile file = crashOnAir();
	std::vector<OBSSourceAutoRelease> sources = file.open();
	const OBSSourceAutoRelease commentator = silence("Commentator");
	const Scene scene("Match");
	for (const OBSSourceAutoRelease &source : sources) {
		scene.add(source);
	}
	scene.add(commentator);
	const OnChannel program(0, scene.source());
	int saves = 0;
	ProgramMuter muter(kAirChannel, [&] { ++saves; });
	const LogCounter failures("is tried again");
	loadWithoutMemory(muter, file.data());
	REQUIRE(muted() == kLeftByCrash);
	CHECK(failures.lines == 1);

	SECTION("by the next poll")
	{
		muter.poll();
		CHECK(muted() == Names{"Music"});
		CHECK(saves == 1);
	}
	SECTION("by a save")
	{
		file.save(muter);
		CHECK(journalIn(file.data()) == Names{"Camera", "Desktop", "Guest"});
		CollectionFile copy;
		copy.save(muter);
		CHECK(journalIn(copy.data()) == Names{"Camera", "Desktop", "Guest"});
		muter.poll();
		CHECK(muted() == Names{"Music"});
	}
	SECTION("by a replay that goes on air")
	{
		const bool outOfMemory = GENERATE(false, true);
		CAPTURE(outOfMemory);
		if (outOfMemory) {
			const AllocationFailure failure;
			muter.start();
		} else {
			muter.start();
		}
		// What it would mute now could not be told from what the crash left.
		CHECK(muted() ==
		      (outOfMemory ? kLeftByCrash : Names{"Camera", "Commentator", "Desktop", "Guest", "Music"}));
		muter.poll();
		CHECK(muted() == Names{"Camera", "Commentator", "Desktop", "Guest", "Music"});
		file.save(muter);
		CHECK(journalIn(file.data()) == Names{"Camera", "Commentator", "Desktop", "Guest"});
		muter.restore();
		CHECK(muted() == Names{"Music"});
	}
	SECTION("by a replay that is over before it is read")
	{
		{
			const AllocationFailure failure;
			muter.start();
		}
		muter.restore();
		CHECK(muted() == kLeftByCrash);
		muter.walkAgain();
		muter.poll();
		CHECK(muted() == Names{"Music"});
	}
	SECTION("unless the collection goes first")
	{
		tapeloop::obs::registerReplaySource({});
		Plugin plugin;
		loadWithoutMemory(plugin.muter, file.data());
		plugin.answer(AirEvent::CollectionCleanup);
		plugin.poll();
		CHECK(muted() == kLeftByCrash);
		CollectionFile other;
		plugin.save(other);
		CHECK(journalIn(other.data()) == Names{});
	}
}

TEST_CASE_METHOD(ObsFixture, "a lack of memory in a load or a save loses no mute", "[obs][mute]")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this configuration");
	}
	const UiThread ui;
	tapeloop::obs::registerReplaySource({});
	CollectionFile file = crashOnAir();
	std::vector<OBSSourceAutoRelease> sources = file.open();
	const auto muteAsLeft = [&] {
		for (const OBSSourceAutoRelease &source : sources) {
			obs_source_set_muted(source, true);
		}
	};

	SECTION("whatever part of the load fails")
	{
		Plugin plugin;
		bool triggered = true;
		for (size_t skip = 0; triggered; ++skip) {
			CAPTURE(skip);
			muteAsLeft();
			{
				const AllocationFailure failure(skip);
				try {
					plugin.load(file.data());
				} catch (const std::bad_alloc &) {
				}
				triggered = failure.triggered();
			}
			if (muted() != Names{"Music"}) {
				CHECK(muted() == kLeftByCrash);
				CollectionFile meanwhile;
				meanwhile.save(plugin.muter);
				CHECK(journalIn(meanwhile.data()) == Names{"Camera", "Desktop", "Guest"});
			}
			plugin.poll();
			CHECK(muted() == Names{"Music"});
		}
	}
	SECTION("whatever part of the save fails")
	{
		const Scene scene("Match");
		for (const OBSSourceAutoRelease &source : sources) {
			obs_source_set_muted(source, false);
			scene.add(source);
		}
		const OnChannel program(0, scene.source());
		Plugin plugin;
		bool triggered = true;
		for (size_t skip = 0; triggered; ++skip) {
			CAPTURE(skip);
			int saves = 0;
			ProgramMuter muter(kAirChannel, [&] { ++saves; });
			muter.start();
			const OBSDataAutoRelease data = obs_data_create();
			{
				const AllocationFailure failure(skip);
				try {
					saveCollection(data, plugin.manager, muter);
				} catch (const std::bad_alloc &) {
				}
				triggered = failure.triggered();
			}
			const Names journal = journalIn(data);
			const bool saved = journal == kLeftByCrash;
			CHECK((saved || journal == Names{"no journal"}));
			muter.poll();
			CHECK(saves == (saved ? 0 : 1));
			// The file has the mutes, whether or not it says whose they are.
			muter.restore();
			muter.poll();
			CHECK(saves == (saved ? 1 : 2));
			CHECK(muted() == Names{});
		}
	}
	SECTION("with what the user does meanwhile")
	{
		// The latest failure that leaves the journal unread comes when every source is
		// listened to.
		size_t latest = 0;
		for (size_t skip = 0;; ++skip) {
			muteAsLeft();
			ProgramMuter muter(kAirChannel, [] {});
			loadWithoutMemory(muter, file.data(), skip);
			if (muted() != kLeftByCrash) {
				break;
			}
			latest = skip;
		}
		REQUIRE(latest > 0);
		muteAsLeft();
		ProgramMuter muter(kAirChannel, [] {});
		loadWithoutMemory(muter, file.data(), latest);
		REQUIRE(muted() == kLeftByCrash);
		obs_source_set_muted(named(sources, "Guest"), false);
		obs_source_set_muted(named(sources, "Camera"), false);
		obs_source_set_muted(named(sources, "Camera"), true);
		UiThread::runPasses();
		muter.poll();
		CHECK(muted() == Names{"Camera", "Music"});
		// A change after that is told as ever.
		obs_source_set_muted(named(sources, "Guest"), true);
		CHECK(UiThread::pendingPasses() == 1);
	}
}

TEST_CASE_METHOD(ObsFixture, "a load keeps no source from being destroyed", "[obs][mute]")
{
	const UiThread ui;
	CollectionFile file = crashOnAir();
	std::vector<OBSSourceAutoRelease> sources = file.open();
	ProgramMuter muter(kAirChannel, [] {});
	SECTION("once it is read")
	{
		muter.load(file.data());
		REQUIRE(muted() == Names{"Music"});
	}
	SECTION("with the journal still to be read")
	{
		if (!tapeloop::test::kAllocationFailures) {
			SKIP("allocations cannot be made to fail in this configuration");
		}
		const size_t skip = GENERATE(range(size_t{0}, size_t{12}));
		CAPTURE(skip);
		loadWithoutMemory(muter, file.data(), skip);
	}
	std::vector<OBSWeakSourceAutoRelease> weak;
	for (OBSSourceAutoRelease &source : sources) {
		weak.emplace_back(obs_source_get_weak_source(source));
		obs_source_remove(source);
	}
	sources.clear();
	for (const OBSWeakSourceAutoRelease &source : weak) {
		// libobs holds every source while it ticks them.
		CHECK(waitFor([&] { return obs_weak_source_expired(source); }, 5s));
	}
	muter.poll();
	CHECK(muted() == Names{});
}
