// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "../core/AllocationCounter.hpp"
#include "LogCounter.hpp"
#include "ObsFixture.hpp"
#include "ProgramScenes.hpp"
#include "TestPattern.hpp"
#include "UiTasks.hpp"

#include "obs/AirComposition.hpp"
#include "obs/ProgramMuter.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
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
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::obs::kAirChannel;
using tapeloop::obs::ProgramMuter;
using tapeloop::test::AllocationCounter;
using tapeloop::test::AllocationFailure;
using tapeloop::test::kToneId;
using tapeloop::test::LogCounter;
using tapeloop::test::ObsFixture;
using tapeloop::test::OnChannel;
using tapeloop::test::Scene;
using tapeloop::test::silence;
using tapeloop::test::UiTasks;
using tapeloop::test::waitFor;

namespace {

using Names = std::vector<std::string>;

// The UI thread, which runs what waits for it before it goes.
class UiThread {
public:
	UiThread() = default;
	~UiThread() { runPasses(); }

	UiThread(const UiThread &) = delete;
	UiThread &operator=(const UiThread &) = delete;
	UiThread(UiThread &&) = delete;
	UiThread &operator=(UiThread &&) = delete;

	// How many passes the changes of mute so far have asked for.
	static size_t pendingPasses()
	{
		obs_wait_for_destroy_queue();
		return UiTasks::pending();
	}
	static void runPasses()
	{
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
	}
};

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
	ProgramMuter muter(kAirChannel);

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
	CHECK_FALSE(muter.restore());
	CHECK(muted() == Names{"Music"});
	CHECK(unmutedLines.lines == 1);
	CHECK(unmutedLines.lastHolds("'Camera'"));
	CHECK(unmutedLines.lastHolds("'Guest'"));
	CHECK(unmutedLines.lastHolds("'Desktop'"));

	CHECK_FALSE(muter.restore());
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
	ProgramMuter muter(kAirChannel);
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
	ProgramMuter muter(kAirChannel);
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

TEST_CASE_METHOD(ObsFixture, "a copy made during the replay is given back too", "[obs][mute]")
{
	const UiThread ui;
	const Match match;
	ProgramMuter muter(kAirChannel);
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
	ProgramMuter muter(kAirChannel);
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
	ProgramMuter muter(kAirChannel);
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
	ProgramMuter muter(kAirChannel);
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
	ProgramMuter muter(kAirChannel);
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
	ProgramMuter muter(kAirChannel);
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
	ProgramMuter muter(kAirChannel);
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
	ProgramMuter muter(kAirChannel);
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
	ProgramMuter muter(kAirChannel);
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
	ProgramMuter muter(kAirChannel);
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
	auto muter = std::make_unique<ProgramMuter>(kAirChannel);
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
	ProgramMuter muter(kAirChannel);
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
			ProgramMuter muter(kAirChannel);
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
		ProgramMuter muter(kAirChannel);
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
	ProgramMuter muter(kAirChannel);

	std::atomic<bool> stop{false};
	std::atomic<int> running{3};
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
