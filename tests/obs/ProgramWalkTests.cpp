// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "../core/AllocationCounter.hpp"
#include "ObsFixture.hpp"
#include "ProgramScenes.hpp"
#include "TestPattern.hpp"

#include "obs/AirComposition.hpp"
#include "obs/ProgramWalk.hpp"

#include <catch2/catch_test_macros.hpp>
#include <obs.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <new>
#include <string>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::selectMutes;
using tapeloop::WalkedSource;
using tapeloop::obs::kAirChannel;
using tapeloop::obs::programSources;
using tapeloop::obs::walkedSource;
using tapeloop::test::Canvas;
using tapeloop::test::kTestPatternId;
using tapeloop::test::kToneId;
using tapeloop::test::ObsFixture;
using tapeloop::test::OnChannel;
using tapeloop::test::plainTransition;
using tapeloop::test::Scene;
using tapeloop::test::silence;
using tapeloop::test::waitFor;

namespace {

using Names = std::vector<std::string>;

// Holds a source active, as a capture does with a source that nothing shows.
class HeldActive {
public:
	explicit HeldActive(obs_source_t *source) : source_(source) { obs_source_inc_active(source_); }
	~HeldActive() { obs_source_dec_active(source_); }

	HeldActive(const HeldActive &) = delete;
	HeldActive &operator=(const HeldActive &) = delete;
	HeldActive(HeldActive &&) = delete;
	HeldActive &operator=(HeldActive &&) = delete;

private:
	obs_source_t *source_;
};

class GraphicsContext {
public:
	GraphicsContext() { obs_enter_graphics(); }
	~GraphicsContext() { obs_leave_graphics(); }

	GraphicsContext(const GraphicsContext &) = delete;
	GraphicsContext &operator=(const GraphicsContext &) = delete;
	GraphicsContext(GraphicsContext &&) = delete;
	GraphicsContext &operator=(GraphicsContext &&) = delete;
};

std::vector<WalkedSource> walk(uint32_t airChannel = kAirChannel)
{
	std::vector<WalkedSource> walked;
	for (const OBSSourceAutoRelease &source : programSources(airChannel)) {
		walked.push_back(walkedSource(source));
	}
	return walked;
}

Names namesOf(const std::vector<WalkedSource> &sources)
{
	Names names;
	for (const WalkedSource &source : sources) {
		names.push_back(source.name);
	}
	std::sort(names.begin(), names.end());
	return names;
}

bool contains(const Names &names, const char *name)
{
	return std::find(names.begin(), names.end(), name) != names.end();
}

} // namespace

TEST_CASE_METHOD(ObsFixture, "the walk finds what OBS mixes into the program", "[obs][mute]")
{
	const Scene match("Match");
	const Scene nested("Nested");
	const OBSSourceAutoRelease camera = silence("Camera");
	const OBSSourceAutoRelease guest = silence("Guest");
	const OBSSourceAutoRelease commentary = silence("Commentary");
	const OBSSourceAutoRelease hidden = silence("Hidden");
	const OBSSourceAutoRelease monitor = silence("Monitor");
	const OBSSourceAutoRelease trackless = silence("Trackless");
	const OBSSourceAutoRelease desktop = silence("Desktop");
	const OBSSourceAutoRelease last = silence("Last");
	const OBSSourceAutoRelease replay = silence("Replay");
	const OBSSourceAutoRelease offAir = silence("Off air");
	obs_source_set_monitoring_type(monitor, OBS_MONITORING_TYPE_MONITOR_ONLY);
	obs_source_set_audio_mixers(trackless, 0);

	match.add(camera);
	nested.add(guest);
	match.add(nested.source());
	match.addInGroup("Group", commentary);
	match.add(monitor);
	match.add(trackless);
	obs_sceneitem_t *hiddenItem = match.add(hidden);

	const OBSSourceAutoRelease transition = plainTransition("Program");
	obs_transition_set(transition, match.source());
	const OnChannel program(0, transition);
	const OnChannel globalDevice(3, desktop);
	const OnChannel lastChannel(MAX_CHANNELS - 1, last);
	const OnChannel air(kAirChannel, replay);

	REQUIRE(obs_source_active(hidden));
	obs_sceneitem_set_visible(hiddenItem, false);
	// A source with sound leaves its scene when OBS next mixes it.
	REQUIRE(waitFor([&] { return !obs_source_active(hidden); }, 10s));
	const HeldActive hiddenHeld(hidden);
	const HeldActive offAirHeld(offAir);
	REQUIRE(obs_source_active(hidden));
	REQUIRE(obs_source_active(offAir));

	const std::vector<WalkedSource> walked = walk();
	CHECK(namesOf(walked) == Names{"Camera", "Commentary", "Desktop", "Group", "Guest", "Last", "Match", "Monitor",
				       "Nested", "Program", "Trackless"});
	CHECK(namesOf(selectMutes(walked).toMute) == Names{"Camera", "Commentary", "Desktop", "Guest", "Last"});

	// The replay may be on any channel.
	const Names elsewhere = namesOf(walk(3));
	CHECK(contains(elsewhere, "Replay"));
	CHECK_FALSE(contains(elsewhere, "Desktop"));

	const Scene interval("Interval");
	const OBSSourceAutoRelease music = silence("Music");
	interval.add(music);
	REQUIRE(obs_transition_start(transition, OBS_TRANSITION_MODE_AUTO, 3600000, interval.source()));
	const Names both = namesOf(walk());
	CHECK(contains(both, "Camera"));
	CHECK(contains(both, "Music"));
}

TEST_CASE_METHOD(ObsFixture, "the walk finds what other canvases mix into the program", "[obs][mute]")
{
	const Scene match("Match");
	const Scene tall("Tall");
	const Scene nested("Nested");
	const OBSSourceAutoRelease camera = silence("Camera");
	const OBSSourceAutoRelease guest = silence("Guest");
	const OBSSourceAutoRelease music = silence("Music");
	const OBSSourceAutoRelease replay = silence("Replay");
	const OBSSourceAutoRelease held = silence("Held");
	const OBSSourceAutoRelease recorded = silence("Recorded");
	const OBSSourceAutoRelease dark = silence("Dark");
	match.add(camera);
	tall.add(camera);
	nested.add(guest);
	tall.add(nested.source());
	const OnChannel program(0, match.source());
	const OnChannel air(kAirChannel, replay);

	Canvas vertical("Vertical");
	vertical.show(0, tall.source());
	// Only the main canvas has the replay on that channel.
	vertical.show(kAirChannel, music);
	vertical.show(MAX_CHANNELS - 1, camera);
	const Canvas passive("Passive", MIX_AUDIO);
	passive.show(0, held);
	const Canvas device("Device", DEVICE);
	device.show(0, recorded);
	const Canvas withoutVideo("Without video", PROGRAM, false);
	withoutVideo.show(0, dark);
	REQUIRE(obs_source_active(recorded));
	REQUIRE(obs_source_active(dark));

	const std::vector<WalkedSource> walked = walk();
	CHECK(namesOf(walked) ==
	      Names{"Camera", "Camera", "Camera", "Guest", "Held", "Match", "Music", "Nested", "Tall"});
	CHECK(namesOf(selectMutes(walked).toMute) == Names{"Camera", "Guest", "Held", "Music"});

	// OBS goes on mixing one that was removed while someone holds it.
	const OBSCanvasAutoRelease holder = obs_canvas_get_ref(vertical.get());
	vertical.remove();
	CHECK(contains(namesOf(walk()), "Music"));
}

TEST_CASE_METHOD(ObsFixture, "a walk leaves no canvas behind", "[obs][mute]")
{
	const OBSSourceAutoRelease music = silence("Music");
	Canvas vertical("Vertical");
	vertical.show(0, music);
	const OBSWeakCanvasAutoRelease removed = obs_canvas_get_weak_canvas(vertical.get());
	REQUIRE(contains(namesOf(walk()), "Music"));
	vertical.remove();
	const OBSCanvasAutoRelease left = obs_weak_canvas_get_canvas(removed);
	CHECK(left == nullptr);
	CHECK(namesOf(walk()) == Names{});
}

TEST_CASE_METHOD(ObsFixture, "a walked source says what OBS does with its sound", "[obs][mute]")
{
	const OBSSourceAutoRelease source = obs_source_create(kToneId, "Microphone", nullptr, nullptr);
	REQUIRE(source);
	WalkedSource expected;
	expected.uuid = obs_source_get_uuid(source);
	expected.name = "Microphone";
	expected.kind = kToneId;
	expected.input = true;
	expected.audio = true;
	expected.mixers = 0xFF;
	CHECK(walkedSource(source) == expected);

	obs_source_set_audio_mixers(source, 0b101);
	expected.mixers = 0b101;
	CHECK(walkedSource(source) == expected);

	obs_source_set_muted(source, true);
	expected.muted = true;
	CHECK(walkedSource(source) == expected);

	obs_source_set_monitoring_type(source, OBS_MONITORING_TYPE_MONITOR_ONLY);
	expected.monitorOnly = true;
	CHECK(walkedSource(source) == expected);

	// Monitored and in the program too.
	obs_source_set_monitoring_type(source, OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT);
	expected.monitorOnly = false;
	CHECK(walkedSource(source) == expected);
}

TEST_CASE_METHOD(ObsFixture, "a walked source says what kind of source it is", "[obs][mute]")
{
	WalkedSource expected;
	SECTION("a private one without a name")
	{
		const OBSSourceAutoRelease source = obs_source_create_private(kToneId, nullptr, nullptr);
		REQUIRE(source);
		REQUIRE(obs_source_get_name(source) == nullptr);
		expected.uuid = obs_source_get_uuid(source);
		expected.kind = kToneId;
		expected.isPrivate = true;
		expected.input = true;
		expected.audio = true;
		expected.mixers = 0xFF;
		CHECK(walkedSource(source) == expected);
	}
	SECTION("one without sound")
	{
		const OBSSourceAutoRelease source = obs_source_create(kTestPatternId, "Pattern", nullptr, nullptr);
		REQUIRE(source);
		expected.uuid = obs_source_get_uuid(source);
		expected.name = "Pattern";
		expected.kind = kTestPatternId;
		expected.input = true;
		CHECK(walkedSource(source) == expected);
	}
	SECTION("a scene")
	{
		const Scene scene("Match");
		expected.uuid = obs_source_get_uuid(scene.source());
		expected.name = "Match";
		expected.kind = "scene";
		expected.composite = true;
		CHECK(walkedSource(scene.source()) == expected);
	}
}

TEST_CASE_METHOD(ObsFixture, "the walk leaves out what was removed", "[obs][mute]")
{
	const Scene match("Match");
	const Scene overlay("Overlay");
	const OBSSourceAutoRelease camera = silence("Camera");
	const OBSSourceAutoRelease guest = silence("Guest");
	const OBSSourceAutoRelease music = silence("Music");
	match.add(camera);
	const obs_sceneitem_t *guestItem = match.add(guest);
	overlay.add(music);
	const OnChannel program(0, match.source());
	const OnChannel over(7, overlay.source());
	REQUIRE(namesOf(walk()) == Names{"Camera", "Guest", "Match", "Music", "Overlay"});

	Names walked;
	bool guestInScene = false;
	bool overlayOnChannel = false;
	{
		// OBS takes what was removed out of its place when it draws the next frame, which
		// waits for this.
		const GraphicsContext graphics;
		obs_source_remove(guest);
		obs_source_remove(overlay.source());
		walked = namesOf(walk());
		guestInScene = obs_scene_find_source(obs_scene_from_source(match.source()), "Guest") == guestItem;
		const OBSSourceAutoRelease shown = obs_get_output_source(7);
		overlayOnChannel = shown.Get() == overlay.source();
	}
	CHECK(guestInScene);
	CHECK(overlayOnChannel);
	CHECK(walked == Names{"Camera", "Match"});
}

TEST_CASE_METHOD(ObsFixture, "a walk cut short by a lack of memory says so", "[obs][mute]")
{
	if (!tapeloop::test::kAllocationFailures) {
		SKIP("allocations cannot be made to fail in this configuration");
	}
	const Scene match("Match");
	const OBSSourceAutoRelease camera = silence("Camera");
	const OBSSourceAutoRelease guest = silence("Guest");
	const OBSSourceAutoRelease desktop = silence("Desktop");
	match.add(camera);
	match.add(guest);
	const OnChannel program(0, match.source());
	const OnChannel globalDevice(3, desktop);
	const OBSSourceAutoRelease music = silence("Music");
	const Canvas vertical("Vertical");
	vertical.show(0, music);

	for (size_t skip = 0;; ++skip) {
		CAPTURE(skip);
		size_t found = 0;
		bool threw = false;
		bool triggered = false;
		{
			// Nothing of the test's own may allocate in here.
			const tapeloop::test::AllocationFailure failure(skip);
			try {
				found = programSources(kAirChannel).size();
			} catch (const std::bad_alloc &) {
				threw = true;
			}
			triggered = failure.triggered();
		}
		CHECK(threw == triggered);
		if (!triggered) {
			CHECK(skip > 0);
			CHECK(found == 5);
			break;
		}
	}
}
