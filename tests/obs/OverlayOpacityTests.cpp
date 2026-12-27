// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "../core/TempDirectory.hpp"
#include "AllocationCounter.hpp"
#include "GraphicsRace.hpp"
#include "HoldingScene.hpp"
#include "LogCounter.hpp"
#include "ObsFixture.hpp"
#include "TestPattern.hpp"

#include "core/FileIo.hpp"
#include "core/OverlayLayout.hpp"
#include "obs/Composition.hpp"
#include "obs/OverlayOpacity.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <graphics/matrix4.h>
#include <obs.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <new>
#include <ostream>
#include <random>
#include <string>
#include <utility>
#include <vector>

using tapeloop::OverlayAnchor;
using tapeloop::OverlayBlend;
using tapeloop::OverlayFit;
using tapeloop::OverlayItem;
using tapeloop::OverlaySettings;
using tapeloop::obs::Composition;
using tapeloop::obs::createOverlayOpacity;
using tapeloop::obs::kOverlayOpacityId;
using tapeloop::obs::overlayTextureBytes;
using tapeloop::obs::overlayTarget;
using tapeloop::obs::registerOverlayOpacity;
using tapeloop::test::AllocationCounter;
using tapeloop::test::createTestPattern;
using tapeloop::test::expires;
using tapeloop::test::HoldingScene;
using tapeloop::test::NestedScene;
using tapeloop::test::ObsFixture;
using tapeloop::test::waitFor;

namespace {

using Rgba = std::array<uint8_t, 4>;

// Draws a source on a cleared canvas, a small square one or of the size given, as a scene
// draws its items, and reads the picture back.
class Readback {
public:
	explicit Readback(uint32_t width = 64, uint32_t height = 64) : width_(width), height_(height)
	{
		obs_enter_graphics();
		target_ = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
		stage_ = gs_stagesurface_create(width_, height_, GS_RGBA);
		obs_leave_graphics();
		REQUIRE(target_);
		REQUIRE(stage_);
	}

	~Readback()
	{
		obs_enter_graphics();
		gs_stagesurface_destroy(stage_);
		gs_texrender_destroy(target_);
		obs_leave_graphics();
	}

	Readback(const Readback &) = delete;
	Readback &operator=(const Readback &) = delete;

	// The pixel in the middle.
	Rgba draw(obs_source_t *source, size_t *allocations = nullptr)
	{
		return picture(source, allocations)[(height_ / 2) * width_ + width_ / 2];
	}

	// Counts the allocations of the source's draw alone into allocations when given.
	std::vector<Rgba> picture(obs_source_t *source, size_t *allocations = nullptr)
	{
		std::vector<Rgba> pixels(size_t{width_} * height_);
		bool mapped = false;
		obs_enter_graphics();
		gs_texrender_reset(target_);
		const bool began = gs_texrender_begin(target_, width_, height_);
		if (began) {
			vec4 clear;
			vec4_zero(&clear);
			gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);
			gs_ortho(0.0f, static_cast<float>(width_), 0.0f, static_cast<float>(height_), -100.0f, 100.0f);
			// The device culls back faces until OBS's video thread first renders.
			gs_set_cull_mode(GS_NEITHER);
			gs_enable_depth_test(false);
			gs_blend_state_push();
			gs_reset_blend_state();
			const bool linear = gs_set_linear_srgb(false);
			if (allocations) {
				const AllocationCounter counter;
				obs_source_video_render(source);
				*allocations += counter.count();
			} else {
				obs_source_video_render(source);
			}
			gs_set_linear_srgb(linear);
			gs_blend_state_pop();
			gs_texrender_end(target_);

			uint8_t *data = nullptr;
			uint32_t stride = 0;
			gs_stage_texture(stage_, gs_texrender_get_texture(target_));
			mapped = gs_stagesurface_map(stage_, &data, &stride);
			if (mapped) {
				for (uint32_t row = 0; row < height_; ++row) {
					std::memcpy(&pixels[size_t{row} * width_], data + size_t{row} * stride,
						    size_t{width_} * sizeof(Rgba));
				}
				gs_stagesurface_unmap(stage_);
			}
		}
		obs_leave_graphics();
		REQUIRE(began);
		REQUIRE(mapped);
		return pixels;
	}

private:
	const uint32_t width_;
	const uint32_t height_;
	gs_texrender_t *target_ = nullptr;
	gs_stagesurf_t *stage_ = nullptr;
};

bool closeTo(uint8_t value, uint8_t expected)
{
	return value + 2 >= expected && value <= expected + 2;
}

constexpr uint32_t kCanvasWidth = 640;
constexpr uint32_t kCanvasHeight = 360;

struct Size {
	uint32_t width = 0;
	uint32_t height = 0;

	bool operator==(const Size &) const = default;
};

std::ostream &operator<<(std::ostream &out, const Size &size)
{
	return out << size.width << 'x' << size.height;
}

// A source of a picture with no two pixels alike side by side, on which any softening or
// shift shows, and which tells how large the target was that it was last drawn into. The
// id without sRGB is of a type that does not say it knows of it.
constexpr Size kNoiseSize{200, 120};
constexpr const char *kNoiseId = "tapeloop_test_noise";
constexpr const char *kNoiseWithoutSrgbId = "tapeloop_test_noise_without_srgb";

struct Noise {
	gs_texture_t *texture = nullptr;
	Size drawnInto;
	int draws = 0;
	bool blank = false;
};

void registerNoise()
{
	obs_source_info info = {};
	info.id = kNoiseId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_SRGB;
	info.get_name = [](void *) noexcept {
		return "Tapeloop test noise";
	};
	info.create = [](obs_data_t *, obs_source_t *) noexcept -> void * {
		auto *noise = new (std::nothrow) Noise;
		if (!noise) {
			return nullptr;
		}
		std::vector<uint8_t> pixels(size_t{kNoiseSize.width} * kNoiseSize.height * 4, 255);
		std::minstd_rand random(7);
		for (size_t i = 0; i < pixels.size(); ++i) {
			if (i % 4 != 3) {
				pixels[i] = random() % 2 == 0 ? 0 : 255;
			}
		}
		const uint8_t *data = pixels.data();
		obs_enter_graphics();
		noise->texture = gs_texture_create(kNoiseSize.width, kNoiseSize.height, GS_RGBA, 1, &data, 0);
		obs_leave_graphics();
		return noise;
	};
	info.destroy = [](void *data) noexcept {
		const std::unique_ptr<Noise> noise(static_cast<Noise *>(data));
		obs_enter_graphics();
		gs_texture_destroy(noise->texture);
		obs_leave_graphics();
	};
	info.get_width = [](void *) noexcept {
		return kNoiseSize.width;
	};
	info.get_height = [](void *) noexcept {
		return kNoiseSize.height;
	};
	info.video_render = [](void *data, gs_effect_t *) noexcept {
		auto &noise = *static_cast<Noise *>(data);
		++noise.draws;
		gs_rect viewport = {};
		gs_get_viewport(&viewport);
		noise.drawnInto = {static_cast<uint32_t>(viewport.cx), static_cast<uint32_t>(viewport.cy)};
		if (!noise.blank) {
			obs_source_draw(noise.texture, 0, 0, 0, 0, false);
		}
	};
	obs_register_source(&info);
	info.id = kNoiseWithoutSrgbId;
	info.output_flags = OBS_SOURCE_VIDEO;
	obs_register_source(&info);
}

// None if it was not drawn since the last call.
Size drawnInto(obs_source_t *noise)
{
	obs_enter_graphics();
	const Size size = std::exchange(static_cast<Noise *>(obs_obj_get_data(noise))->drawnInto, {});
	obs_leave_graphics();
	return size;
}

// A filter that changes nothing.
constexpr const char *kIdleFilterId = "tapeloop_test_idle_filter";

void registerIdleFilter()
{
	obs_source_info info = {};
	info.id = kIdleFilterId;
	info.type = OBS_SOURCE_TYPE_FILTER;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_SRGB;
	info.get_name = [](void *) noexcept {
		return "Tapeloop test idle filter";
	};
	info.create = [](obs_data_t *, obs_source_t *source) noexcept -> void * {
		return source;
	};
	info.destroy = [](void *) noexcept {
	};
	info.video_render = [](void *data, gs_effect_t *) noexcept {
		obs_source_skip_video_filter(static_cast<obs_source_t *>(data));
	};
	obs_register_source(&info);
}

// Draws one source and then, if given, a second, with a blend that adds nothing to what is
// there. The second shows only if the first leaves another blend behind.
constexpr const char *kTwoDrawsId = "tapeloop_test_two_draws";

struct TwoDraws {
	obs_source_t *first = nullptr;
	obs_source_t *second = nullptr;
	bool matrixKept = false;
	bool srgbKept = false;
};

void registerTwoDraws()
{
	obs_source_info info = {};
	info.id = kTwoDrawsId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB;
	info.get_name = [](void *) noexcept {
		return "Tapeloop test two draws";
	};
	info.create = [](obs_data_t *, obs_source_t *) noexcept -> void * {
		return new (std::nothrow) TwoDraws;
	};
	info.destroy = [](void *data) noexcept {
		const std::unique_ptr<TwoDraws> draws(static_cast<TwoDraws *>(data));
	};
	info.get_width = [](void *) noexcept -> uint32_t {
		return 64;
	};
	info.get_height = [](void *) noexcept -> uint32_t {
		return 64;
	};
	info.video_render = [](void *data, gs_effect_t *) noexcept {
		auto &draws = *static_cast<TwoDraws *>(data);
		const bool linear = gs_set_linear_srgb(true);
		const bool srgb = gs_framebuffer_srgb_enabled();
		gs_matrix_push();
		gs_matrix_translate3f(3.0f, 5.0f, 0.0f);
		gs_blend_state_push();
		gs_blend_function(GS_BLEND_ZERO, GS_BLEND_ONE);
		matrix4 before = {};
		matrix4 after = {};
		gs_matrix_get(&before);
		obs_source_video_render(draws.first);
		gs_matrix_get(&after);
		draws.matrixKept = std::memcmp(&before, &after, sizeof(matrix4)) == 0;
		draws.srgbKept = gs_framebuffer_srgb_enabled() == srgb;
		if (draws.second) {
			obs_source_video_render(draws.second);
		}
		gs_blend_state_pop();
		gs_matrix_pop();
		gs_set_linear_srgb(linear);
	};
	obs_register_source(&info);
}

OverlaySettings overlaysOf(OverlayItem item)
{
	OverlaySettings overlays;
	overlays.canvas = {static_cast<int32_t>(kCanvasWidth), static_cast<int32_t>(kCanvasHeight)};
	overlays.items.push_back(std::move(item));
	return overlays;
}

OverlayItem centered(obs_source_t *source, int32_t width, int32_t height, OverlayFit fit)
{
	OverlayItem item;
	item.uuid = obs_source_get_uuid(source);
	item.name = obs_source_get_name(source);
	item.anchor = OverlayAnchor::Center;
	item.width = width;
	item.height = height;
	item.fit = fit;
	return item;
}

// The largest difference between two pictures in any channel of any pixel.
int difference(const std::vector<Rgba> &a, const std::vector<Rgba> &b)
{
	int most = 0;
	for (size_t i = 0; i < a.size(); ++i) {
		for (size_t channel = 0; channel < a[i].size(); ++channel) {
			most = std::max(most, std::abs(int{a[i][channel]} - int{b[i][channel]}));
		}
	}
	return most;
}

// At 99%, the darkest an overlay just below full opacity gets, and two roundings more.
constexpr int kNearlyOpaque = 5;

// How far a picture just below full opacity can be from the opaque one. Direct3D filters with
// weights of 8 bits, and a sample on the edge between two of them can take either. OBS blends
// scenes in linear light, where such a step beside a white pixel is up to 13 levels of a black
// one. Overlays drawn 1/64 of a pixel away still fail.
int nearlyOpaque()
{
	constexpr int kFilterStep = 13;
	obs_enter_graphics();
	const bool direct3D11 = gs_get_device_type() == GS_DEVICE_DIRECT3D_11;
	obs_leave_graphics();
	return direct3D11 ? kNearlyOpaque + kFilterStep : kNearlyOpaque;
}

// Draws a composition with this overlay just below full opacity and compares it with the
// same overlay at full opacity, which OBS draws itself.
void checkPicture(obs_source_t *replay, Readback &canvas, OverlayItem item)
{
	const OBSSourceAutoRelease shown = obs_get_source_by_uuid(item.uuid.c_str());
	const HoldingScene user{shown};
	Composition composition(replay);
	composition.setOverlays(overlaysOf(item));
	composition.apply();
	const std::vector<Rgba> opaque = canvas.picture(composition.source());
	REQUIRE(difference(opaque, std::vector<Rgba>(opaque.size())) == 255);

	item.opacity = 99;
	composition.setOverlays(overlaysOf(item));
	composition.apply();
	CHECK(difference(canvas.picture(composition.source()), opaque) <= nearlyOpaque());
}

void waitForNextFrame()
{
	const uint32_t frames = obs_get_total_frames();
	REQUIRE(waitFor([&] { return obs_get_total_frames() - frames > 1; }, std::chrono::seconds(5)));
}

} // namespace

TEST_CASE_METHOD(ObsFixture, "an overlay below full opacity scales its colour and alpha alike", "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	const OBSSourceAutoRelease tone = obs_source_create(tapeloop::test::kToneId, "White", nullptr, nullptr);
	REQUIRE(tone);
	const OBSSourceAutoRelease half = createOverlayOpacity(tone, 50);
	REQUIRE(half);
	CHECK(obs_obj_is_private(half));
	CHECK(obs_source_get_width(half) == obs_source_get_width(tone));
	CHECK(obs_source_get_height(half) == obs_source_get_height(tone));

	Readback screen;
	const Rgba opaque = screen.draw(tone);
	CHECK(opaque == Rgba{255, 255, 255, 255});

	// White at half opacity, its colour premultiplied by its alpha.
	const Rgba drawn = screen.draw(half);
	CHECK(closeTo(drawn[3], 128));
	CHECK(closeTo(drawn[0], 128));
	CHECK(drawn[0] == drawn[1]);
	CHECK(drawn[1] == drawn[2]);

	// Nothing is allocated for a frame after the first.
	size_t allocations = 0;
	CHECK(screen.draw(half, &allocations) == drawn);
	CHECK(allocations == 0);
}

TEST_CASE_METHOD(ObsFixture, "an overlay is drawn at its new opacity by the source that drew it before",
		 "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	const OBSSceneAutoRelease nothing = obs_scene_create_private("Nothing");
	const OBSSourceAutoRelease tone = obs_source_create(tapeloop::test::kToneId, "White", nullptr, nullptr);
	REQUIRE(tone);
	const HoldingScene user{tone};
	OverlayItem item = centered(tone, 640, 360, OverlayFit::Stretch);
	item.opacity = 50;
	Composition composition(obs_scene_get_source(nothing));
	composition.setOverlays(overlaysOf(item));
	composition.apply();
	Readback canvas(kCanvasWidth, kCanvasHeight);
	CHECK(closeTo(canvas.draw(composition.source())[3], 128));
	const auto drawer = [&] {
		obs_source_t *source = nullptr;
		obs_source_enum_active_sources(
			composition.source(),
			[](obs_source_t *, obs_source_t *child, void *param) {
				*static_cast<obs_source_t **>(param) = child;
			},
			&source);
		return source;
	};
	const OBSWeakSourceAutoRelease before = obs_source_get_weak_source(drawer());

	// Only alpha: the scene blends its colours in linear light.
	for (const auto &[opacity, expected] : {std::pair{20, 51}, std::pair{0, 0}, std::pair{80, 204}}) {
		CAPTURE(opacity);
		item.opacity = opacity;
		// The graphics thread cannot start a frame before this one is drawn.
		obs_enter_graphics();
		composition.setOverlays(overlaysOf(item));
		composition.apply();
		const Rgba drawn = canvas.draw(composition.source());
		obs_leave_graphics();
		CHECK(closeTo(drawn[3], static_cast<uint8_t>(expected)));
		CHECK(obs_weak_source_references_source(before, drawer()));
	}
}

TEST_CASE_METHOD(ObsFixture, "an overlay below full opacity shows its target and lets go of it", "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	OBSSourceAutoRelease logo = createTestPattern(64, 36, "Logo");
	OBSWeakSourceAutoRelease weakLogo = obs_source_get_weak_source(logo);
	OBSSourceAutoRelease translucent = createOverlayOpacity(logo, 40);
	REQUIRE(translucent);
	CHECK(std::strcmp(obs_source_get_unversioned_id(translucent), kOverlayOpacityId) == 0);
	CHECK(overlayTarget(translucent) == logo.Get());
	CHECK(overlayTarget(logo) == logo.Get());
	CHECK(overlayTarget(nullptr) == nullptr);

	obs_source_t *found = nullptr;
	obs_source_enum_active_sources(
		translucent,
		[](obs_source_t *, obs_source_t *child, void *param) { *static_cast<obs_source_t **>(param) = child; },
		&found);
	CHECK(found == logo.Get());

	logo = nullptr;
	CHECK_FALSE(obs_weak_source_expired(weakLogo));
	translucent = nullptr;
	obs_wait_for_destroy_queue();
	CHECK(expires(weakLogo));
}

TEST_CASE_METHOD(ObsFixture, "an overlay below full opacity is not made for a key that is no UUID",
		 "[obs][composition]")
{
	// A collection edited by hand can hold such a source. libobs alone would read past an
	// empty key and take the longer one for the logo.
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	const OBSSourceAutoRelease logo = createTestPattern(64, 36, "Logo");
	const std::string longer = std::string(obs_source_get_uuid(logo)) + "0";
	for (const char *target : {"", longer.c_str(), static_cast<const char *>(nullptr)}) {
		const OBSDataAutoRelease settings = obs_data_create();
		if (target) {
			obs_data_set_string(settings, "target", target);
		}
		const OBSSourceAutoRelease made = obs_source_create_private(kOverlayOpacityId, "Hand-made", settings);
		REQUIRE(made);
		CHECK(obs_obj_get_data(made) == nullptr);
		CHECK(overlayTarget(made) == made.Get());
	}
}

TEST_CASE_METHOD(ObsFixture, "an overlay below full opacity is made only for a source a composition shows",
		 "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	const OBSSourceAutoRelease secret =
		obs_source_create_private(tapeloop::test::kTestPatternId, "Private", nullptr);
	const OBSSourceAutoRelease removed = createTestPattern(64, 36, "Removed");
	obs_source_remove(removed);
	const OBSSourceAutoRelease silence = obs_source_create(tapeloop::test::kSilenceId, "Silence", nullptr, nullptr);
	const OBSSourceAutoRelease unloaded = obs_source_create("plugin_not_loaded", "Unloaded", nullptr, nullptr);
	for (obs_source_t *target : {secret.Get(), removed.Get(), silence.Get(), unloaded.Get()}) {
		REQUIRE(target);
		CAPTURE(obs_source_get_name(target));
		const OBSSourceAutoRelease made = createOverlayOpacity(target, 50);
		CHECK_FALSE(made);
	}
}

TEST_CASE_METHOD(ObsFixture, "a public source of the overlay opacity type shows nothing", "[obs][composition]")
{
	// As a collection that names the type loads it.
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	const OBSSourceAutoRelease logo = createTestPattern(64, 36, "Logo");
	const OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_string(settings, "target", obs_source_get_uuid(logo));
	const OBSSourceAutoRelease made = obs_source_create(kOverlayOpacityId, "Public", settings, nullptr);
	REQUIRE(made);
	CHECK(obs_obj_get_data(made) == nullptr);
	CHECK(overlayTarget(made) == made.Get());
}

TEST_CASE_METHOD(ObsFixture, "an overlay below full opacity is not made without its effect", "[obs][composition]")
{
	const OBSSourceAutoRelease logo = createTestPattern(64, 36, "Logo");

	SECTION("the effect file is missing")
	{
		registerOverlayOpacity(TAPELOOP_TEST_DATA_DIR "/no-such.effect");
		const tapeloop::test::LogCounter said("The overlay opacity effect");
		CHECK(createOverlayOpacity(logo, 50) == nullptr);
		CHECK(said.lines == 1);
	}
	SECTION("module load found no effect")
	{
		registerOverlayOpacity({});
		const tapeloop::test::LogCounter said("The overlay opacity effect");
		CHECK(createOverlayOpacity(logo, 50) == nullptr);
		CHECK(said.lines == 0);
	}
	SECTION("the type is not registered")
	{
		CHECK(createOverlayOpacity(logo, 50) == nullptr);
	}
	CHECK(createOverlayOpacity(nullptr, 50) == nullptr);
}

TEST_CASE_METHOD(ObsFixture, "an overlay below full opacity is drawn at the size it is shown", "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	registerNoise();
	// It draws nothing, so the canvas is black but for the overlay.
	const OBSSceneAutoRelease nothing = obs_scene_create_private("Nothing");
	const OBSSourceAutoRelease noise = obs_source_create(kNoiseId, "Noise", nullptr, nullptr);
	REQUIRE(noise);
	Readback canvas(kCanvasWidth, kCanvasHeight);

	struct Case {
		const char *name;
		int32_t width;
		int32_t height;
		OverlayFit fit;
		Size texture;
	};
	for (const Case &shown : {
		     Case{"whole, in proportion", 80, 80, OverlayFit::Inner, {80, 48}},
		     Case{"with part of a pixel", 90, 50, OverlayFit::Inner, {83, 50}},
		     Case{"from the middle of a pixel", 75, 61, OverlayFit::Inner, {75, 45}},
		     Case{"stretched, smaller", 61, 33, OverlayFit::Stretch, {61, 33}},
		     Case{"stretched, higher than the source", 80, 150, OverlayFit::Stretch, {80, 120}},
		     Case{"in a box larger than the source", 400, 300, OverlayFit::Inner, kNoiseSize},
		     Case{"at the source's size", 200, 120, OverlayFit::Inner, kNoiseSize},
		     Case{"filling a box of its proportions", 100, 60, OverlayFit::Fill, {100, 60}},
		     // OBS crops it in a texture of its own.
		     Case{"filling a box of others", 80, 80, OverlayFit::Fill, kNoiseSize},
	     }) {
		CAPTURE(shown.name);
		const OverlayItem item = centered(noise, shown.width, shown.height, shown.fit);
		checkPicture(obs_scene_get_source(nothing), canvas, item);
		CHECK(drawnInto(noise) == shown.texture);
	}
	// Every anchor puts it elsewhere in its box.
	for (const OverlayAnchor anchor : {OverlayAnchor::TopLeft, OverlayAnchor::Top, OverlayAnchor::Right,
					   OverlayAnchor::Bottom, OverlayAnchor::BottomRight}) {
		CAPTURE(static_cast<int>(anchor));
		OverlayItem item = centered(noise, 75, 61, OverlayFit::Inner);
		item.anchor = anchor;
		checkPicture(obs_scene_get_source(nothing), canvas, item);
		CHECK(drawnInto(noise) == Size{75, 45});
	}
}

TEST_CASE_METHOD(ObsFixture, "an overlay below full opacity ends on the pixel that OBS ends it on",
		 "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	registerNoise();
	const OBSSourceAutoRelease noise = obs_source_create(kNoiseId, "Noise", nullptr, nullptr);
	REQUIRE(noise);
	const OBSSourceAutoRelease faded = createOverlayOpacity(noise, 99);
	REQUIRE(faded);
	Readback canvas(kCanvasWidth, kCanvasHeight);
	// The far edges just before, on and just past the middle of a pixel, by less and by
	// more than half of the 1/256 that an edge is rounded to. OBS rounds the near ones to
	// half a pixel.
	for (const float edge : {0.497f, 0.499f, 0.5f, 0.501f, 0.503f}) {
		CAPTURE(edge);
		const auto draw = [&](obs_source_t *source) {
			const OBSSceneAutoRelease scene = obs_scene_create_private("Edges");
			obs_sceneitem_t *item = obs_scene_add(scene, source);
			obs_transform_info info = {};
			vec2_set(&info.pos, 10.0f, 20.0f);
			vec2_set(&info.scale, (90.0f + edge) / static_cast<float>(kNoiseSize.width),
				 (50.0f + edge) / static_cast<float>(kNoiseSize.height));
			info.alignment = OBS_ALIGN_LEFT | OBS_ALIGN_TOP;
			obs_sceneitem_set_info2(item, &info);
			return canvas.picture(obs_scene_get_source(scene));
		};
		const std::vector<Rgba> opaque = draw(noise);
		REQUIRE(difference(opaque, std::vector<Rgba>(opaque.size())) == 255);
		waitForNextFrame();
		CHECK(difference(draw(faded), opaque) <= nearlyOpaque());
		const uint32_t past = edge > 0.502f ? 1 : 0;
		CHECK(drawnInto(noise) == Size{90 + past, 50 + past});
	}
}

TEST_CASE_METHOD(ObsFixture,
		 "an overlay below full opacity is drawn whole where drawing it smaller would change its picture",
		 "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	registerNoise();
	registerIdleFilter();
	const OBSSceneAutoRelease nothing = obs_scene_create_private("Nothing");
	const OBSSourceAutoRelease noise = obs_source_create(kNoiseId, "Noise", nullptr, nullptr);
	REQUIRE(noise);
	Readback canvas(kCanvasWidth, kCanvasHeight);
	OverlayItem item = centered(noise, 80, 80, OverlayFit::Inner);

	SECTION("cropped")
	{
		item.crop = {10, 20, 30, 0};
		checkPicture(obs_scene_get_source(nothing), canvas, item);
		CHECK(drawnInto(noise) == kNoiseSize);
	}
	SECTION("blended")
	{
		item.blend = OverlayBlend::Screen;
		checkPicture(obs_scene_get_source(nothing), canvas, item);
		CHECK(drawnInto(noise) == kNoiseSize);
	}
	SECTION("a scene")
	{
		const NestedScene scene(noise);
		item = centered(scene.source(), 80, 80, OverlayFit::Inner);
		checkPicture(obs_scene_get_source(nothing), canvas, item);
		CHECK(drawnInto(noise) == Size{kCanvasWidth, kCanvasHeight});
	}
	SECTION("filtered")
	{
		const OBSSourceAutoRelease filter = obs_source_create_private(kIdleFilterId, "Idle", nullptr);
		obs_source_filter_add(noise, filter);
		checkPicture(obs_scene_get_source(nothing), canvas, item);
		CHECK(drawnInto(noise) == kNoiseSize);
		obs_source_filter_remove(noise, filter);
	}
	SECTION("deinterlaced")
	{
		obs_source_set_deinterlace_mode(noise, OBS_DEINTERLACE_MODE_BLEND);
		checkPicture(obs_scene_get_source(nothing), canvas, item);
		CHECK(drawnInto(noise) == kNoiseSize);
	}
	SECTION("without sRGB")
	{
		const OBSSourceAutoRelease plain = obs_source_create(kNoiseWithoutSrgbId, "Plain", nullptr, nullptr);
		const HoldingScene user{plain};
		Composition composition(obs_scene_get_source(nothing));
		item = centered(plain, 80, 80, OverlayFit::Inner);
		item.opacity = 50;
		composition.setOverlays(overlaysOf(item));
		composition.apply();
		canvas.picture(composition.source());
		CHECK(drawnInto(plain) == kNoiseSize);
	}
}

TEST_CASE_METHOD(ObsFixture, "an overlay below full opacity follows its box while it shows", "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	registerNoise();
	const OBSSceneAutoRelease nothing = obs_scene_create_private("Nothing");
	const OBSSourceAutoRelease noise = obs_source_create(kNoiseId, "Noise", nullptr, nullptr);
	REQUIRE(noise);
	const HoldingScene user{noise};
	Readback canvas(kCanvasWidth, kCanvasHeight);
	Composition faded(obs_scene_get_source(nothing));
	Composition opaque(obs_scene_get_source(nothing));
	const auto draw = [&](const OverlayItem &item) {
		OverlayItem translucent = item;
		translucent.opacity = 99;
		opaque.setOverlays(overlaysOf(item));
		opaque.apply();
		faded.setOverlays(overlaysOf(translucent));
		faded.apply();
		const std::vector<Rgba> expected = canvas.picture(opaque.source());
		// It is drawn into its texture once a frame.
		waitForNextFrame();
		CHECK(difference(canvas.picture(faded.source()), expected) <= kNearlyOpaque);
		return drawnInto(noise);
	};

	OverlayItem item = centered(noise, 80, 80, OverlayFit::Inner);
	CHECK(draw(item) == Size{80, 48});
	item.width = 50;
	CHECK(draw(item) == Size{50, 30});
	item.width = 300;
	item.height = 300;
	CHECK(draw(item) == kNoiseSize);
	item.width = 150;
	item.x = 41;
	CHECK(draw(item) == Size{150, 90});
	item.crop.left = 20;
	CHECK(draw(item) == kNoiseSize);
	item.crop.left = 0;
	CHECK(draw(item) == Size{150, 90});

	// Shown again without a change, nothing is allocated for it.
	size_t allocations = 0;
	waitForNextFrame();
	canvas.picture(faded.source(), &allocations);
	CHECK(allocations == 0);
	CHECK(drawnInto(noise) == Size{150, 90});

	// OBS draws the program at the size of the canvas too.
	obs_set_output_source(0, faded.source());
	waitForNextFrame();
	CHECK(drawnInto(noise) == Size{150, 90});
	obs_set_output_source(0, nullptr);
}

TEST_CASE_METHOD(ObsFixture, "the video memory of the overlays below full opacity follows their textures",
		 "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	registerNoise();
	const OBSSceneAutoRelease nothing = obs_scene_create_private("Nothing");
	const OBSSourceAutoRelease noise = obs_source_create(kNoiseId, "Noise", nullptr, nullptr);
	REQUIRE(noise);
	const HoldingScene user{noise};
	Readback canvas(kCanvasWidth, kCanvasHeight);
	const auto show = [&](Composition &composition, const OverlayItem &item) {
		composition.setOverlays(overlaysOf(item));
		composition.apply();
		waitForNextFrame();
		canvas.picture(composition.source());
	};
	constexpr uint64_t kPixelBytes = 4;
	REQUIRE(overlayTextureBytes() == 0);

	auto onAir = std::make_unique<Composition>(obs_scene_get_source(nothing));
	OverlayItem item = centered(noise, 80, 80, OverlayFit::Inner);
	show(*onAir, item);
	CHECK(overlayTextureBytes() == 0);
	item.opacity = 50;
	show(*onAir, item);
	CHECK(overlayTextureBytes() == 80 * 48 * kPixelBytes);

	// The editor's preview has textures of its own.
	auto edited = std::make_unique<Composition>(obs_scene_get_source(nothing));
	item.width = 50;
	show(*edited, item);
	CHECK(overlayTextureBytes() == (80 * 48 + 50 * 30) * kPixelBytes);
	item.width = 60;
	show(*edited, item);
	CHECK(overlayTextureBytes() == (80 * 48 + 60 * 36) * kPixelBytes);

	edited.reset();
	obs_wait_for_destroy_queue();
	CHECK(overlayTextureBytes() == 80 * 48 * kPixelBytes);
	onAir.reset();
	obs_wait_for_destroy_queue();
	CHECK(overlayTextureBytes() == 0);
}

TEST_CASE_METHOD(ObsFixture, "an overlay below full opacity leaves the graphics as it found them for the next one",
		 "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	registerTwoDraws();
	const OBSSourceAutoRelease tone = obs_source_create(tapeloop::test::kToneId, "White", nullptr, nullptr);
	const OBSSourceAutoRelease faded = createOverlayOpacity(tone, 50);
	const OBSSourceAutoRelease both = obs_source_create_private(kTwoDrawsId, "Both", nullptr);
	REQUIRE(faded);
	auto *draws = static_cast<TwoDraws *>(obs_obj_get_data(both));
	REQUIRE(draws);
	draws->first = faded;
	Readback screen;
	const Rgba alone = screen.draw(both);
	CHECK(alone[3] > 0);
	CHECK(alone[3] < 255);
	CHECK(draws->matrixKept);
	CHECK(draws->srgbKept);

	draws->second = tone;
	// It is drawn into its texture once a frame.
	waitForNextFrame();
	CHECK(screen.draw(both) == alone);
}

TEST_CASE_METHOD(ObsFixture, "an overlay below full opacity is drawn turned and mirrored as its source is",
		 "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	registerNoise();
	const OBSSourceAutoRelease noise = obs_source_create(kNoiseId, "Noise", nullptr, nullptr);
	const OBSSourceAutoRelease whole = createOverlayOpacity(noise, 100);
	REQUIRE(whole);
	float turn = 0;
	vec2 scale = {};
	SECTION("turned")
	{
		turn = 30;
		vec2_set(&scale, 1.0f, 1.0f);
	}
	SECTION("mirrored from left to right")
	{
		vec2_set(&scale, -0.5f, 0.5f);
	}
	SECTION("mirrored from top to bottom")
	{
		vec2_set(&scale, 0.5f, -0.5f);
	}
	Readback canvas(kCanvasWidth, kCanvasHeight);
	const auto drawn = [&](obs_source_t *source) {
		const OBSSceneAutoRelease scene = obs_scene_create_private("Turned");
		obs_sceneitem_t *item = obs_scene_add(scene, source);
		vec2 middle = {};
		vec2_set(&middle, 320.0f, 180.0f);
		obs_sceneitem_set_pos(item, &middle);
		obs_sceneitem_set_alignment(item, OBS_ALIGN_CENTER);
		obs_sceneitem_set_scale(item, &scale);
		obs_sceneitem_set_rot(item, turn);
		return canvas.picture(obs_scene_get_source(scene));
	};
	const std::vector<Rgba> expected = drawn(noise);
	REQUIRE(difference(expected, std::vector<Rgba>(expected.size())) == 255);
	CHECK(difference(drawn(whole), expected) <= nearlyOpaque());
}

TEST_CASE_METHOD(ObsFixture, "an overlay below full opacity draws its source once a frame", "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	registerNoise();
	registerTwoDraws();
	const OBSSourceAutoRelease noise = obs_source_create(kNoiseId, "Noise", nullptr, nullptr);
	const OBSSourceAutoRelease faded = createOverlayOpacity(noise, 50);
	REQUIRE(faded);
	const OBSSourceAutoRelease both = obs_source_create_private(kTwoDrawsId, "Two views", nullptr);
	auto &views = *static_cast<TwoDraws *>(obs_obj_get_data(both));
	views.first = faded;
	views.second = faded;
	Readback canvas;
	// On the graphics thread, as a tick between the two draws would make them two frames.
	auto drawBoth = [&] {
		canvas.draw(both);
	};
	obs_queue_task(
		OBS_TASK_GRAPHICS, [](void *param) noexcept { (*static_cast<decltype(drawBoth) *>(param))(); },
		&drawBoth, true);
	CHECK(static_cast<Noise *>(obs_obj_get_data(noise))->draws == 1);
}

TEST_CASE_METHOD(ObsFixture, "an overlay below full opacity keeps nothing of the picture before", "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	registerNoise();
	const OBSSourceAutoRelease noise = obs_source_create(kNoiseId, "Noise", nullptr, nullptr);
	const OBSSourceAutoRelease faded = createOverlayOpacity(noise, 50);
	REQUIRE(faded);
	Readback canvas;
	REQUIRE(canvas.draw(faded)[3] != 0);
	obs_enter_graphics();
	static_cast<Noise *>(obs_obj_get_data(noise))->blank = true;
	obs_leave_graphics();
	waitForNextFrame();
	CHECK(canvas.draw(faded) == Rgba{});
}

TEST_CASE_METHOD(ObsFixture, "an overlay below full opacity is the parent of its source for OBS", "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	const OBSSourceAutoRelease logo = createTestPattern(64, 36, "Logo");
	const OBSSourceAutoRelease faded = createOverlayOpacity(logo, 40);
	REQUIRE(faded);
	obs_source_t *found = nullptr;
	obs_source_enum_active_sources(
		faded,
		[](obs_source_t *parent, obs_source_t *, void *param) {
			*static_cast<obs_source_t **>(param) = parent;
		},
		&found);
	CHECK(found == faded.Get());
}

TEST_CASE_METHOD(ObsFixture, "an overlay below full opacity whose source was removed draws nothing",
		 "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	const OBSSourceAutoRelease logo = createTestPattern(64, 64, "Logo");
	const OBSSourceAutoRelease faded = createOverlayOpacity(logo, 50);
	REQUIRE(faded);
	Readback canvas;
	REQUIRE(canvas.draw(faded)[3] != 0);
	obs_source_remove(logo);
	CHECK(canvas.draw(faded) == Rgba{});
}

TEST_CASE_METHOD(ObsFixture,
		 "an overlay below full opacity is not made with an effect that does not compile or lacks a parameter",
		 "[obs][composition]")
{
	const char *lacking = GENERATE("image", "opacity", "technique");
	CAPTURE(lacking);
	std::ifstream whole(TAPELOOP_OPACITY_EFFECT);
	std::string text((std::istreambuf_iterator<char>(whole)), std::istreambuf_iterator<char>());
	REQUIRE_FALSE(text.empty());
	const std::string name(lacking);
	for (size_t at = text.find(name); at != std::string::npos; at = text.find(name, at + 1)) {
		text.replace(at, name.size(), "other");
	}
	const tapeloop::test::TempDirectory folder;
	const std::filesystem::path damaged = folder.path() / "damaged.effect";
	std::ofstream(damaged) << text;

	registerOverlayOpacity(tapeloop::utf8FromPath(damaged));
	const OBSSourceAutoRelease logo = createTestPattern(64, 36, "Logo");
	const tapeloop::test::LogCounter said("The overlay opacity effect");
	CHECK(createOverlayOpacity(logo, 50) == nullptr);
	CHECK(said.lines == 1);
}

TEST_CASE_METHOD(ObsFixture, "an overlay below full opacity is drawn in the colour space its target is drawn in",
		 "[obs][composition]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	// A source of an HDR picture, which it gives in the colour space it is asked for.
	obs_source_info info = {};
	info.id = "tapeloop_test_wide";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB;
	info.get_name = [](void *) noexcept {
		return "Tapeloop test wide colours";
	};
	info.create = [](obs_data_t *, obs_source_t *source) noexcept -> void * {
		return source;
	};
	info.destroy = [](void *) noexcept {
	};
	info.get_width = [](void *) noexcept -> uint32_t {
		return 64;
	};
	info.get_height = [](void *) noexcept -> uint32_t {
		return 36;
	};
	info.video_render = [](void *, gs_effect_t *) noexcept {
	};
	info.video_get_color_space = [](void *, size_t count, const gs_color_space *preferred) noexcept {
		return count > 0 ? preferred[0] : GS_CS_SRGB;
	};
	obs_register_source(&info);
	const OBSSourceAutoRelease wide = obs_source_create(info.id, "Wide", nullptr, nullptr);
	const OBSSourceAutoRelease faded = createOverlayOpacity(wide, 50);
	REQUIRE(faded);

	// The bytes of a pixel of its texture, drawn on a canvas of that kind.
	const auto drawnOn = [&](gs_color_format format, gs_color_space space) {
		CHECK(obs_source_get_color_space(faded, 1, &space) == space);
		// It is drawn into its texture once a frame.
		waitForNextFrame();
		obs_enter_graphics();
		gs_texrender_t *target = gs_texrender_create(format, GS_ZS_NONE);
		if (gs_texrender_begin_with_color_space(target, 64, 64, space)) {
			obs_source_video_render(faded);
			gs_texrender_end(target);
		}
		gs_texrender_destroy(target);
		obs_leave_graphics();
		return overlayTextureBytes() / (64 * 36);
	};
	CHECK(drawnOn(GS_RGBA, GS_CS_SRGB) == 4);
	CHECK(drawnOn(GS_RGBA16F, GS_CS_709_EXTENDED) == 8);
	CHECK(drawnOn(GS_RGBA, GS_CS_SRGB) == 4);
}
