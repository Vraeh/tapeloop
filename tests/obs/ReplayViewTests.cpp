// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "HoldingScene.hpp"
#include "ObsFixture.hpp"
#include "TestPattern.hpp"

#include "obs/ReplayView.hpp"

#include <catch2/catch_test_macros.hpp>
#include <obs.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using tapeloop::obs::holdsReplayView;
using tapeloop::obs::showsReplayView;
using tapeloop::test::createTestPattern;
using tapeloop::test::HoldingScene;
using tapeloop::test::ObsFixture;

namespace {

constexpr const char *kShowerId = "tapeloop_test_shower";
constexpr const char *kShowerFilterId = "tapeloop_test_shower_filter";
constexpr const char *kPlainTransitionId = "tapeloop_test_plain_transition";

// Shows another source, which it is given and does not own, and counts how many times it is
// asked what it shows.
struct Shower {
	obs_source_t *source = nullptr;
	obs_source_t *shown = nullptr;
	int asked = 0;
};

Shower &showerOf(obs_source_t *source)
{
	return *static_cast<Shower *>(obs_obj_get_data(source));
}

const char *testName(void *) noexcept
{
	return "Test";
}

void *createShower(obs_data_t *, obs_source_t *source) noexcept
{
	return new Shower{source, nullptr, 0};
}

void destroyShower(void *data) noexcept
{
	delete static_cast<Shower *>(data);
}

void enumShown(void *data, obs_source_enum_proc_t callback, void *param) noexcept
{
	auto &shower = *static_cast<Shower *>(data);
	++shower.asked;
	if (shower.shown) {
		callback(shower.source, shower.shown, param);
	}
}

void registerTypes()
{
	tapeloop::obs::registerReplayView("Replay view");
	obs_source_info shower = {};
	shower.id = kShowerId;
	shower.type = OBS_SOURCE_TYPE_INPUT;
	shower.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW;
	shower.get_name = testName;
	shower.create = createShower;
	shower.destroy = destroyShower;
	shower.get_width = [](void *) noexcept -> uint32_t {
		return 64;
	};
	shower.get_height = [](void *) noexcept -> uint32_t {
		return 36;
	};
	shower.video_render = [](void *, gs_effect_t *) noexcept {
	};
	shower.enum_active_sources = enumShown;
	shower.enum_all_sources = enumShown;
	obs_register_source(&shower);
	shower.id = kShowerFilterId;
	shower.type = OBS_SOURCE_TYPE_FILTER;
	obs_register_source(&shower);

	obs_source_info transition = {};
	transition.id = kPlainTransitionId;
	transition.type = OBS_SOURCE_TYPE_TRANSITION;
	transition.get_name = testName;
	transition.create = [](obs_data_t *, obs_source_t *source) noexcept -> void * {
		return source;
	};
	transition.destroy = [](void *) noexcept {
	};
	transition.video_render = [](void *, gs_effect_t *) noexcept {
	};
	// libobs refuses a transition without it.
	transition.audio_render = [](void *, uint64_t *, obs_source_audio_mix *, uint32_t, size_t, size_t) noexcept {
		return false;
	};
	obs_register_source(&transition);
}

OBSSourceAutoRelease create(const char *id, const char *name)
{
	OBSSourceAutoRelease source = obs_source_create(id, name, nullptr, nullptr);
	REQUIRE(source);
	// libobs makes a source of a type it does not know too, only without data.
	REQUIRE(obs_obj_get_data(source));
	return source;
}

} // namespace

TEST_CASE_METHOD(ObsFixture, "a scene is looked through for a replay view once however many ways lead to it",
		 "[obs][view]")
{
	registerTypes();
	const OBSSourceAutoRelease view = create(tapeloop::obs::kReplayViewId, "View");
	const OBSSourceAutoRelease input = create(kShowerId, "Input");
	// Each scene holds the one before it twice, so that 1024 ways lead to the first.
	std::vector<std::unique_ptr<HoldingScene>> scenes;
	scenes.push_back(std::make_unique<HoldingScene>(std::initializer_list<obs_source_t *>{input}));
	for (int level = 1; level <= 10; ++level) {
		obs_source_t *inner = scenes.back()->source();
		const std::string name = "Level " + std::to_string(level);
		scenes.push_back(std::make_unique<HoldingScene>(std::initializer_list<obs_source_t *>{inner, inner},
								name.c_str()));
	}
	int &asked = showerOf(input).asked;
	asked = 0;
	CHECK_FALSE(holdsReplayView(scenes.back()->source()));
	CHECK(asked == 1);
	asked = 0;
	CHECK_FALSE(showsReplayView(scenes.back()->source()));
	CHECK(asked == 1);

	// Nothing behind the first view found is looked at.
	const HoldingScene first({view, input}, "View first");
	asked = 0;
	CHECK(holdsReplayView(first.source()));
	CHECK(showsReplayView(first.source()));
	CHECK(asked == 0);
}

TEST_CASE_METHOD(ObsFixture, "a scene holds the replay views it has in any way and shows those not hidden",
		 "[obs][view]")
{
	registerTypes();
	const OBSSourceAutoRelease view = create(tapeloop::obs::kReplayViewId, "View");
	const OBSSourceAutoRelease pattern = createTestPattern(64, 36, "Pattern");
	HoldingScene scene({pattern}, "Scene");
	HoldingScene inner({}, "Inner");
	obs_sceneitem_t *hidden = inner.add(view);
	obs_sceneitem_set_visible(hidden, false);
	const auto holds = [&scene] {
		return holdsReplayView(scene.source());
	};
	const auto shows = [&scene] {
		return showsReplayView(scene.source());
	};
	REQUIRE_FALSE(holds());

	SECTION("neither no scene nor the view itself")
	{
		CHECK_FALSE(holdsReplayView(nullptr));
		CHECK_FALSE(showsReplayView(nullptr));
		CHECK_FALSE(holdsReplayView(view));
		CHECK_FALSE(showsReplayView(view));
	}
	SECTION("one behind the show or hide transition of an item")
	{
		obs_sceneitem_t *item = obs_scene_find_source(scene.scene(), "Pattern");
		for (const bool show : {true, false}) {
			const OBSSourceAutoRelease transition = create(kPlainTransitionId, "Transition");
			obs_sceneitem_set_transition(item, show, transition);
			CHECK_FALSE(holds());
			obs_transition_set(transition, view);
			CHECK(holds());
			CHECK_FALSE(shows());
			obs_transition_set(transition, inner.source());
			CHECK(holds());
			CHECK_FALSE(shows());
			obs_transition_set(transition, nullptr);
			obs_sceneitem_set_transition(item, show, nullptr);
		}
	}
	SECTION("one hidden in a scene that an input shows, which shows as far as OBS tells")
	{
		const OBSSourceAutoRelease input = create(kShowerId, "Input");
		obs_sceneitem_t *item = scene.add(input);
		CHECK_FALSE(holds());
		showerOf(input).shown = inner.source();
		CHECK(holds());
		CHECK(shows());
		CHECK(holdsReplayView(input));
		CHECK(showsReplayView(input));
		obs_sceneitem_set_visible(item, false);
		CHECK(holds());
		CHECK_FALSE(shows());
	}
	SECTION("one removed whose item is still there")
	{
		scene.add(view);
		CHECK(shows());
		obs_source_remove(view);
		CHECK(holds());
		CHECK_FALSE(shows());
	}
	SECTION("one in a removed scene whose item is still there")
	{
		obs_sceneitem_set_visible(hidden, true);
		scene.add(inner.source());
		CHECK(shows());
		obs_source_remove(inner.source());
		CHECK(holds());
		CHECK_FALSE(shows());
	}
	SECTION("none that only a filter shows")
	{
		const OBSSourceAutoRelease filter = create(kShowerFilterId, "Filter");
		showerOf(filter).shown = view;
		obs_source_filter_add(pattern, filter);
		CHECK_FALSE(holds());
		CHECK_FALSE(shows());
		obs_source_filter_remove(pattern, filter);
	}
}
