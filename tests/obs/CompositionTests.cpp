// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "GraphicsRace.hpp"
#include "HoldingScene.hpp"
#include "LogCounter.hpp"
#include "ObsFixture.hpp"
#include "ShowingWatch.hpp"
#include "TestPattern.hpp"
#include "UiTasks.hpp"

#include "core/BufferSettings.hpp"
#include "core/OverlayLayout.hpp"
#include "obs/CaptureManager.hpp"
#include "obs/Composition.hpp"
#include "obs/OverlayOpacity.hpp"
#include "obs/ReplayView.hpp"
#include "obs/SettingsData.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <graphics/matrix4.h>
#include <obs.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

using tapeloop::BufferSettings;
using tapeloop::CanvasSize;
using tapeloop::kMaxOverlays;
using tapeloop::OverlayAnchor;
using tapeloop::OverlayBlend;
using tapeloop::OverlayFit;
using tapeloop::OverlayItem;
using tapeloop::OverlaySettings;
using tapeloop::obs::CaptureManager;
using tapeloop::obs::Composition;
using tapeloop::obs::kOverlayOpacityId;
using tapeloop::obs::kReplayViewId;
using tapeloop::obs::overlayTarget;
using tapeloop::obs::registerOverlayOpacity;
using tapeloop::obs::registerReplayView;
using tapeloop::test::createTestPattern;
using tapeloop::test::DroppingDraw;
using tapeloop::test::expires;
using tapeloop::test::HeldDestroyQueue;
using tapeloop::test::HoldingScene;
using tapeloop::test::NestedScene;
using tapeloop::test::ObsFixture;
using tapeloop::test::ShowingWatch;
using tapeloop::test::SlowDraw;
using tapeloop::test::UiTasks;
using tapeloop::test::waitFor;
using tapeloop::test::Watchdog;

namespace {

class QuietHost final : public tapeloop::obs::CaptureHost {
public:
	bool streamingActive() const override { return false; }
	bool recordingActive() const override { return false; }
	void requestSave() override {}
	std::string recordingFolder() const override { return {}; }
	std::string sceneCollectionName() const override { return "Tests"; }
	void buffersStopped() override {}
	uint64_t replayPlaying() const override { return 0; }
};

OverlayItem overlayOf(obs_source_t *source)
{
	OverlayItem item;
	item.uuid = obs_source_get_uuid(source);
	item.name = obs_source_get_name(source);
	item.width = 64;
	item.height = 36;
	return item;
}

// Bottom first. The scene owns them.
std::vector<obs_sceneitem_t *> itemsOf(obs_source_t *composition)
{
	std::vector<obs_sceneitem_t *> items;
	obs_scene_enum_items(
		obs_scene_from_source(composition),
		[](obs_scene_t *, obs_sceneitem_t *item, void *param) {
			static_cast<std::vector<obs_sceneitem_t *> *>(param)->push_back(item);
			return true;
		},
		&items);
	return items;
}

std::vector<obs_source_t *> sourcesOf(obs_source_t *composition)
{
	std::vector<obs_source_t *> sources;
	for (obs_sceneitem_t *item : itemsOf(composition)) {
		sources.push_back(obs_sceneitem_get_source(item));
	}
	return sources;
}

bool isMainScene(obs_source_t *source)
{
	struct Search {
		obs_source_t *source;
		bool found;
	} search{source, false};
	obs_enum_scenes(
		[](void *param, obs_source_t *scene) {
			auto &looking = *static_cast<Search *>(param);
			looking.found = looking.found || scene == looking.source;
			return true;
		},
		&search);
	return search.found;
}

// Puts a source on the program for as long as it lives, after a slow draw.
class SlowProgram {
public:
	explicit SlowProgram(obs_source_t *source)
	{
		obs_add_main_render_callback(SlowDraw::draw, &slow_);
		obs_set_output_source(0, source);
	}
	~SlowProgram()
	{
		obs_set_output_source(0, nullptr);
		obs_remove_main_render_callback(SlowDraw::draw, &slow_);
	}

	SlowProgram(const SlowProgram &) = delete;
	SlowProgram &operator=(const SlowProgram &) = delete;
	SlowProgram(SlowProgram &&) = delete;
	SlowProgram &operator=(SlowProgram &&) = delete;

	void waitForFrame() { slow_.waitForFrame(); }

private:
	SlowDraw slow_;
};

} // namespace

TEST_CASE_METHOD(ObsFixture, "an overlay is placed above the replay as its model says", "[obs][composition]")
{
	OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	OBSSourceAutoRelease logo = createTestPattern(100, 50, "Logo");
	const HoldingScene user{logo};
	Composition composition(replay);
	REQUIRE(composition.source());
	CHECK(obs_obj_is_private(composition.source()));
	CHECK_FALSE(isMainScene(composition.source()));

	OverlaySettings overlays;
	overlays.canvas = {640, 360};
	OverlayItem item = overlayOf(logo);
	item.anchor = OverlayAnchor::BottomRight;
	item.x = 10;
	item.y = 20;
	item.width = 160;
	item.height = 90;
	item.fit = OverlayFit::Fill;
	item.crop = {1, 2, 3, 4};
	item.blend = OverlayBlend::Additive;
	overlays.items.push_back(item);
	composition.setOverlays(overlays);
	composition.apply();

	const std::vector<obs_sceneitem_t *> items = itemsOf(composition.source());
	REQUIRE(items.size() == 2);
	CHECK(obs_sceneitem_get_source(items[0]) == replay.Get());
	obs_transform_info fitted = {};
	obs_sceneitem_get_info2(items[0], &fitted);
	CHECK(fitted.bounds_type == OBS_BOUNDS_SCALE_INNER);
	CHECK(fitted.bounds.x == 640.0f);
	CHECK(fitted.bounds.y == 360.0f);
	CHECK(fitted.pos.x == 320.0f);
	CHECK(fitted.pos.y == 180.0f);

	CHECK(obs_sceneitem_get_source(items[1]) == logo.Get());
	obs_transform_info info = {};
	obs_sceneitem_get_info2(items[1], &info);
	CHECK(info.pos.x == 630.0f);
	CHECK(info.pos.y == 340.0f);
	CHECK(info.alignment == (OBS_ALIGN_BOTTOM | OBS_ALIGN_RIGHT));
	CHECK(info.bounds_alignment == (OBS_ALIGN_BOTTOM | OBS_ALIGN_RIGHT));
	CHECK(info.bounds_type == OBS_BOUNDS_SCALE_OUTER);
	CHECK(info.bounds.x == 160.0f);
	CHECK(info.bounds.y == 90.0f);
	CHECK(info.crop_to_bounds);
	obs_sceneitem_crop crop = {};
	obs_sceneitem_get_crop(items[1], &crop);
	CHECK(crop.left == 1);
	CHECK(crop.top == 2);
	CHECK(crop.right == 3);
	CHECK(crop.bottom == 4);
	CHECK(obs_sceneitem_get_blending_mode(items[1]) == OBS_BLEND_ADDITIVE);

	// The box libobs draws the item in.
	matrix4 box = {};
	obs_sceneitem_get_box_transform(items[1], &box);
	CHECK(box.t.x == 470.0f);
	CHECK(box.t.y == 250.0f);
	CHECK(box.x.x == 160.0f);
	CHECK(box.y.y == 90.0f);
}

TEST_CASE_METHOD(ObsFixture, "a composition fits the replay to the canvas before any overlay is set",
		 "[obs][composition]")
{
	const OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	const Composition composition(replay);
	const std::vector<obs_sceneitem_t *> items = itemsOf(composition.source());
	REQUIRE(items.size() == 1);
	vec2 bounds = {};
	obs_sceneitem_get_bounds(items[0], &bounds);
	CHECK(bounds.x == 640.0f);
	CHECK(bounds.y == 360.0f);
	CHECK(obs_sceneitem_get_bounds_type(items[0]) == OBS_BOUNDS_SCALE_INNER);
}

TEST_CASE_METHOD(ObsFixture, "overlays stack in their order and hidden ones are left out", "[obs][composition]")
{
	OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	OBSSourceAutoRelease first = createTestPattern(64, 64, "First");
	OBSSourceAutoRelease second = createTestPattern(64, 64, "Second");
	OBSSourceAutoRelease third = createTestPattern(64, 64, "Third");
	const HoldingScene user{first, second, third};
	Composition composition(replay);

	OverlaySettings overlays;
	overlays.canvas = {640, 360};
	overlays.items = {overlayOf(first), overlayOf(second), overlayOf(third)};
	overlays.items[1].visible = false;
	composition.setOverlays(overlays);
	composition.apply();
	CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, first, third});

	overlays.items = {overlayOf(third), overlayOf(first), overlayOf(second)};
	composition.setOverlays(overlays);
	// Nothing changes before the next apply.
	CHECK(sourcesOf(composition.source()).size() == 3);
	composition.apply();
	CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, third, first, second});
	CHECK(composition.overlays() == overlays);
}

TEST_CASE_METHOD(ObsFixture, "only an overlay below full opacity is drawn through a source of its own",
		 "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	OBSSourceAutoRelease solid = createTestPattern(100, 50, "Solid");
	OBSSourceAutoRelease faded = createTestPattern(100, 50, "Faded");
	const HoldingScene user{solid, faded};
	Composition composition(replay);

	OverlaySettings overlays;
	overlays.canvas = {640, 360};
	overlays.items = {overlayOf(solid), overlayOf(faded)};
	for (OverlayItem &item : overlays.items) {
		item.anchor = OverlayAnchor::Center;
		item.width = 160;
		item.height = 90;
	}
	overlays.items[1].opacity = 60;
	composition.setOverlays(overlays);
	composition.apply();

	const std::vector<obs_sceneitem_t *> items = itemsOf(composition.source());
	REQUIRE(items.size() == 3);
	CHECK(obs_sceneitem_get_source(items[1]) == solid.Get());
	obs_source_t *translucent = obs_sceneitem_get_source(items[2]);
	CHECK(std::strcmp(obs_source_get_unversioned_id(translucent), kOverlayOpacityId) == 0);
	CHECK(obs_obj_is_private(translucent));
	CHECK(overlayTarget(translucent) == faded.Get());
	// Placed where the same overlay at full opacity is.
	matrix4 opaqueBox = {};
	matrix4 translucentBox = {};
	obs_sceneitem_get_box_transform(items[1], &opaqueBox);
	obs_sceneitem_get_box_transform(items[2], &translucentBox);
	CHECK(std::memcmp(&opaqueBox, &translucentBox, sizeof(matrix4)) == 0);

	OBSWeakSourceAutoRelease weakTranslucent = obs_source_get_weak_source(translucent);
	overlays.items[1].opacity = 100;
	composition.setOverlays(overlays);
	composition.apply();
	CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, solid, faded});
	CHECK(expires(weakTranslucent));
}

TEST_CASE_METHOD(ObsFixture, "overlays that only move keep their scene items", "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	OBSSourceAutoRelease solid = createTestPattern(100, 50, "Solid");
	OBSSourceAutoRelease faded = createTestPattern(100, 50, "Faded");
	const HoldingScene user{solid, faded};
	Composition composition(replay);

	OverlaySettings overlays;
	overlays.canvas = {640, 360};
	overlays.items = {overlayOf(solid), overlayOf(faded)};
	overlays.items[1].opacity = 60;
	composition.setOverlays(overlays);
	composition.apply();
	const std::vector<obs_sceneitem_t *> before = itemsOf(composition.source());
	REQUIRE(before.size() == 3);
	OBSWeakSourceAutoRelease weakTranslucent = obs_source_get_weak_source(obs_sceneitem_get_source(before[2]));

	overlays.items[0].x = 40;
	overlays.items[1].width = 128;
	overlays.items[1].blend = OverlayBlend::Screen;
	composition.setOverlays(overlays);
	composition.apply();
	CHECK(itemsOf(composition.source()) == before);
	CHECK_FALSE(obs_weak_source_expired(weakTranslucent));
	vec2 position = {};
	obs_sceneitem_get_pos(before[1], &position);
	CHECK(position.x == 40.0f);
	vec2 bounds = {};
	obs_sceneitem_get_bounds(before[2], &bounds);
	CHECK(bounds.x == 128.0f);
	CHECK(obs_sceneitem_get_blending_mode(before[2]) == OBS_BLEND_SCREEN);

	for (const int32_t opacity : {50, 0, 99}) {
		overlays.items[1].opacity = opacity;
		composition.setOverlays(overlays);
		composition.apply();
		CHECK(itemsOf(composition.source()) == before);
		CHECK_FALSE(obs_weak_source_expired(weakTranslucent));
	}
}

TEST_CASE_METHOD(ObsFixture, "an edit of one overlay keeps the scene items of the others", "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	const OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	const OBSSourceAutoRelease solid = createTestPattern(100, 50, "Solid");
	const OBSSourceAutoRelease faded = createTestPattern(100, 50, "Faded");
	const OBSSourceAutoRelease content = createTestPattern(64, 64, "Content");
	// OBS shows and hides a scene as it does a source with audio.
	const NestedScene board(content);
	const OBSSourceAutoRelease edited = createTestPattern(100, 50, "Edited");
	const HoldingScene user{solid, faded, edited};
	Composition composition(replay);

	OverlaySettings overlays;
	overlays.canvas = {640, 360};
	overlays.items = {overlayOf(solid), overlayOf(edited), overlayOf(faded), overlayOf(board.source())};
	overlays.items[2].opacity = 60;
	const auto apply = [&] {
		composition.setOverlays(overlays);
		composition.apply();
		return itemsOf(composition.source());
	};
	const std::vector<obs_sceneitem_t *> before = apply();
	REQUIRE(before.size() == 5);
	// As the editor's preview does.
	obs_source_inc_showing(composition.source());
	const ShowingWatch others(composition.source(), {solid, faded, board.source()});
	const auto othersKept = [&](const std::vector<obs_sceneitem_t *> &items) {
		return items.size() == 5 && items[0] == before[0] && items[1] == before[1] && items[3] == before[3] &&
		       items[4] == before[4];
	};

	std::vector<obs_sceneitem_t *> items;
	{
		// Nor is the edited one hidden for a moment.
		const ShowingWatch itself(composition.source(), {edited});
		for (const int32_t opacity : {70, 100}) {
			overlays.items[1].opacity = opacity;
			items = apply();
			CHECK(othersKept(items));
			obs_source_t *source = obs_sceneitem_get_source(items.at(2));
			CHECK(overlayTarget(source) == edited.Get());
			CHECK((source == edited.Get()) == (opacity == 100));
		}
		CHECK(itself.gaps() == 0);
	}

	overlays.items[1].visible = false;
	CHECK(apply() == std::vector<obs_sceneitem_t *>{before[0], before[1], before[3], before[4]});
	CHECK_FALSE(obs_source_showing(edited));
	overlays.items[1].visible = true;
	items = apply();
	CHECK(othersKept(items));
	CHECK(obs_sceneitem_get_source(items[2]) == edited.Get());
	CHECK(obs_source_showing(edited));

	std::swap(overlays.items[0], overlays.items[3]);
	CHECK(apply() == std::vector<obs_sceneitem_t *>{before[0], before[4], items[2], before[3], before[1]});
	std::swap(overlays.items[0], overlays.items[3]);
	CHECK(apply() == items);
	overlays.items.erase(overlays.items.begin() + 1);
	CHECK(apply() == std::vector<obs_sceneitem_t *>{before[0], before[1], before[3], before[4]});

	CHECK(others.gaps() == 0);
	obs_source_dec_showing(composition.source());
}

TEST_CASE_METHOD(ObsFixture, "a hidden overlay is neither shown nor active", "[obs][composition]")
{
	const OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	const OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	const OBSSourceAutoRelease content = createTestPattern(64, 64, "Content");
	const NestedScene board(content);
	const OBSSourceAutoRelease tone = obs_source_create(tapeloop::test::kToneId, "Tone", nullptr, nullptr);
	REQUIRE(tone);
	const HoldingScene user{logo, tone};
	OverlaySettings overlays;
	overlays.canvas = {640, 360};
	overlays.items = {overlayOf(logo), overlayOf(board.source()), overlayOf(tone)};
	Composition composition(replay);
	composition.setOverlays(overlays);
	composition.apply();
	const bool onAir = GENERATE(false, true);
	CAPTURE(onAir);
	if (onAir) {
		obs_set_output_source(0, composition.source());
	} else {
		obs_source_inc_showing(composition.source());
	}

	for (size_t i = 0; i < overlays.items.size(); ++i) {
		CAPTURE(i);
		const OBSSourceAutoRelease source = obs_get_source_by_uuid(overlays.items[i].uuid.c_str());
		CHECK(obs_source_showing(source));
		CHECK(obs_source_active(source) == onAir);
		overlays.items[i].visible = false;
		composition.setOverlays(overlays);
		composition.apply();
		CHECK_FALSE(obs_source_showing(source));
		CHECK_FALSE(obs_source_active(source));
		overlays.items[i].visible = true;
		composition.setOverlays(overlays);
		composition.apply();
		CHECK(obs_source_showing(source));
	}

	if (onAir) {
		obs_set_output_source(0, nullptr);
	} else {
		obs_source_dec_showing(composition.source());
	}
}

TEST_CASE_METHOD(ObsFixture, "overlays of one source each keep their scene item", "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	const OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	const OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	const HoldingScene user{logo};
	Composition composition(replay);
	OverlaySettings overlays;
	overlays.canvas = {640, 360};
	overlays.items = {overlayOf(logo), overlayOf(logo), overlayOf(logo), overlayOf(logo)};
	overlays.items[1].opacity = 30;
	overlays.items[2].opacity = 60;
	composition.setOverlays(overlays);
	composition.apply();
	const std::vector<obs_sceneitem_t *> before = itemsOf(composition.source());
	REQUIRE(before.size() == 5);
	CHECK(obs_sceneitem_get_source(before[2]) != obs_sceneitem_get_source(before[3]));

	overlays.items[3].opacity = 80;
	composition.setOverlays(overlays);
	composition.apply();
	const std::vector<obs_sceneitem_t *> after = itemsOf(composition.source());
	REQUIRE(after.size() == 5);
	CHECK(std::equal(before.begin(), before.end() - 1, after.begin()));
	CHECK(overlayTarget(obs_sceneitem_get_source(after[4])) == logo.Get());
	CHECK(obs_sceneitem_get_source(after[4]) != logo.Get());
}

TEST_CASE_METHOD(ObsFixture, "of two overlays of a source, the one shown is drawn at its own opacity",
		 "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	const OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	const OBSSourceAutoRelease logo = createTestPattern(100, 50, "Logo");
	const HoldingScene user{logo};
	Composition composition(replay);
	OverlaySettings overlays;
	overlays.canvas = {640, 360};
	overlays.items = {overlayOf(logo), overlayOf(logo)};
	overlays.items[1].opacity = 50;
	overlays.items[1].visible = false;
	composition.setOverlays(overlays);
	composition.apply();
	CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, logo});

	std::swap(overlays.items[0].visible, overlays.items[1].visible);
	composition.setOverlays(overlays);
	composition.apply();
	const std::vector<obs_source_t *> sources = sourcesOf(composition.source());
	REQUIRE(sources.size() == 2);
	CHECK(sources[1] != logo.Get());
	CHECK(overlayTarget(sources[1]) == logo.Get());
	const OBSDataAutoRelease settings = obs_source_get_settings(sources[1]);
	CHECK(obs_data_get_int(settings, "opacity") == 50);
}

TEST_CASE_METHOD(ObsFixture, "an overlay below full opacity whose source OBS removes is let go of",
		 "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	OBSSourceAutoRelease faded = createTestPattern(64, 64, "Faded");
	HoldingScene user{faded};
	OBSWeakSourceAutoRelease weak = obs_source_get_weak_source(faded);
	Composition composition(replay);

	OverlaySettings overlays;
	overlays.canvas = {640, 360};
	overlays.items = {overlayOf(faded)};
	overlays.items[0].opacity = 30;
	composition.setOverlays(overlays);
	composition.apply();
	REQUIRE(sourcesOf(composition.source()).size() == 2);

	user.remove(faded);
	obs_source_remove(faded);
	faded = nullptr;
	// As OBS waits before it looks for what a collection left behind. The source of its own
	// lets go of it as libobs destroys that.
	obs_wait_for_destroy_queue();
	CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay});
	CHECK(expires(weak));
}

TEST_CASE_METHOD(ObsFixture, "an overlay of a source the collection does not have is left out", "[obs][composition]")
{
	OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	OBSSourceAutoRelease silence = obs_source_create(tapeloop::test::kSilenceId, "Silence", nullptr, nullptr);
	REQUIRE(silence);
	registerReplayView("Replay view");
	const OBSSourceAutoRelease view = obs_source_create(kReplayViewId, "View", nullptr, nullptr);
	REQUIRE(view);
	const HoldingScene user{logo, silence, view};
	Composition composition(replay);
	const tapeloop::test::LogCounter said("is not in the scenes of this scene collection");

	OverlaySettings overlays;
	overlays.canvas = {640, 360};
	OverlayItem gone;
	gone.uuid = "9f1c0a7e-0000-4000-8000-000000000002";
	gone.name = "Gone";
	// Neither the composition itself, a source without video nor a replay view can be an
	// overlay.
	OverlayItem itself;
	itself.uuid = obs_source_get_uuid(composition.source());
	// libobs alone would read past an empty key and take the longer one for the logo.
	OverlayItem empty;
	empty.name = "Empty";
	OverlayItem longer = overlayOf(logo);
	longer.uuid += "0";
	overlays.items = {gone, overlayOf(silence), itself, empty, longer, overlayOf(view), overlayOf(logo)};
	composition.setOverlays(overlays);
	composition.apply();
	CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, logo});
	CHECK(said.lines == 6);

	// Nothing changed, so nothing is built or said again.
	composition.apply();
	CHECK(said.lines == 6);
}

TEST_CASE_METHOD(ObsFixture, "a missing overlay is logged once while it stays missing", "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	OBSSourceAutoRelease score = createTestPattern(64, 64, "Score");
	HoldingScene user{logo, score};
	const OBSDataAutoRelease saved = obs_save_source(score);
	Composition composition(replay);
	const tapeloop::test::LogCounter said("is not in the scenes of this scene collection");

	OverlaySettings overlays;
	overlays.canvas = {640, 360};
	overlays.items = {overlayOf(score), overlayOf(logo)};
	const auto apply = [&composition, &overlays] {
		composition.setOverlays(overlays);
		composition.apply();
	};
	apply();
	CHECK(said.lines == 0);

	user.remove(score);
	obs_source_remove(score);
	score = nullptr;
	obs_wait_for_destroy_queue();
	apply();
	CHECK(said.lines == 1);
	CHECK(said.lastHolds("'Score'"));

	SECTION("whatever changes in the overlays")
	{
		for (OverlayItem &item : overlays.items) {
			for (const int32_t opacity : {99, 40, 100}) {
				item.opacity = opacity;
				apply();
			}
			item.x += 10;
			apply();
		}
		CHECK(said.lines == 1);
		overlays.items[1].visible = false;
		apply();
		overlays.items[1].visible = true;
		apply();
		CHECK(said.lines == 1);
		std::swap(overlays.items[0], overlays.items[1]);
		apply();
		CHECK(said.lines == 1);
		REQUIRE(ObsFixture::resetCanvas({.width = 1280, .height = 720}) == OBS_VIDEO_SUCCESS);
		apply();
		CHECK(said.lines == 1);
		CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, logo});
	}
	SECTION("hidden and shown again itself")
	{
		overlays.items[0].visible = false;
		apply();
		overlays.items[0].visible = true;
		apply();
		CHECK(said.lines == 1);
	}
	SECTION("in more than one overlay")
	{
		overlays.items.push_back(overlays.items[0]);
		apply();
		CHECK(said.lines == 1);
	}
	SECTION("and again once it came back, with another overlay of it hidden")
	{
		overlays.items.push_back(overlays.items[0]);
		overlays.items[2].visible = false;
		apply();
		score = obs_load_source(saved);
		user.add(score);
		apply();
		CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, score, logo});
		CHECK(said.lines == 1);

		user.remove(score);
		obs_source_remove(score);
		score = nullptr;
		obs_wait_for_destroy_queue();
		apply();
		CHECK(said.lines == 2);
	}
	SECTION("and again once the overlays were without it")
	{
		const OverlayItem missing = overlays.items[0];
		overlays.items.erase(overlays.items.begin());
		apply();
		overlays.items.push_back(missing);
		apply();
		CHECK(said.lines == 2);
	}
}

TEST_CASE_METHOD(ObsFixture, "missing overlays with only a name are logged once each", "[obs][composition]")
{
	OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	const HoldingScene user{logo};
	Composition composition(replay);
	const tapeloop::test::LogCounter said("is not in the scenes of this scene collection");

	OverlaySettings overlays;
	OverlayItem clock;
	clock.name = "Clock";
	OverlayItem score;
	score.name = "Score";
	overlays.items = {clock, overlayOf(logo)};
	composition.setOverlays(overlays);
	composition.apply();
	CHECK(said.lines == 1);
	CHECK(said.lastHolds("'Clock'"));

	overlays.items.push_back(score);
	composition.setOverlays(overlays);
	composition.apply();
	CHECK(said.lines == 2);
	CHECK(said.lastHolds("'Score'"));

	overlays.items[1].visible = false;
	composition.setOverlays(overlays);
	composition.apply();
	CHECK(said.lines == 2);
}

TEST_CASE_METHOD(ObsFixture, "a scene with a replay view is left out of the overlays while it holds one",
		 "[obs][composition]")
{
	registerReplayView("Replay view");
	OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	const HoldingScene user{logo};
	const OBSSourceAutoRelease view = obs_source_create(kReplayViewId, "View", nullptr, nullptr);
	REQUIRE(view);
	const OBSSceneAutoRelease board = obs_scene_create("Board");
	obs_source_t *boardSource = obs_scene_get_source(board);
	const NestedScene outer(boardSource);
	Composition composition(replay);
	const tapeloop::test::LogCounter said("has a replay view in it");

	OverlaySettings overlays;
	overlays.canvas = {640, 360};
	overlays.items = {overlayOf(boardSource), overlayOf(outer.source()), overlayOf(logo)};
	composition.setOverlays(overlays);
	composition.apply();
	CHECK(sourcesOf(composition.source()) ==
	      std::vector<obs_source_t *>{replay, boardSource, outer.source(), logo});
	CHECK(said.lines == 0);

	obs_sceneitem_t *item = obs_scene_add(board, view);
	composition.apply();
	CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, logo});
	CHECK(said.lines == 2);
	CHECK(composition.overlays() == overlays);

	obs_sceneitem_remove(item);
	composition.apply();
	CHECK(sourcesOf(composition.source()) ==
	      std::vector<obs_source_t *>{replay, boardSource, outer.source(), logo});
	obs_source_remove(boardSource);
}

TEST_CASE_METHOD(ObsFixture, "a scene with a replay view keeps its saved overlay", "[obs][composition]")
{
	registerReplayView("Replay view");
	const OBSSourceAutoRelease view = obs_source_create(kReplayViewId, "View", nullptr, nullptr);
	REQUIRE(view);
	const OBSSceneAutoRelease board = obs_scene_create("Board");
	REQUIRE(obs_scene_add(board, view));
	// The UUID it had before its collection was duplicated.
	const OBSDataAutoRelease collection = obs_data_create_from_json(R"({"tapeloop": {"version": 1,
		"overlays": {"items": [{"uuid": "9f1c0a7e-0000-4000-8000-000000000007", "name": "Board"}]}}})");
	REQUIRE(collection);

	QuietHost host;
	CaptureManager manager(host);
	manager.load(collection);
	const OBSDataAutoRelease saved = obs_data_create();
	manager.save(saved);
	manager.load(saved);
	const OverlaySettings &got = manager.settings().overlays;
	REQUIRE(got.items.size() == 1);
	CHECK(got.items[0].uuid == obs_source_get_uuid(obs_scene_get_source(board)));
	CHECK(got.items[0].name == "Board");
	obs_source_remove(obs_scene_get_source(board));
}

TEST_CASE_METHOD(ObsFixture, "an overlay whose source OBS removes is let go of", "[obs][composition]")
{
	OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	OBSSourceAutoRelease kept = createTestPattern(64, 64, "Kept");
	OBSSourceAutoRelease removed = createTestPattern(64, 64, "Removed");
	HoldingScene user{kept, removed};
	OBSWeakSourceAutoRelease weak = obs_source_get_weak_source(removed);
	Composition composition(replay);

	OverlaySettings overlays;
	overlays.canvas = {640, 360};
	overlays.items = {overlayOf(removed), overlayOf(kept)};
	composition.setOverlays(overlays);
	composition.apply();
	REQUIRE(sourcesOf(composition.source()).size() == 3);

	user.remove(removed);
	obs_source_remove(removed);
	removed = nullptr;
	obs_wait_for_destroy_queue();
	CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, kept});
	CHECK(obs_weak_source_expired(weak));
	// The model keeps it, for the next save to drop.
	CHECK(composition.overlays() == overlays);
}

TEST_CASE_METHOD(ObsFixture, "an overlay whose removed source is back shows again", "[obs][composition]")
{
	OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	HoldingScene user{logo};
	const OBSDataAutoRelease saved = obs_save_source(logo);
	Composition composition(replay);
	OverlaySettings overlays;
	overlays.items = {overlayOf(logo)};
	composition.setOverlays(overlays);
	composition.apply();
	REQUIRE(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, logo});

	user.remove(logo);
	obs_source_remove(logo);
	logo = nullptr;
	obs_wait_for_destroy_queue();
	// As OBS brings it back when its removal is undone, with the UUID it had.
	logo = obs_load_source(saved);
	user.add(logo);
	composition.apply();
	CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, logo});
}

TEST_CASE_METHOD(ObsFixture, "an overlay whose source the user deletes is left out until it is undone",
		 "[obs][composition]")
{
	OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	const std::string uuid = obs_source_get_uuid(logo);
	const OBSDataAutoRelease saved = obs_save_source(logo);
	const OBSWeakSourceAutoRelease weakLogo = obs_source_get_weak_source(logo);
	HoldingScene first({logo}, "First");
	HoldingScene last({logo}, "Last");
	Composition composition(replay);
	const tapeloop::test::LogCounter said("is not in the scenes of this scene collection");
	OverlaySettings overlays;
	overlays.items = {overlayOf(logo)};
	composition.setOverlays(overlays);
	composition.apply();
	const std::vector<obs_sceneitem_t *> before = itemsOf(composition.source());
	REQUIRE(before.size() == 2);

	// Another scene still has it.
	first.remove(logo);
	composition.apply();
	CHECK(itemsOf(composition.source()) == before);
	CHECK(said.lines == 0);

	last.remove(logo);
	logo = nullptr;
	obs_wait_for_destroy_queue();
	// Only the composition holds it now, until it is next applied.
	REQUIRE_FALSE(obs_weak_source_expired(weakLogo));
	CHECK(itemsOf(composition.source()) == before);

	SECTION("after the composition let go of it")
	{
		composition.apply();
		CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay});
		CHECK(composition.overlays() == overlays);
		CHECK(said.lines == 1);
		CHECK(said.lastHolds("'Logo'"));
		obs_wait_for_destroy_queue();
		CHECK(expires(weakLogo));
		CHECK_FALSE(OBSSourceAutoRelease(obs_get_source_by_name("Logo")));

		// OBS makes it again as it was saved.
		logo = obs_load_source(saved);
		REQUIRE(logo);
		CHECK(obs_source_get_uuid(logo) == uuid);
		last.add(logo);
		composition.apply();
		CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, logo});
	}
	SECTION("while the composition holds it")
	{
		logo = obs_get_source_by_name("Logo");
		REQUIRE(logo);
		last.add(logo);
		composition.apply();
		CHECK(itemsOf(composition.source()) == before);
	}
	SECTION("while something else holds it")
	{
		logo = obs_get_source_by_name("Logo");
		REQUIRE(logo);
		composition.apply();
		CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay});
		last.add(logo);
		composition.apply();
		CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, logo});
	}
}

TEST_CASE_METHOD(ObsFixture, "an overlay shows while its source is anywhere in the user's scenes", "[obs][composition]")
{
	OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	// Listed before and after the scenes the sections put the logo in.
	const HoldingScene other({}, "Other");
	HoldingScene user({}, "User");
	Composition composition(replay);
	OverlaySettings overlays;
	overlays.items = {overlayOf(logo)};
	const auto shows = [&] {
		composition.setOverlays(overlays);
		composition.apply();
		return sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, logo};
	};
	REQUIRE_FALSE(shows());

	SECTION("in a hidden item")
	{
		obs_sceneitem_set_visible(user.add(logo), false);
		CHECK(shows());
		user.remove(logo);
		CHECK_FALSE(shows());
	}
	SECTION("in a group")
	{
		obs_sceneitem_t *group = obs_scene_add_group(user.scene(), "Group");
		REQUIRE(group);
		CHECK_FALSE(shows());
		obs_sceneitem_t *item = user.add(logo);
		obs_sceneitem_group_add_item(group, item);
		CHECK(shows());
		// As OBS deletes a group: its items go with it, and nothing marks them.
		const OBSSourceAutoRelease held = obs_source_get_ref(obs_sceneitem_get_source(group));
		obs_sceneitem_remove(group);
		CHECK_FALSE(shows());
		obs_source_remove(held);
	}
	SECTION("in a nested scene")
	{
		// Scenes of a canvas are the user's by themselves, so the logo is in the one
		// that is nested in a group of the other.
		HoldingScene inner({logo}, "Inner");
		obs_sceneitem_t *group = obs_scene_add_group(user.scene(), "Group");
		REQUIRE(group);
		obs_sceneitem_group_add_item(group, user.add(inner.source()));
		CHECK(shows());
		inner.remove(logo);
		CHECK_FALSE(shows());
		inner.add(logo);
		CHECK(shows());
		// The other scene has it until OBS next draws or ticks that one.
		obs_source_remove(inner.source());
		CHECK_FALSE(shows());
	}
	SECTION("in a scene of another canvas")
	{
		obs_video_info video = {};
		REQUIRE(obs_get_video_info(&video));
		OBSCanvasAutoRelease canvas = obs_canvas_create("Vertical", &video, 0);
		REQUIRE(canvas);
		{
			const OBSSceneAutoRelease scene = obs_canvas_scene_create(canvas, "Upright");
			REQUIRE(scene);
			obs_scene_add(scene, logo);
			CHECK(shows());
			obs_source_remove(obs_scene_get_source(scene));
			CHECK_FALSE(shows());
		}
		obs_canvas_remove(canvas);
	}
	SECTION("as a scene of the user's, which needs no other")
	{
		HoldingScene board({}, "Board");
		overlays.items = {overlayOf(board.source())};
		composition.setOverlays(overlays);
		composition.apply();
		CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, board.source()});
	}
}

TEST_CASE_METHOD(ObsFixture, "an overlay whose source is only in what is not the user's is left out",
		 "[obs][composition]")
{
	OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	OBSSourceAutoRelease score = createTestPattern(64, 64, "Score");
	HoldingScene user{score};
	Composition composition(replay);

	// Studio mode shows a private copy of a scene.
	const OBSSceneAutoRelease copy = obs_scene_create_private("Copy");
	obs_scene_add(copy, logo);
	// The other composition is the editor's, which holds what it shows.
	const OBSSourceAutoRelease placeholder = createTestPattern(320, 180, "Placeholder");
	Composition preview(placeholder);
	OverlaySettings overlays;
	overlays.items = {overlayOf(logo), overlayOf(score)};
	const OBSSceneAutoRelease removed = obs_scene_create("Removed");
	obs_scene_add(removed, logo);
	preview.setOverlays(overlays);
	preview.apply();
	REQUIRE(sourcesOf(preview.source()).size() == 3);
	obs_source_remove(obs_scene_get_source(removed));

	composition.setOverlays(overlays);
	composition.apply();
	CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, score});
	preview.apply();
	CHECK(sourcesOf(preview.source()) == std::vector<obs_source_t *>{placeholder, score});
}

TEST_CASE_METHOD(ObsFixture, "an overlay that OBS drops as it draws shows again once its source is back",
		 "[obs][composition]")
{
	OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	HoldingScene user{logo};
	const OBSDataAutoRelease saved = obs_save_source(logo);
	Composition composition(replay);
	OverlaySettings overlays;
	overlays.items = {overlayOf(logo)};
	composition.setOverlays(overlays);
	composition.apply();
	obs_set_output_source(0, composition.source());

	{
		// OBS drops the item before the composition's own task runs.
		const HeldDestroyQueue held;
		user.remove(logo);
		obs_source_remove(logo);
		REQUIRE(waitFor([&] { return sourcesOf(composition.source()).size() == 1; }, std::chrono::seconds(5)));
	}
	logo = nullptr;
	obs_wait_for_destroy_queue();
	logo = obs_load_source(saved);
	user.add(logo);
	composition.apply();
	CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, logo});
	obs_set_output_source(0, nullptr);
}

TEST_CASE_METHOD(ObsFixture, "a composition can go before the overlay of a removed source is let go of",
		 "[obs][composition]")
{
	OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	HoldingScene user{logo};
	const OBSWeakSourceAutoRelease weakReplay = obs_source_get_weak_source(replay);
	const OBSWeakSourceAutoRelease weakLogo = obs_source_get_weak_source(logo);
	{
		const HeldDestroyQueue held;
		Composition composition(replay);
		OverlaySettings overlays;
		overlays.items = {overlayOf(logo)};
		composition.setOverlays(overlays);
		composition.apply();
		user.remove(logo);
		obs_source_remove(logo);
		// Nothing is let go of while OBS says it removes the source.
		CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, logo});
		composition.destroy();
	}
	obs_wait_for_destroy_queue();
	replay = nullptr;
	logo = nullptr;
	CHECK(expires(weakReplay));
	CHECK(obs_weak_source_expired(weakLogo));
}

TEST_CASE_METHOD(ObsFixture, "a destroyed composition lets go of the replay and every overlay", "[obs][composition]")
{
	OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	HoldingScene user{logo};
	OBSWeakSourceAutoRelease weakReplay = obs_source_get_weak_source(replay);
	OBSWeakSourceAutoRelease weakLogo = obs_source_get_weak_source(logo);
	Composition composition(replay);
	OverlaySettings overlays;
	overlays.items = {overlayOf(logo)};
	composition.setOverlays(overlays);
	composition.apply();

	composition.destroy();
	CHECK(composition.source() == nullptr);
	replay = nullptr;
	user.remove(logo);
	logo = nullptr;
	CHECK(expires(weakReplay));
	CHECK(expires(weakLogo));

	// Nothing is left to do for a source removed later.
	OBSSourceAutoRelease other = createTestPattern(64, 64, "Other");
	obs_source_remove(other);
	obs_wait_for_destroy_queue();
	composition.apply();
	CHECK(composition.source() == nullptr);
}

TEST_CASE_METHOD(ObsFixture, "overlays are placed at the canvas OBS has when applied", "[obs][composition]")
{
	OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	const HoldingScene user{logo};
	Composition composition(replay);
	OverlaySettings overlays;
	overlays.canvas = {640, 360};
	OverlayItem item = overlayOf(logo);
	item.x = 10;
	item.y = 20;
	item.width = 160;
	item.height = 90;
	overlays.items = {item};
	composition.setOverlays(overlays);
	composition.apply();

	REQUIRE(ObsFixture::resetCanvas({1280, 720, 30}) == OBS_VIDEO_SUCCESS);
	composition.apply();
	const std::vector<obs_sceneitem_t *> items = itemsOf(composition.source());
	REQUIRE(items.size() == 2);
	obs_transform_info fitted = {};
	obs_sceneitem_get_info2(items[0], &fitted);
	CHECK(fitted.bounds.x == 1280.0f);
	CHECK(fitted.bounds.y == 720.0f);
	obs_transform_info info = {};
	obs_sceneitem_get_info2(items[1], &info);
	CHECK(info.pos.x == 20.0f);
	CHECK(info.pos.y == 40.0f);
	CHECK(info.bounds.x == 320.0f);
	CHECK(info.bounds.y == 180.0f);
	// The model stays as it was made.
	CHECK(composition.overlays() == overlays);
}

TEST_CASE_METHOD(ObsFixture, "overlays are saved with the collection and loaded at another canvas",
		 "[obs][composition]")
{
	OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	QuietHost host;
	BufferSettings settings;
	settings.overlays.canvas = {640, 360};
	OverlayItem item = overlayOf(logo);
	item.name = "Renamed since";
	item.anchor = OverlayAnchor::Right;
	item.x = 10;
	item.y = 20;
	item.width = 160;
	item.height = 90;
	item.opacity = 70;
	OverlayItem gone;
	gone.uuid = "9f1c0a7e-0000-4000-8000-000000000003";
	gone.name = "Gone";
	OverlayItem empty;
	empty.name = "Empty";
	OverlayItem longer = item;
	longer.uuid += "0";
	settings.overlays.items = {gone, empty, item, longer, item};

	OBSDataAutoRelease collection = obs_data_create();
	{
		CaptureManager manager(host);
		manager.setSettings(settings);
		manager.save(collection);
	}
	OBSDataAutoRelease written = obs_data_get_obj(collection, tapeloop::obs::kSettingsKey);
	OBSDataAutoRelease overlays = obs_data_get_obj(written, "overlays");
	REQUIRE(overlays);
	OBSDataAutoRelease canvas = obs_data_get_obj(overlays, "canvas");
	CHECK(obs_data_get_int(canvas, "width") == 640);
	OBSDataArrayAutoRelease items = obs_data_get_array(overlays, "items");
	// One of a source that is gone, or of a key that is no UUID, stays as it was; one shown
	// twice stays twice.
	REQUIRE(obs_data_array_count(items) == 5);
	OBSDataAutoRelease missing = obs_data_array_item(items, 0);
	CHECK(std::string(obs_data_get_string(missing, "uuid")) == gone.uuid);
	CHECK(std::string(obs_data_get_string(missing, "name")) == "Gone");
	OBSDataAutoRelease first = obs_data_array_item(items, 2);
	CHECK(std::string(obs_data_get_string(first, "name")) == "Logo");
	CHECK(std::string(obs_data_get_string(first, "anchor")) == "right");
	OBSDataAutoRelease crop = obs_data_get_obj(first, "crop");
	CHECK(obs_data_has_user_value(crop, "bottom"));

	REQUIRE(ObsFixture::resetCanvas({1280, 720, 30}) == OBS_VIDEO_SUCCESS);
	CaptureManager loaded(host);
	loaded.load(collection);
	const OverlaySettings &got = loaded.settings().overlays;
	CHECK(got.canvas == CanvasSize{1280, 720});
	REQUIRE(got.items.size() == 5);
	CHECK(got.items[0].uuid == gone.uuid);
	CHECK(got.items[0].name == "Gone");
	CHECK(got.items[1].name == "Empty");
	CHECK(got.items[2].uuid == item.uuid);
	CHECK(got.items[2].name == "Logo");
	CHECK(got.items[2].anchor == OverlayAnchor::Right);
	CHECK(got.items[2].x == 20);
	CHECK(got.items[2].y == 40);
	CHECK(got.items[2].width == 320);
	CHECK(got.items[2].height == 180);
	CHECK(got.items[2].opacity == 70);
	// Too long for a UUID, so only its name is left.
	CHECK(got.items[3].uuid.empty());
	CHECK(got.items[3].name == "Renamed since");
	CHECK(got.items[4] == got.items[2]);
}

TEST_CASE_METHOD(ObsFixture, "every setting of the overlays is saved with the collection and loaded again",
		 "[obs][composition]")
{
	const OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	const OBSSceneAutoRelease scene = obs_scene_create("Replay scene");
	QuietHost host;
	BufferSettings settings;
	settings.overlays.mode = tapeloop::OverlayMode::Scene;
	settings.overlays.scene = {obs_source_get_uuid(obs_scene_get_source(scene)), "Replay scene"};
	settings.overlays.canvas = {640, 360};
	OverlayItem item = overlayOf(logo);
	item.visible = false;
	item.anchor = OverlayAnchor::BottomLeft;
	item.x = 11;
	item.y = 22;
	item.width = 130;
	item.height = 70;
	item.fit = OverlayFit::Fill;
	item.opacity = 35;
	item.blend = OverlayBlend::Multiply;
	item.crop = {1, 2, 3, 4};
	settings.overlays.items = {item};

	const OBSDataAutoRelease collection = obs_data_create();
	{
		CaptureManager manager(host);
		manager.setSettings(settings);
		manager.save(collection);
	}
	CaptureManager loaded(host);
	loaded.load(collection);
	CHECK(loaded.settings().overlays == settings.overlays);
	obs_source_remove(obs_scene_get_source(scene));
}

TEST_CASE_METHOD(ObsFixture, "the numbers of an overlay are saved whole where they are, and never changed",
		 "[obs][composition]")
{
	tapeloop::SavedSettings saved;
	tapeloop::SavedOverlay overlay;
	overlay.name = "Logo";
	overlay.x = -12;
	overlay.y = 0.5;
	overlay.width = 1e30;
	saved.overlays.items = {overlay};
	const OBSDataAutoRelease data = tapeloop::obs::createSettingsData(saved);
	const tapeloop::SavedSettings read = tapeloop::obs::readSettingsData(data);
	REQUIRE(read.overlays.items.size() == 1);
	CHECK(read.overlays.items[0].x == -12);
	CHECK(read.overlays.items[0].y == 0.5);
	CHECK(read.overlays.items[0].width == 1e30);

	const OBSDataAutoRelease overlays = obs_data_get_obj(data, "overlays");
	const OBSDataArrayAutoRelease items = obs_data_get_array(overlays, "items");
	const OBSDataAutoRelease entry = obs_data_array_item(items, 0);
	obs_data_item_t *x = obs_data_item_byname(entry, "x");
	CHECK(obs_data_item_numtype(x) == OBS_DATA_NUM_INT);
	obs_data_item_release(&x);
}

TEST_CASE_METHOD(ObsFixture, "a loaded overlay of a scene is found again by the scene's name", "[obs][composition]")
{
	const OBSSceneAutoRelease scene = obs_scene_create("Graphics");
	const OBSDataAutoRelease collection = obs_data_create_from_json(R"({"tapeloop": {"version": 1,
		"overlays": {"items": [{"uuid": "9f1c0a7e-0000-4000-8000-000000000007", "name": "Graphics"}]}}})");
	REQUIRE(collection);
	QuietHost host;
	CaptureManager manager(host);
	manager.load(collection);
	REQUIRE(manager.settings().overlays.items.size() == 1);
	CHECK(manager.settings().overlays.items[0].uuid == obs_source_get_uuid(obs_scene_get_source(scene)));
	obs_source_remove(obs_scene_get_source(scene));
}

TEST_CASE_METHOD(ObsFixture, "an overlay of a removed source is saved, and one of a private source is not",
		 "[obs][composition]")
{
	const OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	// libobs keeps the null name a private source is made with.
	const OBSSourceAutoRelease nameless =
		obs_source_create_private(tapeloop::test::kTestPatternId, nullptr, nullptr);
	REQUIRE(nameless);
	REQUIRE(obs_source_get_name(nameless) == nullptr);
	const OBSSourceAutoRelease removed = createTestPattern(64, 64, "Removed");
	OverlayItem ofNameless;
	ofNameless.uuid = obs_source_get_uuid(nameless);
	ofNameless.name = "Before";
	BufferSettings settings;
	settings.overlays.items = {ofNameless, overlayOf(removed), overlayOf(logo)};
	settings.sources[ofNameless.uuid] = {};
	obs_source_remove(removed);

	QuietHost host;
	OBSDataAutoRelease collection = obs_data_create();
	{
		CaptureManager manager(host);
		manager.setSettings(settings);
		manager.save(collection);
	}
	OBSDataAutoRelease written = obs_data_get_obj(collection, tapeloop::obs::kSettingsKey);
	OBSDataAutoRelease overlays = obs_data_get_obj(written, "overlays");
	OBSDataArrayAutoRelease items = obs_data_get_array(overlays, "items");
	REQUIRE(obs_data_array_count(items) == 2);
	OBSDataAutoRelease first = obs_data_array_item(items, 0);
	CHECK(std::string(obs_data_get_string(first, "name")) == "Removed");
	OBSDataAutoRelease second = obs_data_array_item(items, 1);
	CHECK(std::string(obs_data_get_string(second, "name")) == "Logo");

	// The settings of a captured source are kept, without a name when it has none.
	OBSDataArrayAutoRelease sources = obs_data_get_array(written, "sources");
	REQUIRE(obs_data_array_count(sources) == 1);
	OBSDataAutoRelease captured = obs_data_array_item(sources, 0);
	CHECK(std::string(obs_data_get_string(captured, "uuid")) == ofNameless.uuid);
	CHECK_FALSE(obs_data_has_user_value(captured, "name"));
}

TEST_CASE_METHOD(ObsFixture, "an overlay of a deleted source is saved until it is taken out of the list",
		 "[obs][composition]")
{
	OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	const OBSDataAutoRelease savedLogo = obs_save_source(logo);
	HoldingScene user{logo};
	BufferSettings settings;
	settings.overlays.canvas = {640, 360};
	OverlayItem item = overlayOf(logo);
	item.anchor = OverlayAnchor::BottomRight;
	item.x = 12;
	item.y = 34;
	item.opacity = 45;
	settings.overlays.items = {item};
	QuietHost host;
	CaptureManager manager(host);
	manager.setSettings(settings);

	user.remove(logo);
	logo = nullptr;
	obs_wait_for_destroy_queue();
	const auto reload = [&manager] {
		const OBSDataAutoRelease collection = obs_data_create();
		manager.save(collection);
		manager.load(collection);
		return manager.settings().overlays;
	};
	REQUIRE(reload() == settings.overlays);
	// Not found since that load either.
	REQUIRE(reload() == settings.overlays);

	OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	Composition composition(replay);
	const auto shown = [&composition](const OverlaySettings &overlays) {
		composition.setOverlays(overlays);
		composition.apply();
		return sourcesOf(composition.source());
	};
	CHECK(shown(manager.settings().overlays) == std::vector<obs_source_t *>{replay});

	SECTION("the same source is back")
	{
		logo = obs_load_source(savedLogo);
		user.add(logo);
		CHECK(shown(manager.settings().overlays) == std::vector<obs_source_t *>{replay, logo});
		CHECK(reload() == settings.overlays);
	}
	SECTION("a new source has its name")
	{
		logo = createTestPattern(64, 64, "Logo");
		user.add(logo);
		REQUIRE(obs_source_get_uuid(logo) != item.uuid);
		settings.overlays.items[0].uuid = obs_source_get_uuid(logo);
		CHECK(reload() == settings.overlays);
		CHECK(shown(manager.settings().overlays) == std::vector<obs_source_t *>{replay, logo});
	}
	SECTION("what has its name now cannot be an overlay")
	{
		registerReplayView("Replay view");
		const OBSSourceAutoRelease view = obs_source_create(kReplayViewId, "Logo", nullptr, nullptr);
		REQUIRE(view);
		CHECK(reload() == settings.overlays);
	}
	SECTION("a private source has its UUID")
	{
		const OBSSourceAutoRelease hidden = obs_load_private_source(savedLogo);
		REQUIRE(obs_source_get_uuid(hidden) == item.uuid);
		CHECK(reload().items.empty());
	}
	SECTION("it is taken out of the list")
	{
		settings.overlays.items.clear();
		manager.setSettings(settings);
		CHECK(reload().items.empty());
		logo = obs_load_source(savedLogo);
		CHECK(reload().items.empty());
	}
}

TEST_CASE_METHOD(ObsFixture, "a source that replaced a deleted one shows once after a load", "[obs][composition]")
{
	const OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	const HoldingScene user{logo};
	OverlayItem old = overlayOf(logo);
	old.uuid = "9f1c0a7e-0000-4000-8000-000000000007";
	old.x = 200;
	BufferSettings settings;
	settings.overlays.canvas = {640, 360};
	settings.overlays.items = {old, overlayOf(logo)};
	QuietHost host;
	CaptureManager manager(host);
	manager.setSettings(settings);
	const OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	Composition composition(replay);
	composition.setOverlays(settings.overlays);
	composition.apply();
	REQUIRE(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, logo});

	const OBSDataAutoRelease collection = obs_data_create();
	manager.save(collection);
	manager.load(collection);
	CHECK(manager.settings().overlays == settings.overlays);
	composition.setOverlays(manager.settings().overlays);
	composition.apply();
	CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, logo});
}

TEST_CASE_METHOD(ObsFixture, "an overlay keeps the last name of its source once that is deleted", "[obs][composition]")
{
	OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	BufferSettings settings;
	settings.overlays.items = {overlayOf(logo)};
	QuietHost host;
	CaptureManager manager(host);
	manager.setSettings(settings);
	const auto savedName = [&manager, &host] {
		const OBSDataAutoRelease collection = obs_data_create();
		manager.save(collection);
		CaptureManager loaded(host);
		loaded.load(collection);
		const OverlaySettings &overlays = loaded.settings().overlays;
		return overlays.items.size() == 1 ? overlays.items[0].name : std::string();
	};

	// OBS saves the collection after a rename.
	obs_source_set_name(logo, "New logo");
	CHECK(savedName() == "New logo");
	logo = nullptr;
	obs_wait_for_destroy_queue();
	CHECK(savedName() == "New logo");
}

TEST_CASE_METHOD(ObsFixture, "an overlay of a source whose plugin did not load is kept until it does",
		 "[obs][composition]")
{
	// libobs keeps such a source, of no known type, so that its data is not lost.
	const OBSDataAutoRelease saved = obs_data_create();
	obs_data_set_string(saved, "id", "plugin_not_loaded");
	obs_data_set_string(saved, "name", "Scoreboard");
	obs_data_set_string(saved, "uuid", "9f1c0a7e-0000-4000-8000-000000000004");
	OBSSourceAutoRelease scoreboard = obs_load_source(saved);
	REQUIRE(scoreboard);
	HoldingScene user{scoreboard};
	BufferSettings settings;
	settings.overlays.canvas = {640, 360};
	settings.overlays.items = {overlayOf(scoreboard)};

	QuietHost host;
	OBSDataAutoRelease collection = obs_data_create();
	{
		CaptureManager manager(host);
		manager.setSettings(settings);
		manager.save(collection);
	}
	CaptureManager loaded(host);
	loaded.load(collection);
	const OverlaySettings &got = loaded.settings().overlays;
	REQUIRE(got.items.size() == 1);
	CHECK(got.items[0] == settings.overlays.items[0]);

	OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	Composition composition(replay);
	composition.setOverlays(got);
	composition.apply();
	CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay});

	// The same source of the collection, once its plugin is there.
	user.remove(scoreboard);
	scoreboard = nullptr;
	obs_wait_for_destroy_queue();
	obs_data_set_string(saved, "id", tapeloop::test::kTestPatternId);
	scoreboard = obs_load_source(saved);
	user.add(scoreboard);
	composition.apply();
	CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay, scoreboard});
}

TEST_CASE_METHOD(ObsFixture, "a loaded overlay is found again by its name, but never as a replay view",
		 "[obs][composition]")
{
	registerReplayView("Replay view");
	const OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	const OBSSourceAutoRelease view = obs_source_create(kReplayViewId, "View", nullptr, nullptr);
	REQUIRE(view);
	const OBSDataAutoRelease collection = obs_data_create_from_json(R"({"tapeloop": {"version": 1,
		"overlays": {"items": [{"uuid": "9f1c0a7e-0000-4000-8000-000000000007", "name": "Logo"},
		{"uuid": "9f1c0a7e-0000-4000-8000-000000000008", "name": "View"}]}}})");
	REQUIRE(collection);

	QuietHost host;
	CaptureManager manager(host);
	manager.load(collection);
	const OverlaySettings &got = manager.settings().overlays;
	REQUIRE(got.items.size() == 2);
	CHECK(got.items[0].uuid == obs_source_get_uuid(logo));
	CHECK(got.items[1].uuid == "9f1c0a7e-0000-4000-8000-000000000008");
}

TEST_CASE_METHOD(ObsFixture, "a damaged saved overlay keeps the defaults of what it got wrong", "[obs][composition]")
{
	OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	const std::string json = std::string(R"({"tapeloop": {"version": 1, "overlays": {"mode": 3, "canvas": "wide",
		"scene": [], "items": [{"uuid": ")") +
				 obs_source_get_uuid(logo) + R"(", "name": "Logo", "visible": "no", "anchor": 7,
		"x": "far", "y": 12.6, "width": -5, "height": null, "fit": "sideways", "opacity": "half",
		"blend": true, "crop": [1, 2]}, {"x": 4}, "loose"]}}})";
	OBSDataAutoRelease collection = obs_data_create_from_json(json.c_str());
	REQUIRE(collection);

	QuietHost host;
	CaptureManager manager(host);
	manager.load(collection);
	const OverlaySettings &got = manager.settings().overlays;
	CHECK(got.mode == tapeloop::OverlayMode::Simple);
	CHECK(got.scene == tapeloop::OverlayScene{});
	CHECK(got.canvas == CanvasSize{640, 360});
	REQUIRE(got.items.size() == 1);
	const OverlayItem &item = got.items[0];
	CHECK(item.name == "Logo");
	CHECK(item.visible);
	CHECK(item.anchor == OverlayAnchor::TopLeft);
	CHECK(item.x == 0);
	CHECK(item.y == 13);
	CHECK(item.width == tapeloop::kMinOverlaySize);
	CHECK(item.height == tapeloop::kMinOverlaySize);
	CHECK(item.fit == OverlayFit::Inner);
	CHECK(item.opacity == 100);
	CHECK(item.blend == OverlayBlend::Normal);
	CHECK(item.crop == tapeloop::OverlayCrop{});

	// Overlays that are not an object at all are no overlays.
	OBSDataAutoRelease settings = obs_data_get_obj(collection, tapeloop::obs::kSettingsKey);
	obs_data_set_string(settings, "overlays", "none");
	manager.load(collection);
	CHECK(manager.settings().overlays.items.empty());
}

TEST_CASE_METHOD(ObsFixture, "no more saved overlays are read than loading keeps", "[obs][composition]")
{
	const OBSDataAutoRelease data = obs_data_create();
	const OBSDataAutoRelease overlays = obs_data_create();
	const OBSDataArrayAutoRelease items = obs_data_array_create();
	const auto push = [&items](const std::string &name) {
		const OBSDataAutoRelease entry = obs_data_create();
		if (!name.empty()) {
			obs_data_set_string(entry, "name", name.c_str());
		}
		obs_data_array_push_back(items, entry);
	};
	// Entries that name no source do not count towards the bound.
	for (size_t i = 0; i < kMaxOverlays; ++i) {
		push("");
	}
	for (size_t i = 0; i < 2 * kMaxOverlays; ++i) {
		push(std::to_string(i));
	}
	obs_data_set_array(overlays, "items", items);
	obs_data_set_obj(data, "overlays", overlays);

	const std::vector<tapeloop::SavedOverlay> read = tapeloop::obs::readSettingsData(data).overlays.items;
	REQUIRE(read.size() == kMaxOverlays);
	CHECK(read.front().name == "0");
	CHECK(read.back().name == std::to_string(kMaxOverlays - 1));
}

TEST_CASE_METHOD(ObsFixture, "the replay scene is found again by its name, and kept by name while it is missing",
		 "[obs][composition]")
{
	const OBSSceneAutoRelease scene = obs_scene_create("Replay scene");
	const OBSSourceAutoRelease input = createTestPattern(64, 64, "Logo");
	obs_source_t *source = obs_scene_get_source(scene);
	const tapeloop::test::LogCounter found("Found the replay scene");
	QuietHost host;
	BufferSettings settings;
	settings.overlays.mode = tapeloop::OverlayMode::Scene;
	settings.overlays.scene = {"9f1c0a7e-0000-4000-8000-000000000004", "Replay scene"};
	const auto saved = [&host](const BufferSettings &wanted) {
		OBSDataAutoRelease collection = obs_data_create();
		CaptureManager manager(host);
		manager.setSettings(wanted);
		manager.save(collection);
		return collection;
	};
	const auto loaded = [&host](obs_data_t *collection) {
		CaptureManager manager(host);
		manager.load(collection);
		return manager.settings().overlays.scene;
	};

	// Saved as it was, as OBS does not have it, and found by its name on load.
	OBSDataAutoRelease collection = saved(settings);
	CHECK(loaded(collection) == tapeloop::OverlayScene{obs_source_get_uuid(source), "Replay scene"});
	CHECK(found.lines == 1);

	// Saved under the name it has now.
	settings.overlays.scene = {obs_source_get_uuid(source), "Before"};
	collection = saved(settings);
	CHECK(loaded(collection) == tapeloop::OverlayScene{obs_source_get_uuid(source), "Replay scene"});

	// A key that only begins with its UUID, which libobs alone would take for it, is left
	// out, and the name stays.
	settings.overlays.scene = {std::string(obs_source_get_uuid(source)) + "0", "Before"};
	CHECK(loaded(saved(settings)) == tapeloop::OverlayScene{"", "Before"});

	// Not found by the name of a source that is not a scene.
	const tapeloop::OverlayScene logo{"9f1c0a7e-0000-4000-8000-000000000004", "Logo"};
	settings.overlays.scene = logo;
	CHECK(loaded(saved(settings)) == logo);
	CHECK(found.lines == 1);

	obs_source_remove(source);
}

TEST_CASE_METHOD(ObsFixture, "a composition takes the first kMaxOverlays overlays and lets go of them all",
		 "[obs][composition]")
{
	const OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	std::vector<OBSSourceAutoRelease> logos;
	HoldingScene user{};
	OverlaySettings overlays;
	std::vector<obs_source_t *> kept{replay};
	for (size_t i = 0; i < kMaxOverlays + 8; ++i) {
		logos.push_back(createTestPattern(16, 16, ("Logo " + std::to_string(i)).c_str()));
		user.add(logos.back());
		overlays.items.push_back(overlayOf(logos.back()));
		if (i < kMaxOverlays) {
			kept.push_back(logos.back());
		}
	}
	Composition composition(replay);
	composition.setOverlays(overlays);
	composition.apply();
	CHECK(sourcesOf(composition.source()) == kept);

	composition.setOverlays({});
	composition.apply();
	CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay.Get()});

	composition.setOverlays(overlays);
	composition.apply();
	const OBSSourceAutoRelease scene = obs_source_get_ref(composition.source());
	composition.destroy();
	CHECK(itemsOf(scene).empty());
}

TEST_CASE_METHOD(ObsFixture, "overlays are shown, faded and hidden while the graphics thread draws them",
		 "[obs][composition]")
{
	REQUIRE(ObsFixture::resetCanvas({640, 360, 60}) == OBS_VIDEO_SUCCESS);
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	const OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	const OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	const NestedScene board(logo);
	OverlaySettings shown;
	shown.canvas = {640, 360};
	shown.items = {overlayOf(board.source()), overlayOf(logo)};
	shown.items[1].crop = {1, 2, 3, 4};
	OverlaySettings faded = shown;
	OverlaySettings hidden = shown;
	for (size_t i = 0; i < shown.items.size(); ++i) {
		faded.items[i].opacity = 50;
		hidden.items[i].visible = false;
	}
	Composition composition(replay);
	Watchdog watchdog;
	SlowProgram program(composition.source());

	for (int round = 0; round < 10; ++round) {
		watchdog.step("showing the overlays");
		composition.setOverlays(shown);
		composition.apply();
		CHECK(itemsOf(composition.source()).size() == 3);
		program.waitForFrame();
		watchdog.step("fading the overlays");
		composition.setOverlays(faded);
		composition.apply();
		CHECK(itemsOf(composition.source()).size() == 3);
		program.waitForFrame();
		watchdog.step("hiding the overlays");
		composition.setOverlays(hidden);
		composition.apply();
		CHECK(itemsOf(composition.source()).size() == 1);
		program.waitForFrame();
	}
}

TEST_CASE_METHOD(ObsFixture, "an overlay whose source is removed goes while the graphics thread draws it",
		 "[obs][composition]")
{
	REQUIRE(ObsFixture::resetCanvas({640, 360, 60}) == OBS_VIDEO_SUCCESS);
	const OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	const OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	Composition composition(replay);
	Watchdog watchdog;
	SlowProgram program(composition.source());

	for (int round = 0; round < 10; ++round) {
		watchdog.step("showing the overlay");
		const NestedScene board(logo);
		OverlaySettings overlays;
		overlays.canvas = {640, 360};
		overlays.items = {overlayOf(board.source())};
		composition.setOverlays(overlays);
		composition.apply();
		CHECK(itemsOf(composition.source()).size() == 2);
		program.waitForFrame();
		watchdog.step("removing the source of the overlay");
		obs_source_remove(board.source());
		obs_wait_for_destroy_queue();
		CHECK(itemsOf(composition.source()).size() == 1);
	}
}

TEST_CASE_METHOD(ObsFixture, "an overlay goes when OBS removes its source with its list of sources locked",
		 "[obs][composition]")
{
	REQUIRE(ObsFixture::resetCanvas({640, 360, 60}) == OBS_VIDEO_SUCCESS);
	// OBS runs a task that its UI thread queues for itself at once.
	const UiTasks tasks;
	DroppingDraw dropping;
	const OBSSourceAutoRelease replay = dropping.createSource();
	REQUIRE(replay);
	OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	HoldingScene user{logo};
	const OBSWeakSourceAutoRelease weak = obs_source_get_weak_source(logo);
	OverlaySettings overlays;
	overlays.canvas = {640, 360};
	overlays.items = {overlayOf(logo)};
	// Drawn through a texture, which the graphics thread's lock guards.
	overlays.items[0].crop = {1, 2, 3, 4};
	Composition composition(replay);
	Watchdog watchdog;
	watchdog.step("showing the overlay");

	const auto removeInTheList = [&] {
		watchdog.step("holding a draw");
		user.remove(logo);
		dropping.hold();
		watchdog.step("removing the source of the overlay");
		struct Removal {
			DroppingDraw &dropping;
			obs_source_t *source;
		} removal{dropping, logo};
		obs_enum_sources(
			[](void *param, obs_source_t *source) {
				auto &removing = *static_cast<Removal *>(param);
				if (source == removing.source) {
					// Which now waits for the list, and has all it has until then.
					removing.dropping.drop();
					obs_source_remove(source);
				}
				return true;
			},
			&removal);
		logo = nullptr;
		obs_wait_for_destroy_queue();
		CHECK(sourcesOf(composition.source()) == std::vector<obs_source_t *>{replay});
		CHECK(obs_weak_source_expired(weak));
	};

	SECTION("while the composition is drawn")
	{
		composition.setOverlays(overlays);
		composition.apply();
		SlowProgram program(composition.source());
		program.waitForFrame();
		removeInTheList();
	}
	SECTION("while something else is drawn")
	{
		composition.setOverlays(overlays);
		composition.apply();
		SlowProgram program(composition.source());
		program.waitForFrame();
		obs_add_main_render_callback(DroppingDraw::draw, &dropping);
		removeInTheList();
		obs_remove_main_render_callback(DroppingDraw::draw, &dropping);
	}
}

TEST_CASE_METHOD(ObsFixture, "a composition is emptied while the graphics thread draws it", "[obs][composition]")
{
	REQUIRE(ObsFixture::resetCanvas({640, 360, 60}) == OBS_VIDEO_SUCCESS);
	const OBSSourceAutoRelease replay = createTestPattern(320, 180, "Replay");
	const OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	const NestedScene board(logo);
	OverlaySettings overlays;
	overlays.canvas = {640, 360};
	overlays.items = {overlayOf(board.source())};
	Watchdog watchdog;

	for (int round = 0; round < 10; ++round) {
		watchdog.step("showing the overlay");
		Composition composition(replay);
		composition.setOverlays(overlays);
		composition.apply();
		// The program keeps the scene.
		const OBSSourceAutoRelease scene = obs_source_get_ref(composition.source());
		SlowProgram program(scene);
		program.waitForFrame();
		watchdog.step("emptying the composition");
		composition.destroy();
		CHECK(itemsOf(scene).empty());
	}
}
