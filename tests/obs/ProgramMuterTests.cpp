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
#include <initializer_list>
#include <memory>
#include <new>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::obs::AirEvent;
using tapeloop::obs::CaptureManager;
using tapeloop::obs::HeldSource;
using tapeloop::obs::kAirChannel;
using tapeloop::obs::kMutedKey;
using tapeloop::obs::ProgramMuter;
using tapeloop::obs::SequencePlayer;
using tapeloop::test::AllocationCounter;
using tapeloop::test::AllocationFailure;
using tapeloop::test::Canvas;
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
using NameSet = std::set<std::string>;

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

// What the muter says it holds muted, as the user knows it.
NameSet heldNames(const ProgramMuter &muter)
{
	NameSet names;
	for (const HeldSource &source : muter.held()) {
		names.insert(source.name);
	}
	return names;
}

// Those of them that are to be left muted.
NameSet leftMuted(const ProgramMuter &muter)
{
	NameSet names;
	for (const HeldSource &source : muter.held()) {
		if (source.leftMuted) {
			names.insert(source.name);
		}
	}
	return names;
}

// Presses the button of the source in the dock, or takes that back.
void leaveMuted(ProgramMuter &muter, const obs_source_t *source, bool leave = true)
{
	muter.leaveMuted(obs_source_get_uuid(source), leave);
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

// Presses a key bound to these hotkeys of the source, and unbinds it. OBS would let go of the
// key only as it next looks at the keyboard. Until then it takes no other press, and reads
// freed memory if the source goes, so the key is let go here, as unbinding it does.
void pressKey(obs_source_t *source, std::initializer_list<const char *> hotkeys)
{
	obs_key_combination_t key{0, OBS_KEY_F5};
	for (const char *hotkey : hotkeys) {
		obs_hotkey_load_bindings(hotkeyOf(source, hotkey), &key, 1);
	}
	obs_hotkey_inject_event(key, true);
	for (const char *hotkey : hotkeys) {
		obs_hotkey_load_bindings(hotkeyOf(source, hotkey), nullptr, 0);
	}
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
	ProgramMuter muter{kAirChannel, [] {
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

// As a capture that keeps its source running off air does, or another plugin.
TEST_CASE_METHOD(ObsFixture, "a source that was active before it came to the program waits for the poll", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	const OBSSourceAutoRelease late = silence("Late");
	obs_source_inc_active(late);
	waitForFrame();
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	REQUIRE(muted() == Names{"Camera", "Desktop", "Guest"});

	match.scene.add(late);
	CHECK(UiThread::pendingPasses() == 0);
	CHECK(muted() == Names{"Camera", "Desktop", "Guest"});
	muter.poll();
	CHECK(muted() == Names{"Camera", "Desktop", "Guest", "Late"});
	muter.restore();
	CHECK(muted() == Names{});
	obs_source_dec_active(late);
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
	const OBSSceneAutoRelease copy =
		obs_scene_duplicate(obs_scene_from_source(interval.source()), "Interval", OBS_SCENE_DUP_PRIVATE_COPY);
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

TEST_CASE_METHOD(ObsFixture, "a replay with sound silences what other canvases mix", "[obs][mute]")
{
	// Whether OBS mixes the canvas and whether that makes active what it shows, which the
	// buffers can do too.
	struct Kind {
		uint32_t flags;
		bool heldActive;
		bool heard;
	};
	const Kind kind = GENERATE(Kind{PROGRAM, false, true}, Kind{MIX_AUDIO, true, true},
				   Kind{MIX_AUDIO, false, false}, Kind{DEVICE, false, false});
	CAPTURE(kind.flags, kind.heldActive);
	const UiThread ui;
	const Match match;
	const OBSSourceAutoRelease tone = obs_source_create(kToneId, "Tone", nullptr, nullptr);
	REQUIRE(tone);
	const Canvas canvas("Vertical", kind.flags);
	canvas.show(kAirChannel, tone);
	if (kind.heldActive) {
		obs_source_inc_active(tone);
	}
	const ProgramSound sound;
	CHECK(sound.settles(kind.heard));
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	CHECK(obs_source_muted(tone) == ((kind.flags & MIX_AUDIO) != 0));
	CHECK(sound.settles(false));
	muter.restore();
	CHECK(muted() == Names{});
	CHECK(sound.settles(kind.heard));
	if (kind.heldActive) {
		obs_source_dec_active(tone);
	}
}

TEST_CASE_METHOD(ObsFixture, "a source on two canvases is muted once and given back once", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	const Canvas vertical("Vertical");
	vertical.show(0, match.scene.source());
	vertical.show(4, match.desktop);
	const LogCounter mutedLines("Muted %s");
	const LogCounter unmutedLines("Unmuted %s");
	int changes = 0;
	const OBSSignal heard(
		obs_source_get_signal_handler(match.camera), "mute",
		[](void *param, calldata_t *) noexcept { ++*static_cast<int *>(param); }, &changes);
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	muter.poll();
	CHECK(muted() == Names{"Camera", "Desktop", "Guest"});
	CHECK(changes == 1);
	CHECK(mutedLines.lines == 1);
	CHECK(mutedLines.lastLine() == "[tapeloop] Muted 'Camera', 'Guest', 'Desktop'");
	muter.restore();
	CHECK(muted() == Names{});
	CHECK(changes == 2);
	CHECK(unmutedLines.lines == 1);
}

TEST_CASE_METHOD(ObsFixture, "a canvas removed during a replay with sound leaves nothing muted", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	const OBSSourceAutoRelease music = silence("Music");
	const OBSSourceAutoRelease late = silence("Late");
	Canvas vertical("Vertical");
	vertical.show(0, music);
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	REQUIRE(muted() == Names{"Camera", "Desktop", "Guest", "Music"});

	SECTION("for good")
	{
		const OBSWeakCanvasAutoRelease removed = obs_canvas_get_weak_canvas(vertical.get());
		vertical.remove();
		const OBSCanvasAutoRelease left = obs_weak_canvas_get_canvas(removed);
		CHECK(left == nullptr);
		UiThread::runPasses();
		muter.poll();
		CHECK(muted() == Names{"Camera", "Desktop", "Guest", "Music"});
	}
	SECTION("while someone holds it")
	{
		const OBSCanvasAutoRelease holder = obs_canvas_get_ref(vertical.get());
		vertical.remove();
		obs_canvas_set_channel(holder, 1, late);
		UiThread::runPasses();
		CHECK(muted() == Names{"Camera", "Desktop", "Guest", "Late", "Music"});
	}
	muter.restore();
	CHECK(muted() == Names{});
}

// Of sources that are active already, of which OBS says nothing as they go live.
TEST_CASE_METHOD(ObsFixture, "what comes on another canvas during a replay with sound is muted at once", "[obs][mute]")
{
	const bool anotherThread = GENERATE(false, true);
	CAPTURE(anotherThread);
	const UiThread ui;
	const Match match;
	const Canvas vertical("Vertical");
	const Canvas device("Device", DEVICE);
	const Canvas recorder("Recorder", DEVICE);
	const OBSSourceAutoRelease first = silence("Late 1");
	const OBSSourceAutoRelease second = silence("Late 2");
	const OBSSourceAutoRelease third = silence("Late 3");
	recorder.show(0, first);
	recorder.show(1, second);
	recorder.show(2, third);
	waitForFrame();
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	Names all{"Camera", "Desktop", "Guest"};
	REQUIRE(muted() == all);
	REQUIRE(UiThread::pendingPasses() == 0);

	doOn(anotherThread, [&] { device.show(0, first); });
	CHECK(UiThread::pendingPasses() == 0);
	doOn(anotherThread, [&] { vertical.show(kAirChannel, first); });
	CHECK(UiThread::pendingPasses() == 1);
	UiThread::runPasses();
	all.emplace_back("Late 1");
	CHECK(muted() == all);
	doOn(anotherThread, [&] { vertical.show(0, second); });
	CHECK(UiThread::pendingPasses() == 1);
	UiThread::runPasses();
	all.emplace_back("Late 2");
	CHECK(muted() == all);

	// One made meanwhile, which the muter listens to from the pass that it brings.
	std::unique_ptr<Canvas> made;
	doOn(anotherThread, [&] { made = std::make_unique<Canvas>("Made meanwhile"); });
	CHECK(UiThread::pendingPasses() == 1);
	UiThread::runPasses();
	doOn(anotherThread, [&] { made->show(0, third); });
	CHECK(UiThread::pendingPasses() == 1);
	UiThread::runPasses();
	all.emplace_back("Late 3");
	CHECK(muted() == all);

	muter.restore();
	CHECK(muted() == Names{});
	CHECK(UiThread::pendingPasses() == 0);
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
		const Canvas vertical("Vertical");
		const auto passesAfterCanvasChange = [&] {
			vertical.show(0, match.desktop);
			vertical.show(0, nullptr);
			return UiThread::pendingPasses();
		};
		const auto passesAfterNewCanvas = [&] {
			const Canvas made("Made meanwhile");
			return UiThread::pendingPasses();
		};
		CHECK(passesAfterStart() == 0);
		CHECK(passesAfterChange() == 0);
		CHECK(passesAfterShow() == 0);
		CHECK(passesAfterCanvasChange() == 0);
		CHECK(passesAfterNewCanvas() == 0);
		for (const bool again : {false, true}) {
			CAPTURE(again);
			plugin.muter.start();
			CHECK(passesAfterStart() == 1);
			UiThread::runPasses();
			CHECK(passesAfterChange() == 1);
			UiThread::runPasses();
			CHECK(passesAfterShow() == 1);
			UiThread::runPasses();
			CHECK(passesAfterCanvasChange() == 1);
			UiThread::runPasses();
			CHECK(passesAfterNewCanvas() == 1);
			UiThread::runPasses();
			if (!again) {
				plugin.muter.restore();
				CHECK(passesAfterStart() == 0);
				CHECK(passesAfterChange() == 0);
				CHECK(passesAfterShow() == 0);
				CHECK(passesAfterCanvasChange() == 0);
				CHECK(passesAfterNewCanvas() == 0);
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
		CHECK(passesAfterCanvasChange() == 0);
		CHECK(passesAfterNewCanvas() == 0);
	}
	obs_wait_for_destroy_queue();
	CHECK(obs_weak_source_expired(transition));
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

TEST_CASE_METHOD(ObsFixture, "a copy with the name of a source the user muted stays muted", "[obs][mute]")
{
	const bool onProgram = GENERATE(false, true);
	const bool metOnAir = GENERATE(false, true);
	CAPTURE(onProgram, metOnAir);
	const UiThread ui;
	const Match match;
	const OBSSourceAutoRelease microphone = silence("Microphone");
	obs_source_set_muted(microphone, true);
	if (onProgram) {
		match.scene.add(microphone);
	}
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	REQUIRE(obs_source_muted(match.camera));
	// The user has them trade places.
	obs_source_set_name(match.camera, "Old camera");
	obs_source_set_name(microphone, "Camera");
	const OBSSourceAutoRelease copy = obs_source_duplicate(microphone, "Camera", true);
	const OBSSourceAutoRelease other = obs_source_duplicate(match.camera, "Old camera", true);
	match.scene.add(copy);
	match.scene.add(other);
	if (metOnAir) {
		muter.poll();
		CHECK(muter.held().size() == 3);
	}
	muter.restore();
	CHECK(obs_source_muted(copy));
	CHECK(obs_source_muted(microphone));
	CHECK_FALSE(obs_source_muted(other));
	CHECK_FALSE(obs_source_muted(match.camera));
}

TEST_CASE_METHOD(ObsFixture, "the muter names what it holds muted", "[obs][mute]")
{
	const UiThread ui;
	Match match;
	const OBSSourceAutoRelease music = silence("Music");
	match.scene.add(music);
	obs_source_set_muted(music, true);
	waitForFrame();
	ProgramMuter muter(kAirChannel, [] {});
	CHECK(heldNames(muter) == NameSet{});
	muter.start();
	CHECK(heldNames(muter) == NameSet{"Camera", "Desktop", "Guest"});

	SECTION("until it gives the program back")
	{
		muter.restore();
		CHECK(heldNames(muter) == NameSet{});
	}
	SECTION("until the scene collection goes")
	{
		muter.release();
		CHECK(heldNames(muter) == NameSet{});
	}
	SECTION("and what goes live during the replay")
	{
		const OBSSourceAutoRelease late = silence("Late");
		match.scene.add(late);
		UiThread::runPasses();
		CHECK(heldNames(muter) == NameSet{"Camera", "Desktop", "Guest", "Late"});
	}
	SECTION("by the names that the sources have now")
	{
		obs_source_set_name(match.guest, "Referee");
		CHECK(heldNames(muter) == NameSet{"Camera", "Desktop", "Referee"});
	}
	SECTION("but for a source that was removed, until that is undone")
	{
		obs_source_remove(match.desktop);
		CHECK(heldNames(muter) == NameSet{"Camera", "Guest"});
		const OBSDataAutoRelease saved = removeSource(match.camera);
		CHECK(heldNames(muter) == NameSet{"Guest"});
		match.camera = obs_load_source(saved);
		match.scene.add(match.camera);
		UiThread::runPasses();
		CHECK(heldNames(muter) == NameSet{"Camera", "Guest"});
	}
}

TEST_CASE_METHOD(ObsFixture, "the muter does not name what the user took over", "[obs][mute]")
{
	const bool scripted = GENERATE(false, true);
	CAPTURE(scripted);
	const UiThread ui;
	const Match match;
	const OBSSourceAutoRelease microphone = silence("Microphone");
	match.scene.add(microphone);
	waitForFrame();
	ProgramMuter muter(kAirChannel, [] {});

	SECTION("whether it was told already or not")
	{
		muter.start();
		doOn(scripted, [&] {
			// Opens one, mutes another, which it is already, and opens and mutes the last.
			obs_source_set_muted(match.guest, false);
			obs_source_set_muted(match.desktop, true);
			obs_source_set_muted(match.camera, false);
			obs_source_set_muted(match.camera, true);
		});
		CHECK(heldNames(muter) == NameSet{"Microphone"});
	}
	SECTION("unless it was muted here after that")
	{
		// The camera is the first to be muted, with the desktop still open.
		const Answer answer(match.camera, true,
				    [&] { doOn(scripted, [&] { obs_source_set_muted(match.desktop, false); }); });
		muter.start();
		REQUIRE(obs_source_muted(match.desktop));
		CHECK(heldNames(muter) == NameSet{"Camera", "Desktop", "Guest", "Microphone"});
	}
	const NameSet before = heldNames(muter);
	CHECK(UiThread::pendingPasses() == 1);
	UiThread::runPasses();
	CHECK(heldNames(muter) == before);
	muter.poll();
	CHECK(heldNames(muter) == before);
}

TEST_CASE_METHOD(ObsFixture, "the muter names a private copy after its source", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	// Studio mode can have only the copy on the program, and the source in the preview.
	OBSSourceAutoRelease microphone = silence("Microphone");
	const OBSSourceAutoRelease copy = obs_source_duplicate(microphone, "Microphone", true);
	match.scene.add(copy);
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	REQUIRE(obs_source_muted(copy));
	REQUIRE_FALSE(obs_source_muted(microphone));
	CHECK(heldNames(muter) == NameSet{"Camera", "Desktop", "Guest", "Microphone"});

	SECTION("as the user renames it")
	{
		obs_source_set_name(microphone, "Commentator");
		CHECK(heldNames(muter) == NameSet{"Camera", "Commentator", "Desktop", "Guest"});
	}
	SECTION("once, with the source muted too")
	{
		match.scene.add(microphone);
		muter.poll();
		REQUIRE(obs_source_muted(microphone));
		obs_source_set_name(microphone, "Commentator");
		CHECK(heldNames(muter) == NameSet{"Camera", "Commentator", "Desktop", "Guest"});
	}
	SECTION("made during the replay too")
	{
		const OBSSourceAutoRelease later = obs_source_duplicate(match.camera, "Camera", true);
		match.scene.add(later);
		muter.poll();
		obs_source_set_name(match.camera, "Wide");
		CHECK(heldNames(muter) == NameSet{"Desktop", "Guest", "Microphone", "Wide"});
	}
	SECTION("and by its own name once the source is gone")
	{
		obs_source_set_name(microphone, "Commentator");
		removeSource(microphone);
		CHECK(heldNames(muter) == NameSet{"Camera", "Desktop", "Guest", "Microphone"});
	}
}

TEST_CASE_METHOD(ObsFixture, "the muter names a private source that is no copy by its own name", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	const char *id = obs_source_get_id(match.camera);
	const OBSSourceAutoRelease effect = obs_source_create_private(id, "Effect", nullptr);
	const OBSSourceAutoRelease nameless = obs_source_create_private(id, nullptr, nullptr);
	match.scene.add(effect);
	match.scene.add(nameless);
	// Of another type.
	const OBSSourceAutoRelease namesake = obs_source_create(kToneId, "Effect", nullptr, nullptr);
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	CHECK(heldNames(muter) == NameSet{"", "Camera", "Desktop", "Effect", "Guest"});
	obs_source_set_name(namesake, "Tone");
	CHECK(heldNames(muter) == NameSet{"", "Camera", "Desktop", "Effect", "Guest"});
}

// OBS holds a lock while it calls back, and what is called can take its time.
TEST_CASE_METHOD(ObsFixture, "the muter names what it holds without waiting for a callback of OBS", "[obs][mute]")
{
	const bool signaled = GENERATE(false, true);
	CAPTURE(signaled);
	const UiThread ui;
	const Match match;
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();

	std::atomic<bool> called{false};
	std::atomic<bool> named{false};
	bool inTime = false;
	std::function<void()> takeAWhile = [&] {
		called = true;
		inTime = waitFor([&] { return named.load(); }, 10s);
	};
	const Answer answer(match.camera, true, takeAWhile);
	std::thread script([&] {
		if (signaled) {
			obs_source_set_muted(match.camera, true);
			return;
		}
		obs_enum_all_sources(
			[](void *param, obs_source_t *) {
				(*static_cast<std::function<void()> *>(param))();
				return false;
			},
			&takeAWhile);
	});
	CHECK(waitFor([&] { return called.load(); }, 10s));
	const NameSet names = heldNames(muter);
	named = true;
	script.join();
	CHECK(inTime);
	CHECK(names == (signaled ? NameSet{"Desktop", "Guest"} : NameSet{"Camera", "Desktop", "Guest"}));
}

TEST_CASE_METHOD(ObsFixture, "a source to be left muted is not given back", "[obs][mute]")
{
	const UiThread ui;
	Match match;
	const LogCounter lines("is to be %s when the replay ends");
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	leaveMuted(muter, match.camera);
	CHECK(heldNames(muter) == NameSet{"Camera", "Desktop", "Guest"});
	CHECK(leftMuted(muter) == NameSet{"Camera"});
	CHECK(muted() == Names{"Camera", "Desktop", "Guest"});
	CHECK(lines.lines == 1);
	CHECK(lines.lastHolds("'Camera' is to be left muted"));

	Names expected{"Camera"};
	SECTION("as the replay ends") {}
	SECTION("nor when it is pressed twice")
	{
		leaveMuted(muter, match.camera);
		CHECK(lines.lines == 1);
	}
	SECTION("nor after the program cut to a scene without it")
	{
		const Scene interval("Interval");
		const OBSSourceAutoRelease music = silence("Music");
		interval.add(music);
		obs_set_output_source(0, interval.source());
		waitForFrame();
		muter.programChanged();
		REQUIRE(muted() == Names{"Camera", "Desktop", "Guest", "Music"});
		CHECK(leftMuted(muter) == NameSet{"Camera"});
		muter.restore();
		obs_set_output_source(0, match.scene.source());
	}
	SECTION("nor under another name")
	{
		obs_source_set_name(match.camera, "Wide");
		CHECK(leftMuted(muter) == NameSet{"Wide"});
		expected = {"Wide"};
	}
	SECTION("nor once its removal is undone")
	{
		const OBSDataAutoRelease saved = removeSource(match.camera);
		CHECK(leftMuted(muter) == NameSet{});
		match.camera = obs_load_source(saved);
		match.scene.add(match.camera);
		UiThread::runPasses();
		CHECK(leftMuted(muter) == NameSet{"Camera"});
	}
	SECTION("unless that is taken back")
	{
		leaveMuted(muter, match.camera, false);
		CHECK(lines.lines == 2);
		CHECK(lines.lastHolds("'Camera' is to be given back"));
		CHECK(heldNames(muter) == NameSet{"Camera", "Desktop", "Guest"});
		CHECK(leftMuted(muter) == NameSet{});
		expected = {};
	}
	muter.restore();
	CHECK(muted() == expected);
	CHECK(heldNames(muter) == NameSet{});
	muter.walkAgain();
	muter.poll();
	UiThread::runPasses();
	muter.restore();
	CHECK(muted() == expected);
}

TEST_CASE_METHOD(ObsFixture, "a source left muted is the user's from the end of the replay", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	leaveMuted(muter, match.camera);
	SECTION("so the next replay gives back only what it mutes")
	{
		muter.restore();
		muter.start();
		CHECK(heldNames(muter) == NameSet{"Desktop", "Guest"});
		muter.restore();
		CHECK(muted() == Names{"Camera"});
	}
	SECTION("also for one that starts as the program is given back")
	{
		const Answer answer(match.desktop, false, [&] { muter.start(); });
		muter.restore();
		CHECK(muted() == Names{"Camera", "Desktop", "Guest"});
		CHECK(heldNames(muter) == NameSet{"Desktop", "Guest"});
		CHECK(leftMuted(muter) == NameSet{});
		muter.restore();
		CHECK(muted() == Names{"Camera"});
	}
	SECTION("and one that they open is muted and given back as any other")
	{
		muter.restore();
		obs_source_set_muted(match.camera, false);
		muter.start();
		CHECK(heldNames(muter) == NameSet{"Camera", "Desktop", "Guest"});
		CHECK(leftMuted(muter) == NameSet{});
		muter.restore();
		CHECK(muted() == Names{});
	}
}

TEST_CASE_METHOD(ObsFixture, "a replay heard again mutes the program but for what the user did", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	const OBSSourceAutoRelease music = silence("Music");
	match.scene.add(music);
	waitForFrame();
	int saves = 0;
	ProgramMuter muter(kAirChannel, [&] { ++saves; });
	muter.start();
	REQUIRE(muted() == Names{"Camera", "Desktop", "Guest", "Music"});
	CollectionFile file;
	file.save(muter);
	leaveMuted(muter, match.camera);
	obs_source_set_muted(match.guest, false);
	muter.restore();
	CHECK(muted() == Names{"Camera"});
	saves = 0;
	muter.poll();
	CHECK(saves == 1);
	file.save(muter);
	CHECK(journalIn(file.data()) == Names{});

	// Muted and opened with the replay not heard, it is as the rest of the program.
	obs_source_set_muted(music, true);
	obs_source_set_muted(music, false);
	muter.resume();
	CHECK(muted() == Names{"Camera", "Desktop", "Music"});
	CHECK(heldNames(muter) == NameSet{"Camera", "Desktop", "Music"});
	CHECK(leftMuted(muter) == NameSet{"Camera"});
	file.save(muter);
	CHECK(journalIn(file.data()) == Names{"Desktop", "Music"});
	muter.restore();
	CHECK(muted() == Names{"Camera"});
	muter.poll();
	CHECK(saves == 2);
	file.save(muter);
	CHECK(journalIn(file.data()) == Names{});

	// The next replay mutes what they opened in this one.
	muter.start();
	CHECK(muted() == Names{"Camera", "Desktop", "Guest", "Music"});
	muter.restore();
	CHECK(muted() == Names{"Camera"});
}

TEST_CASE_METHOD(ObsFixture, "a source left muted is as it was when the replay is heard again", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	const OBSSourceAutoRelease copy = obs_source_duplicate(match.camera, "Camera", true);
	match.scene.add(copy);
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	leaveMuted(muter, match.camera);
	muter.restore();
	REQUIRE(muted() == Names{"Camera"});
	REQUIRE(obs_source_muted(copy));
	SECTION("and stays so with its copies")
	{
		muter.resume();
		CHECK(leftMuted(muter) == NameSet{"Camera"});
		muter.restore();
		CHECK(muted() == Names{"Camera"});
		CHECK(obs_source_muted(copy));
	}
	SECTION("until that is taken back")
	{
		muter.resume();
		leaveMuted(muter, match.camera, false);
		CHECK(leftMuted(muter) == NameSet{});
		muter.restore();
		CHECK(muted() == Names{});
		CHECK_FALSE(obs_source_muted(copy));
	}
	SECTION("until the user opens it")
	{
		muter.resume();
		obs_source_set_muted(match.camera, false);
		muter.poll();
		CHECK(leftMuted(muter) == NameSet{});
		muter.restore();
		CHECK(muted() == Names{});
		CHECK_FALSE(obs_source_muted(copy));
	}
	SECTION("also when the user opens it and mutes it again")
	{
		muter.resume();
		obs_source_set_muted(match.camera, false);
		muter.poll();
		obs_source_set_muted(match.camera, true);
		muter.poll();
		CHECK(leftMuted(muter) == NameSet{"Camera"});
		muter.restore();
		CHECK(muted() == Names{"Camera"});
		CHECK(obs_source_muted(copy));
	}
	SECTION("but for the mute that the user gave it since, which taking that back leaves")
	{
		obs_source_set_muted(match.camera, false);
		obs_source_set_muted(match.camera, true);
		muter.resume();
		CHECK(leftMuted(muter) == NameSet{"Camera"});
		leaveMuted(muter, match.camera, false);
		muter.restore();
		CHECK(muted() == Names{"Camera"});
		CHECK_FALSE(obs_source_muted(copy));
	}
}

TEST_CASE_METHOD(ObsFixture, "a source is not left muted once its scene collection went", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	leaveMuted(muter, match.camera);
	REQUIRE(leftMuted(muter) == NameSet{"Camera"});
	SECTION("with the replay on air") {}
	SECTION("after the replay")
	{
		muter.restore();
	}
	muter.release();
	CHECK(leftMuted(muter) == NameSet{});

	// The same file opened again has sources with the same UUIDs.
	for (obs_source_t *source : {match.camera.Get(), match.guest.Get(), match.desktop.Get()}) {
		obs_source_set_muted(source, false);
	}
	muter.start();
	CHECK(heldNames(muter) == NameSet{"Camera", "Desktop", "Guest"});
	CHECK(leftMuted(muter) == NameSet{});
	muter.restore();
	CHECK(muted() == Names{});
}

TEST_CASE_METHOD(ObsFixture, "a source left muted has its copies left muted too", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	leaveMuted(muter, match.camera);
	const bool renamed = GENERATE(false, true);
	CAPTURE(renamed);
	if (renamed) {
		obs_source_set_name(match.camera, "Wide");
	}
	const OBSSourceAutoRelease copy = obs_source_duplicate(match.camera, obs_source_get_name(match.camera), true);
	SECTION("that the program showed")
	{
		match.scene.add(copy);
		muter.poll();
		CHECK(leftMuted(muter).size() == 1);
		muter.restore();
	}
	SECTION("first met on the way back")
	{
		match.scene.add(copy);
		muter.restore();
	}
	SECTION("met after it")
	{
		muter.restore();
		match.scene.add(copy);
		muter.walkAgain();
	}
	SECTION("opened by hand on its way to the program")
	{
		obs_source_set_muted(copy, false);
		match.scene.add(copy);
		muter.poll();
		REQUIRE(obs_source_muted(copy));
		muter.restore();
	}
	CHECK(obs_source_muted(copy));
	CHECK(obs_source_muted(match.camera));
	muter.start();
	muter.restore();
	CHECK(obs_source_muted(copy));
	CHECK(obs_source_muted(match.camera));
}

TEST_CASE_METHOD(ObsFixture, "a source with only a copy on the program can be left muted", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	const OBSSourceAutoRelease microphone = silence("Microphone");
	const OBSSourceAutoRelease copy = obs_source_duplicate(microphone, "Microphone", true);
	match.scene.add(copy);
	const LogCounter mutedLines("Muted %s");
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	REQUIRE_FALSE(obs_source_muted(microphone));
	REQUIRE(mutedLines.lines == 1);

	leaveMuted(muter, microphone);
	CHECK(leftMuted(muter) == NameSet{"Microphone"});
	// The next copy takes its mute.
	CHECK(obs_source_muted(microphone));
	CHECK(mutedLines.lines == 2);
	CHECK(mutedLines.lastLine() == "[tapeloop] Muted 'Microphone'");
	const OBSSourceAutoRelease later = obs_source_duplicate(microphone, "Microphone", true);
	match.scene.add(later);
	SECTION("with every copy")
	{
		muter.restore();
		CHECK(obs_source_muted(copy));
		CHECK(obs_source_muted(later));
		CHECK(muted() == Names{"Microphone"});
	}
	SECTION("until that is taken back")
	{
		leaveMuted(muter, microphone, false);
		CHECK(leftMuted(muter) == NameSet{});
		muter.restore();
		CHECK_FALSE(obs_source_muted(copy));
		CHECK_FALSE(obs_source_muted(later));
		CHECK(muted() == Names{});
	}
	SECTION("until the user opens the source, in the mixer or with a key")
	{
		const bool withKey = GENERATE(false, true);
		CAPTURE(withKey);
		if (withKey) {
			// Bound to both, one press is one change.
			pressKey(microphone, {"libobs.mute", "libobs.unmute"});
		} else {
			obs_source_set_muted(microphone, false);
		}
		muter.poll();
		CHECK(leftMuted(muter) == NameSet{});
		const OBSSourceAutoRelease last = obs_source_duplicate(microphone, "Microphone", true);
		match.scene.add(last);
		muter.poll();
		CHECK(obs_source_muted(last));
		muter.restore();
		CHECK_FALSE(obs_source_muted(copy));
		CHECK_FALSE(obs_source_muted(later));
		CHECK_FALSE(obs_source_muted(last));
		CHECK(muted() == Names{});
	}
	SECTION("with every copy when the user opens the source and mutes it again")
	{
		// The muter hears of both changes at once, or of each on its own.
		const bool apart = GENERATE(false, true);
		CAPTURE(apart);
		obs_source_set_muted(microphone, false);
		if (apart) {
			muter.poll();
			CHECK(leftMuted(muter) == NameSet{});
		}
		obs_source_set_muted(microphone, true);
		muter.poll();
		CHECK(leftMuted(muter) == NameSet{"Microphone"});
		muter.restore();
		CHECK(obs_source_muted(copy));
		CHECK(obs_source_muted(later));
		CHECK(muted() == Names{"Microphone"});
	}
	SECTION("again after the user opened the source")
	{
		const bool told = GENERATE(false, true);
		const bool takenBack = GENERATE(false, true);
		CAPTURE(told, takenBack);
		obs_source_set_muted(microphone, false);
		if (told) {
			muter.poll();
			CHECK(leftMuted(muter) == NameSet{});
		}
		leaveMuted(muter, microphone);
		CHECK(obs_source_muted(microphone));
		CHECK(leftMuted(muter) == NameSet{"Microphone"});
		muter.poll();
		if (takenBack) {
			leaveMuted(muter, microphone, false);
			CHECK(obs_source_muted(microphone));
		}
		muter.restore();
		CHECK(obs_source_muted(copy) == !takenBack);
		CHECK(obs_source_muted(later) == !takenBack);
		CHECK(muted() == (takenBack ? Names{} : Names{"Microphone"}));
	}
	SECTION("and what the user mutes stays so though that is taken back")
	{
		obs_source_set_muted(microphone, true);
		leaveMuted(muter, microphone, false);
		muter.restore();
		CHECK_FALSE(obs_source_muted(copy));
		CHECK(muted() == Names{"Microphone"});
	}
}

TEST_CASE_METHOD(ObsFixture, "leaving a copy muted mutes a source the user has just opened", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	const OBSSourceAutoRelease microphone = silence("Microphone");
	const OBSSourceAutoRelease copy = obs_source_duplicate(microphone, "Microphone", true);
	match.scene.add(copy);
	ProgramMuter muter(kAirChannel, [] {});
	// A file that names a source has the muter listen to every one, on the program or not.
	const OBSDataAutoRelease data = obs_data_create();
	const OBSDataArrayAutoRelease journal = obs_data_array_create();
	const OBSDataAutoRelease entry = obs_data_create();
	obs_data_set_string(entry, "name", "Gone");
	obs_data_array_push_back(journal, entry);
	obs_data_set_array(data, kMutedKey, journal);
	muter.load(data);
	muter.start();
	obs_source_set_muted(microphone, true);
	obs_source_set_muted(microphone, false);

	leaveMuted(muter, microphone);
	CHECK(obs_source_muted(microphone));
	muter.poll();
	CHECK(leftMuted(muter) == NameSet{"Microphone"});
	muter.restore();
	CHECK(obs_source_muted(copy));
	CHECK(muted() == Names{"Microphone"});
}

TEST_CASE_METHOD(ObsFixture, "a copy can be left muted once its source is gone", "[obs][mute]")
{
	const bool leave = GENERATE(false, true);
	CAPTURE(leave);
	const UiThread ui;
	const Match match;
	const LogCounter lines("is to be %s when the replay ends");
	OBSSourceAutoRelease microphone = silence("Microphone");
	const std::string original = obs_source_get_uuid(microphone);
	const OBSSourceAutoRelease copy = obs_source_duplicate(microphone, "Microphone", true);
	match.scene.add(copy);
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	removeSource(microphone);
	REQUIRE(heldNames(muter) == NameSet{"Camera", "Desktop", "Guest", "Microphone"});

	muter.leaveMuted(original, true);
	CHECK(leftMuted(muter) == NameSet{"Microphone"});
	CHECK(lines.lastHolds("'Microphone' is to be left muted"));
	muter.leaveMuted(original, leave);
	muter.restore();
	CHECK(obs_source_muted(copy) == leave);
	CHECK(muted() == Names{});
}

TEST_CASE_METHOD(ObsFixture, "two sources with the same name are left muted apart", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	const OBSSourceAutoRelease effect =
		obs_source_create_private(obs_source_get_id(match.camera), "Effect", nullptr);
	const OBSSourceAutoRelease namesake = obs_source_create(kToneId, "Effect", nullptr, nullptr);
	match.scene.add(effect);
	match.scene.add(namesake);
	waitForFrame();
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	const std::vector<HeldSource> held = muter.held();
	CHECK(std::count_if(held.begin(), held.end(),
			    [](const HeldSource &source) { return source.name == "Effect"; }) == 2);

	const bool isPublic = GENERATE(false, true);
	CAPTURE(isPublic);
	leaveMuted(muter, isPublic ? namesake : effect);
	muter.restore();
	CHECK(obs_source_muted(effect) != isPublic);
	CHECK(obs_source_muted(namesake) == isPublic);
}

TEST_CASE_METHOD(ObsFixture, "what the user does to a source wins over leaving it muted", "[obs][mute]")
{
	const bool scripted = GENERATE(false, true);
	CAPTURE(scripted);
	const UiThread ui;
	const Match match;
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	const auto set = [&](std::initializer_list<bool> changes) {
		doOn(scripted, [&] {
			for (const bool mute : changes) {
				obs_source_set_muted(match.camera, mute);
			}
		});
	};
	Names expected;
	// The muter has not been told what comes before the press.
	SECTION("opened before it")
	{
		set({false});
		leaveMuted(muter, match.camera);
	}
	SECTION("opened and muted before it")
	{
		set({false, true});
		leaveMuted(muter, match.camera);
		expected = {"Camera"};
	}
	SECTION("opened after it")
	{
		leaveMuted(muter, match.camera);
		set({false});
	}
	SECTION("muted after it")
	{
		leaveMuted(muter, match.camera);
		set({true});
		// Theirs by now, so there is nothing to take back.
		leaveMuted(muter, match.camera, false);
		expected = {"Camera"};
	}
	CHECK(heldNames(muter) == NameSet{"Desktop", "Guest"});
	CHECK(obs_source_muted(match.camera) == !expected.empty());
	UiThread::runPasses();
	muter.poll();
	CHECK(heldNames(muter) == NameSet{"Desktop", "Guest"});
	CHECK(leftMuted(muter) == NameSet{});
	muter.restore();
	CHECK(muted() == expected);
}

TEST_CASE_METHOD(ObsFixture, "a source opened as it is muted to be left so stays open", "[obs][mute]")
{
	const bool scripted = GENERATE(false, true);
	CAPTURE(scripted);
	const UiThread ui;
	const Match match;
	const OBSSourceAutoRelease microphone = silence("Microphone");
	const OBSSourceAutoRelease copy = obs_source_duplicate(microphone, "Microphone", true);
	match.scene.add(copy);
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	std::thread script;
	bool openedByScript = false;
	const Answer answer(microphone, true, [&] {
		if (!scripted) {
			obs_source_set_muted(microphone, false);
			return;
		}
		// OBS opens the source and then waits to signal that, until this answer is over.
		script = std::thread([&] { obs_source_set_muted(microphone, false); });
		openedByScript = waitFor([&] { return !obs_source_muted(microphone); }, 10s);
	});
	leaveMuted(muter, microphone);
	if (scripted) {
		REQUIRE(script.joinable());
		script.join();
		REQUIRE(openedByScript);
	}
	CHECK_FALSE(obs_source_muted(microphone));
	UiThread::runPasses();
	muter.poll();
	CHECK_FALSE(obs_source_muted(microphone));
	CHECK(leftMuted(muter) == NameSet{});
	muter.restore();
	CHECK_FALSE(obs_source_muted(microphone));
	CHECK_FALSE(obs_source_muted(copy));
}

TEST_CASE_METHOD(ObsFixture, "only what is held muted can be left so", "[obs][mute]")
{
	const UiThread ui;
	Match match;
	const OBSSourceAutoRelease music = silence("Music");
	match.scene.add(music);
	obs_source_set_muted(music, true);
	const OBSSourceAutoRelease elsewhere = silence("Elsewhere");
	waitForFrame();
	const LogCounter lines("is to be %s when the replay ends");
	int saves = 0;
	ProgramMuter muter(kAirChannel, [&] { ++saves; });
	const std::string camera = obs_source_get_uuid(match.camera);
	const auto press = [&](const std::string &uuid) {
		const Names before = muted();
		for (const bool leave : {true, false}) {
			muter.leaveMuted(uuid, leave);
			CHECK(muted() == before);
			CHECK(leftMuted(muter) == NameSet{});
		}
	};

	press(camera);
	muter.start();
	SECTION("not another source")
	{
		press(obs_source_get_uuid(music));
		press(obs_source_get_uuid(elsewhere));
		press("no-such-source");
		press("");
	}
	SECTION("not one that was removed")
	{
		removeSource(match.camera);
		press(camera);
	}
	SECTION("not once the replay is over")
	{
		muter.restore();
		press(camera);
	}
	SECTION("not once the scene collection is gone")
	{
		muter.restore();
		muter.release();
		press(camera);
	}
	CHECK(lines.lines == 0);
	CHECK(saves == 0);
	muter.restore();
	CHECK(muted() == Names{"Music"});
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

TEST_CASE_METHOD(ObsFixture, "OBS's mute key does not keep a source muted after the replay", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();

	pressKey(match.camera, {"libobs.mute"});
	CHECK(UiThread::pendingPasses() == 0);
	CHECK(heldNames(muter) == NameSet{"Camera", "Desktop", "Guest"});
	SECTION("on its own")
	{
		muter.restore();
		CHECK(muted() == Names{});
		// Once nothing holds the source the same key does mute it.
		pressKey(match.camera, {"libobs.mute"});
		CHECK(muted() == Names{"Camera"});
	}
	SECTION("but the muter does when asked")
	{
		leaveMuted(muter, match.camera);
		muter.restore();
		CHECK(muted() == Names{"Camera"});
	}
}

TEST_CASE_METHOD(ObsFixture, "one key to mute and unmute opens a source that the replay muted", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();

	pressKey(match.camera, {"libobs.mute", "libobs.unmute"});
	CHECK(muted() == Names{"Desktop", "Guest"});
	CHECK(UiThread::pendingPasses() == 1);
	UiThread::runPasses();
	muter.poll();
	CHECK(muted() == Names{"Desktop", "Guest"});
	CHECK(heldNames(muter) == NameSet{"Desktop", "Guest"});
	muter.restore();
	CHECK(muted() == Names{});
}

// As a script or another plugin does, and OBS signals it even though nothing changes.
TEST_CASE_METHOD(ObsFixture, "a mute asked of a source that the replay muted keeps it muted", "[obs][mute]")
{
	const bool anotherThread = GENERATE(false, true);
	CAPTURE(anotherThread);
	const UiThread ui;
	const Match match;
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();

	doOn(anotherThread, [&] { obs_source_set_muted(match.camera, true); });
	CHECK(UiThread::pendingPasses() == 1);
	UiThread::runPasses();
	CHECK(muted() == Names{"Camera", "Desktop", "Guest"});
	CHECK(heldNames(muter) == NameSet{"Desktop", "Guest"});
	muter.restore();
	CHECK(muted() == Names{"Camera"});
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
	const std::string change = GENERATE("channel_change", "transition_start", "source_activate", "another canvas");
	CAPTURE(change);
	const bool byTransition = change == "transition_start";
	const bool onCanvas = change == "another canvas";
	const UiThread ui;
	const Match match;
	const Scene interval("Interval");
	const OBSSourceAutoRelease music = silence("Music");
	interval.add(music);
	const OBSSourceAutoRelease users = plainTransition("User's");
	showThrough(users, match.scene);
	const OBSSourceAutoRelease microphone = silence("Microphone");
	const Canvas vertical("Vertical");
	waitForFrame();
	ProgramMuter muter(kAirChannel, [] {});

	// Listens before the muter does, which is told once this returns.
	std::atomic<bool> signaling{false};
	signal_handler_t *signals = byTransition ? obs_source_get_signal_handler(users)
				    : onCanvas   ? obs_canvas_get_signal_handler(vertical.get())
						 : obs_get_signal_handler();
	const OBSSignal slow(
		signals, onCanvas ? "channel_change" : change.c_str(),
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
			} else if (onCanvas) {
				vertical.show(0, microphone);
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

TEST_CASE_METHOD(ObsFixture, "a source brought back by undo once the program was given back stays muted", "[obs][mute]")
{
	const UiThread ui;
	Match match;
	ProgramMuter muter(kAirChannel, [] {});
	muter.start();
	const OBSDataAutoRelease saved = removeSource(match.camera);
	muter.restore();
	match.camera = obs_load_source(saved);
	REQUIRE(muted() == Names{"Camera"});
	match.scene.add(match.camera);
	SECTION("as it went") {}
	SECTION("as the user muted it again, which nothing tells from that")
	{
		obs_source_set_muted(match.camera, false);
		obs_source_set_muted(match.camera, true);
	}
	muter.resume();
	CHECK(heldNames(muter) == NameSet{"Desktop", "Guest"});
	muter.restore();
	CHECK(muted() == Names{"Camera"});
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
	// Calls it with every allocation it makes failing in turn, and gives a new muter to each.
	const auto withEachFailing = [&](const std::function<void(ProgramMuter &)> &before,
					 void (*call)(ProgramMuter &),
					 const std::function<void(ProgramMuter &)> &after) {
		for (size_t skip = 0;; ++skip) {
			CAPTURE(skip);
			ProgramMuter muter(kAirChannel, [] {});
			before(muter);
			bool triggered = false;
			{
				// Nothing of the test's own may allocate in here.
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
	SECTION("at the start, with other canvases to listen to")
	{
		const Canvas vertical("Vertical");
		const Canvas square("Square");
		withEachFailing([](ProgramMuter &) {}, [](ProgramMuter &muter) { muter.start(); },
				[&](ProgramMuter &muter) {
					muter.poll();
					UiThread::runPasses();
					for (const Canvas *canvas : {&vertical, &square}) {
						canvas->show(0, match.desktop);
						CHECK(UiThread::pendingPasses() == 1);
						UiThread::runPasses();
						canvas->show(0, nullptr);
						UiThread::runPasses();
					}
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

TEST_CASE_METHOD(ObsFixture, "a lack of memory leaves a source muted in the end or not at all", "[obs][mute]")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this configuration");
	}
	const UiThread ui;
	const Match match;
	// In the preview, with only its copy on the program.
	const OBSSourceAutoRelease microphone = silence("Microphone");
	const OBSSourceAutoRelease copy = obs_source_duplicate(microphone, "Microphone", true);
	match.scene.add(copy);
	const std::string uuid = obs_source_get_uuid(microphone);
	bool failedOnce = false;
	bool triggered = true;
	SECTION("as it is asked for")
	{
		for (size_t skip = 0; triggered; ++skip) {
			CAPTURE(skip);
			ProgramMuter muter(kAirChannel, [] {});
			muter.start();
			{
				const AllocationFailure failure(skip);
				muter.leaveMuted(uuid, true);
				triggered = failure.triggered();
			}
			const bool done = leftMuted(muter) == NameSet{"Microphone"};
			failedOnce = failedOnce || !done;
			CHECK((done || triggered));
			CHECK(obs_source_muted(copy));
			muter.poll();
			muter.restore();
			CHECK(obs_source_muted(copy) == done);
			CHECK(muted() == (done ? Names{"Microphone"} : Names{}));
			obs_source_set_muted(copy, false);
			obs_source_set_muted(microphone, false);
		}
		CHECK(failedOnce);
	}
	SECTION("as the replay ends")
	{
		for (size_t skip = 0; triggered; ++skip) {
			CAPTURE(skip);
			ProgramMuter muter(kAirChannel, [] {});
			muter.start();
			muter.leaveMuted(uuid, true);
			{
				const AllocationFailure failure(skip);
				muter.restore();
				triggered = failure.triggered();
			}
			muter.poll();
			CHECK(obs_source_muted(copy));
			CHECK(muted() == Names{"Microphone"});
			obs_source_set_muted(copy, false);
			obs_source_set_muted(microphone, false);
		}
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
	const OBSSourceAutoRelease commentary = silence("Commentary");
	match.nested.add(commentary);
	ProgramMuter muter(kAirChannel, [] {});

	std::atomic<bool> stop{false};
	std::atomic<int> running{6};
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

	std::thread canvases([&] {
		while (!stop) {
			Canvas vertical("Vertical");
			vertical.show(0, microphone);
			std::this_thread::sleep_for(1ms);
			vertical.show(0, match.desktop);
			vertical.remove();
		}
		--running;
	});

	const auto end = std::chrono::steady_clock::now() + 1s;
	int airings = 0;
	bool allMuted = true;
	bool allNamed = true;
	bool allLeft = true;
	while (running > 0) {
		obs_source_set_muted(commentary, false);
		muter.start();
		leaveMuted(muter, commentary);
		allMuted = allMuted && obs_source_muted(match.camera) && obs_source_muted(match.guest) &&
			   obs_source_muted(match.desktop);
		// The desktop is being renamed.
		const NameSet names = heldNames(muter);
		allNamed = allNamed && names.contains("Camera") && names.contains("Guest");
		UiTasks::run();
		muter.poll();
		muter.walkAgain();
		muter.restore();
		allLeft = allLeft && obs_source_muted(commentary);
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
	canvases.join();
	CHECK(airings > 10);
	CHECK(allMuted);
	CHECK(allNamed);
	CHECK(allLeft);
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

TEST_CASE_METHOD(ObsFixture, "a source left muted on air stays so after a crash", "[obs][mute]")
{
	const UiThread ui;
	const bool asDuplicate = GENERATE(false, true);
	CAPTURE(asDuplicate);
	CollectionFile file;
	Names expected{"Camera"};
	{
		const Match match;
		int saves = 0;
		ProgramMuter muter(kAirChannel, [&] { ++saves; });
		muter.start();
		SECTION("before the first save")
		{
			leaveMuted(muter, match.camera);
			CHECK(saves == 1);
			file.save(muter);
		}
		SECTION("after a save that names it")
		{
			file.save(muter);
			REQUIRE(journalIn(file.data()) == Names{"Camera", "Desktop", "Guest"});
			leaveMuted(muter, match.camera);
			CHECK(saves == 1);
			muter.poll();
			CHECK(saves == 2);
			file.save(muter);
		}
		SECTION("unless that is taken back")
		{
			leaveMuted(muter, match.camera);
			file.save(muter);
			REQUIRE(journalIn(file.data()) == Names{"Desktop", "Guest"});
			leaveMuted(muter, match.camera, false);
			CHECK(saves == 2);
			file.save(muter);
			expected = {};
		}
		CHECK(journalIn(file.data()) ==
		      (expected.empty() ? Names{"Camera", "Desktop", "Guest"} : Names{"Desktop", "Guest"}));
		saves = 0;
		muter.poll();
		CHECK(saves == 0);
	}
	const std::vector<OBSSourceAutoRelease> sources = file.open(asDuplicate);
	REQUIRE(muted() == Names{"Camera", "Desktop", "Guest"});
	ProgramMuter muter(kAirChannel, [] {});
	muter.load(file.data());
	CHECK(muted() == expected);
}

TEST_CASE_METHOD(ObsFixture, "what the user does to a source left muted stays after a crash", "[obs][mute]")
{
	const UiThread ui;
	CollectionFile file;
	Names expected;
	{
		const Match match;
		int saves = 0;
		ProgramMuter muter(kAirChannel, [&] { ++saves; });
		// Once saved, nothing more is asked for.
		const auto savesIfAsked = [&] {
			saves = 0;
			muter.poll();
			if (saves == 0) {
				return false;
			}
			file.save(muter);
			saves = 0;
			muter.poll();
			CHECK(saves == 0);
			return true;
		};
		muter.start();
		leaveMuted(muter, match.camera);
		REQUIRE(savesIfAsked());
		REQUIRE(journalIn(file.data()) == Names{"Desktop", "Guest"});
		SECTION("when they open it")
		{
			obs_source_set_muted(match.camera, false);
			CHECK(savesIfAsked());
		}
		SECTION("when they open it while OBS saves")
		{
			file.save([&](obs_data_t *data) {
				doOn(true, [&] { obs_source_set_muted(match.camera, false); });
				muter.save(data);
			});
			CHECK(savesIfAsked());
		}
		SECTION("when they open it once the replay is over")
		{
			muter.restore();
			REQUIRE(savesIfAsked());
			obs_source_set_muted(match.camera, false);
			CHECK(savesIfAsked());
		}
		SECTION("when they open it and leave it muted for its copy")
		{
			const OBSSourceAutoRelease copy = obs_source_duplicate(match.camera, "Camera", true);
			match.scene.add(copy);
			muter.poll();
			obs_source_set_muted(match.camera, false);
			CHECK(savesIfAsked());
			leaveMuted(muter, match.camera);
			CHECK(savesIfAsked());
			expected = {"Camera"};
		}
		SECTION("when they open it once the replay is heard again")
		{
			muter.restore();
			REQUIRE(savesIfAsked());
			muter.resume();
			obs_source_set_muted(match.camera, false);
			CHECK(savesIfAsked());
		}
		SECTION("when they open it and mute it again")
		{
			obs_source_set_muted(match.camera, false);
			CHECK(savesIfAsked());
			obs_source_set_muted(match.camera, true);
			CHECK(savesIfAsked());
			expected = {"Camera"};
		}
		SECTION("when they do both before the muter hears of it")
		{
			obs_source_set_muted(match.camera, false);
			obs_source_set_muted(match.camera, true);
			CHECK_FALSE(savesIfAsked());
			expected = {"Camera"};
		}
	}
	const std::vector<OBSSourceAutoRelease> sources = file.open();
	ProgramMuter muter(kAirChannel, [] {});
	muter.load(file.data());
	CHECK(muted() == expected);
}

TEST_CASE_METHOD(ObsFixture, "a source left muted stays so when its collection ends", "[obs][mute]")
{
	const UiThread ui;
	tapeloop::obs::registerReplaySource({});
	const AirEvent event = GENERATE(AirEvent::CollectionChanging, AirEvent::ScriptingShutdown);
	CAPTURE(static_cast<int>(event));
	Plugin plugin;
	CollectionFile match;
	{
		const Match onAir;
		plugin.muter.start();
		leaveMuted(plugin.muter, onAir.camera);
		plugin.answer(event);
		CHECK(muted() == Names{"Camera"});
		plugin.save(match);
		plugin.answer(AirEvent::CollectionCleanup);
	}
	CHECK(journalIn(match.data()) == Names{});
	const std::vector<OBSSourceAutoRelease> sources = match.open();
	plugin.load(match.data());
	CHECK(muted() == Names{"Camera"});
	plugin.muter.start();
	CHECK(heldNames(plugin.muter) == NameSet{});
	plugin.muter.restore();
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
