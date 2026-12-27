// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "GraphicsRace.hpp"
#include "HoldingScene.hpp"
#include "ObsFixture.hpp"
#include "ShowingWatch.hpp"
#include "TestPattern.hpp"

#include "core/OverlayLayout.hpp"
#include "obs/OverlayOpacity.hpp"
#include "obs/PreviewRenderer.hpp"

#include <catch2/catch_test_macros.hpp>
#include <obs.hpp>
#include <xcb/xcb.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <utility>

using tapeloop::OverlayItem;
using tapeloop::OverlaySettings;
using tapeloop::obs::PreviewFrame;
using tapeloop::obs::PreviewRenderer;
using tapeloop::obs::registerOverlayOpacity;
using tapeloop::test::createTestPattern;
using tapeloop::test::expires;
using tapeloop::test::HoldingScene;
using tapeloop::test::NestedScene;
using tapeloop::test::ObsFixture;
using tapeloop::test::ShowingWatch;
using tapeloop::test::SlowDraw;
using tapeloop::test::waitFor;
using tapeloop::test::Watchdog;
using namespace std::chrono_literals;

namespace {

// A top-level window of the X server the harness runs on, for OBS to draw into.
class TestWindow {
public:
	TestWindow(uint16_t width, uint16_t height) : connection_(xcb_connect(nullptr, nullptr))
	{
		if (xcb_connection_has_error(connection_) != 0) {
			return;
		}
		const xcb_screen_t *screen = xcb_setup_roots_iterator(xcb_get_setup(connection_)).data;
		window_ = xcb_generate_id(connection_);
		xcb_create_window(connection_, XCB_COPY_FROM_PARENT, window_, screen->root, 0, 0, width, height, 0,
				  XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, 0, nullptr);
		xcb_map_window(connection_, window_);
		// A round trip, so the window is mapped before OBS puts its own inside.
		std::free(xcb_get_input_focus_reply(connection_, xcb_get_input_focus(connection_), nullptr));
	}

	~TestWindow()
	{
		if (window_ != 0) {
			xcb_destroy_window(connection_, window_);
		}
		xcb_disconnect(connection_);
	}

	TestWindow(const TestWindow &) = delete;
	TestWindow &operator=(const TestWindow &) = delete;
	TestWindow(TestWindow &&) = delete;
	TestWindow &operator=(TestWindow &&) = delete;

	uint32_t id() const noexcept { return window_; }

	void resize(uint32_t width, uint32_t height)
	{
		const std::array<uint32_t, 2> size{width, height};
		xcb_configure_window(connection_, window_, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT,
				     size.data());
		xcb_flush(connection_);
	}

	// As 0xRRGGBB, what is on screen at that point, OBS's window included.
	std::optional<uint32_t> pixel(int16_t x, int16_t y) const
	{
		const std::unique_ptr<xcb_get_image_reply_t, decltype(&std::free)> reply(
			xcb_get_image_reply(connection_,
					    xcb_get_image(connection_, XCB_IMAGE_FORMAT_Z_PIXMAP, window_, x, y, 1, 1,
							  UINT32_MAX),
					    nullptr),
			&std::free);
		if (!reply || xcb_get_image_data_length(reply.get()) < 4) {
			return std::nullopt;
		}
		uint32_t value = 0;
		std::memcpy(&value, xcb_get_image_data(reply.get()), sizeof(value));
		return value & 0xFFFFFFU;
	}

private:
	xcb_connection_t *connection_;
	xcb_window_t window_ = 0;
};

gs_init_data displayOf(const TestWindow &window, uint32_t width, uint32_t height)
{
	gs_init_data info = {};
	info.cx = width;
	info.cy = height;
	info.format = GS_BGRA;
	info.zsformat = GS_ZS_NONE;
	info.window.id = window.id();
	return info;
}

OverlaySettings overlaysOf(obs_source_t *source)
{
	OverlaySettings overlays;
	overlays.canvas = {640, 360};
	OverlayItem item;
	item.uuid = obs_source_get_uuid(source);
	item.name = obs_source_get_name(source);
	item.x = 320;
	item.y = 180;
	item.width = 160;
	item.height = 90;
	overlays.items.push_back(item);
	return overlays;
}

bool near(std::optional<uint32_t> pixel, uint32_t expected)
{
	if (!pixel) {
		return false;
	}
	for (int shift = 0; shift < 24; shift += 8) {
		const int got = static_cast<int>((*pixel >> shift) & 0xFFU);
		const int want = static_cast<int>((expected >> shift) & 0xFFU);
		if (std::abs(got - want) > 2) {
			return false;
		}
	}
	return true;
}

} // namespace

TEST_CASE_METHOD(ObsFixture, "the overlay preview draws the canvas, an overlay and its selection into a window",
		 "[obs][preview]")
{
	TestWindow window(400, 300);
	REQUIRE(window.id() != 0);
	OBSSourceAutoRelease overlay = createTestPattern(160, 90, "Overlay");
	const HoldingScene user{overlay};
	PreviewRenderer preview;
	preview.setOverlays(overlaysOf(overlay), 0);
	// The canvas at half its size, centered: 320x180 from (40, 60). The overlay's box is
	// at (200, 150), 80x45.
	preview.setFrame({40.0f, 60.0f, 320.0f, 180.0f, 8.0f, 2.0f});
	preview.setEnabled(true);
	REQUIRE(preview.createDisplay(displayOf(window, 400, 300)));
	CHECK(preview.showing());

	const auto drawn = [&] {
		return near(window.pixel(100, 100), 0x5A5A5A);
	};
	REQUIRE(waitFor(drawn, 5s));
	CHECK(near(window.pixel(10, 10), 0x202020));
	CHECK(near(window.pixel(380, 280), 0x202020));
	// The top edge, a corner handle and the middle handle of the bottom edge.
	CHECK(near(window.pixel(240, 150), 0xFF0000));
	CHECK(near(window.pixel(197, 147), 0xFF0000));
	CHECK(near(window.pixel(240, 198), 0xFF0000));
	// The overlay, which is not the placeholder.
	CHECK_FALSE(near(window.pixel(230, 185), 0x5A5A5A));

	// Without a selection, the box goes.
	preview.setOverlays(overlaysOf(overlay), std::nullopt);
	CHECK(waitFor([&] { return !near(window.pixel(240, 150), 0xFF0000); }, 5s));

	preview.setEnabled(false);
	CHECK_FALSE(preview.showing());
	preview.destroyDisplay();
	CHECK_FALSE(preview.hasDisplay());
}

TEST_CASE_METHOD(ObsFixture, "the overlay preview shows its overlays only while it draws", "[obs][preview]")
{
	TestWindow window(200, 150);
	REQUIRE(window.id() != 0);
	OBSSourceAutoRelease overlay = createTestPattern(160, 90, "Overlay");
	const HoldingScene user{overlay};
	PreviewRenderer preview;
	preview.setOverlays(overlaysOf(overlay), std::nullopt);
	preview.setFrame({0.0f, 0.0f, 200.0f, 112.5f, 8.0f, 1.0f});
	CHECK_FALSE(obs_source_showing(overlay));

	// Enabled before there is a display: nothing draws yet.
	preview.setEnabled(true);
	CHECK_FALSE(preview.showing());
	CHECK_FALSE(obs_source_showing(overlay));
	REQUIRE(preview.createDisplay(displayOf(window, 200, 150)));
	CHECK(preview.createDisplay(displayOf(window, 200, 150)));
	CHECK(obs_source_showing(overlay));

	preview.setEnabled(false);
	CHECK_FALSE(obs_source_showing(overlay));
	preview.setEnabled(true);
	CHECK(obs_source_showing(overlay));
	preview.resize(300, 200);
	preview.updateColorSpace();

	// The window going away takes the display with it, and the overlay is no longer shown.
	preview.destroyDisplay();
	CHECK_FALSE(preview.showing());
	CHECK_FALSE(obs_source_showing(overlay));
	CHECK(preview.enabled());
}

TEST_CASE_METHOD(ObsFixture, "an overlay preview without its display lets go of everything", "[obs][preview]")
{
	TestWindow window(200, 150);
	REQUIRE(window.id() != 0);
	OBSSourceAutoRelease overlay = createTestPattern(160, 90, "Overlay");
	const HoldingScene user{overlay};
	OBSWeakSourceAutoRelease weakComposition;
	{
		PreviewRenderer preview;
		preview.setOverlays(overlaysOf(overlay), 0);
		preview.setEnabled(true);
		REQUIRE(preview.createDisplay(displayOf(window, 200, 150)));
		REQUIRE(preview.composition());
		weakComposition = obs_source_get_weak_source(preview.composition());
		CHECK(obs_source_showing(overlay));
	}
	CHECK_FALSE(obs_source_showing(overlay));
	CHECK(expires(weakComposition));
}

TEST_CASE_METHOD(ObsFixture, "an edit in the overlay preview does not hide the other overlays", "[obs][preview]")
{
	registerOverlayOpacity(TAPELOOP_OPACITY_EFFECT);
	TestWindow window(200, 150);
	REQUIRE(window.id() != 0);
	const OBSSourceAutoRelease other = createTestPattern(160, 90, "Other");
	const OBSSourceAutoRelease edited = createTestPattern(160, 90, "Edited");
	const HoldingScene user{other, edited};
	OverlaySettings overlays = overlaysOf(other);
	overlays.items.push_back(overlaysOf(edited).items[0]);
	PreviewRenderer preview;
	preview.setOverlays(overlays, 1);
	preview.setFrame({0.0f, 0.0f, 200.0f, 112.5f, 8.0f, 1.0f});
	preview.setEnabled(true);
	REQUIRE(preview.createDisplay(displayOf(window, 200, 150)));

	const ShowingWatch watch(preview.composition(), {other});
	for (const int32_t opacity : {100, 99, 50, 0, 100}) {
		overlays.items[1].opacity = opacity;
		preview.setOverlays(overlays, 1);
	}
	overlays.items[1].visible = false;
	preview.setOverlays(overlays, 1);
	CHECK_FALSE(obs_source_showing(edited));
	overlays.items[1].visible = true;
	preview.setOverlays(overlays, 1);
	CHECK(obs_source_showing(edited));
	CHECK(watch.gaps() == 0);
	CHECK(obs_source_showing(other));
}

TEST_CASE_METHOD(ObsFixture, "the overlay preview lets go of an overlay the user deletes and shows it when undone",
		 "[obs][preview]")
{
	TestWindow window(200, 150);
	REQUIRE(window.id() != 0);
	OBSSourceAutoRelease logo = createTestPattern(160, 90, "Logo");
	const OBSWeakSourceAutoRelease weakLogo = obs_source_get_weak_source(logo);
	const OBSDataAutoRelease saved = obs_save_source(logo);
	HoldingScene user{logo};
	const OverlaySettings overlays = overlaysOf(logo);
	PreviewRenderer preview;
	preview.setOverlays(overlays, 0);
	preview.setFrame({0.0f, 0.0f, 200.0f, 112.5f, 8.0f, 1.0f});
	preview.setEnabled(true);
	REQUIRE(preview.createDisplay(displayOf(window, 200, 150)));
	REQUIRE(obs_source_showing(logo));

	user.remove(logo);
	logo = nullptr;
	obs_wait_for_destroy_queue();
	// The preview alone keeps it, so that OBS undoes the deletion with this same source.
	logo = obs_get_source_by_name("Logo");
	REQUIRE(logo);
	user.add(logo);
	preview.setOverlays(overlays, 0);
	CHECK(obs_source_showing(logo));

	user.remove(logo);
	logo = nullptr;
	preview.setOverlays(overlays, 0);
	obs_wait_for_destroy_queue();
	CHECK(expires(weakLogo));

	logo = obs_load_source(saved);
	REQUIRE(logo);
	user.add(logo);
	preview.setOverlays(overlays, 0);
	CHECK(obs_source_showing(logo));
}

TEST_CASE_METHOD(ObsFixture, "the overlay preview shows and hides an overlay while it is drawn", "[obs][preview]")
{
	REQUIRE(ObsFixture::resetCanvas({640, 360, 60}) == OBS_VIDEO_SUCCESS);
	TestWindow window(200, 150);
	TestWindow slowWindow(16, 16);
	REQUIRE(window.id() != 0);
	REQUIRE(slowWindow.id() != 0);
	OBSSourceAutoRelease content = createTestPattern(160, 90, "Overlay");
	const NestedScene board(content);
	const OverlaySettings shown = overlaysOf(board.source());
	OverlaySettings hidden = shown;
	hidden.items[0].visible = false;
	PreviewRenderer preview;
	preview.setFrame({0.0f, 0.0f, 200.0f, 112.5f, 8.0f, 1.0f});
	preview.setEnabled(true);
	REQUIRE(preview.createDisplay(displayOf(window, 200, 150)));
	// OBS draws its displays in turn, the last one made first.
	const gs_init_data slowInfo = displayOf(slowWindow, 16, 16);
	SlowDraw slow;
	OBSDisplay slowDisplay = obs_display_create(&slowInfo, 0);
	REQUIRE(slowDisplay);
	obs_display_add_draw_callback(slowDisplay, SlowDraw::draw, &slow);

	Watchdog watchdog;
	for (int round = 0; round < 10; ++round) {
		watchdog.step("showing the overlay");
		preview.setOverlays(shown, 0);
		slow.waitForFrame();
		watchdog.step("hiding the overlay");
		preview.setOverlays(hidden, 0);
		slow.waitForFrame();
	}
	obs_display_remove_draw_callback(slowDisplay, SlowDraw::draw, &slow);
}

TEST_CASE_METHOD(ObsFixture, "the overlay preview draws the whole outline of the selection, and its eight handles",
		 "[obs][preview]")
{
	TestWindow window(400, 300);
	REQUIRE(window.id() != 0);
	const OBSSourceAutoRelease overlay = createTestPattern(160, 90, "Overlay");
	const HoldingScene user{overlay};
	PreviewRenderer preview;
	preview.setOverlays(overlaysOf(overlay), 0);
	// The box of the selection is 80x45 at (200, 150), its lines 2 pixels wide and its handles 8.
	preview.setFrame({40.0f, 60.0f, 320.0f, 180.0f, 8.0f, 2.0f});
	preview.setEnabled(true);
	REQUIRE(preview.createDisplay(displayOf(window, 400, 300)));
	const auto selection = [&window](int x, int y) {
		return near(window.pixel(static_cast<int16_t>(x), static_cast<int16_t>(y)), 0xFF0000);
	};
	REQUIRE(waitFor([&] { return selection(197, 147); }, 5s));

	// The lines between the handles, inside the box.
	CHECK(selection(220, 151));
	CHECK(selection(220, 193));
	CHECK(selection(201, 160));
	CHECK(selection(278, 160));
	CHECK_FALSE(selection(220, 153));
	CHECK_FALSE(selection(220, 191));
	CHECK_FALSE(selection(203, 160));
	CHECK_FALSE(selection(276, 160));
	CHECK_FALSE(selection(220, 196));
	CHECK_FALSE(selection(281, 160));
	// The part of each handle outside the box, and none in its middle or past it.
	for (const auto &[x, y] :
	     {std::pair{197, 147}, {240, 147}, {282, 147}, {197, 172}, {282, 172}, {197, 197}, {240, 197}, {282, 197}}) {
		CAPTURE(x, y);
		CHECK(selection(x, y));
	}
	CHECK_FALSE(selection(240, 172));
	CHECK_FALSE(selection(320, 150));
	CHECK_FALSE(selection(240, 217));
}

TEST_CASE_METHOD(ObsFixture, "the overlay preview draws no selection for an overlay that is not shown",
		 "[obs][preview]")
{
	TestWindow window(400, 300);
	REQUIRE(window.id() != 0);
	const OBSSourceAutoRelease overlay = createTestPattern(160, 90, "Overlay");
	const HoldingScene user{overlay};
	OverlaySettings overlays = overlaysOf(overlay);
	std::optional<size_t> selected = 0;
	SECTION("none is selected")
	{
		selected = std::nullopt;
	}
	SECTION("the selected one is hidden")
	{
		overlays.items[0].visible = false;
	}
	SECTION("the selected one is no longer there")
	{
		selected = 1;
	}
	PreviewRenderer preview;
	preview.setOverlays(overlays, selected);
	preview.setFrame({40.0f, 60.0f, 320.0f, 180.0f, 8.0f, 2.0f});
	preview.setEnabled(true);
	REQUIRE(preview.createDisplay(displayOf(window, 400, 300)));
	REQUIRE(waitFor([&] { return near(window.pixel(100, 100), 0x5A5A5A); }, 5s));
	CHECK_FALSE(near(window.pixel(197, 147), 0xFF0000));
	// Nor at the canvas's corner, where an empty box would be.
	CHECK(near(window.pixel(37, 57), 0x202020));
	CHECK(near(window.pixel(42, 62), 0x5A5A5A));
}

TEST_CASE_METHOD(ObsFixture, "the overlay preview draws only its background without room for the canvas",
		 "[obs][preview]")
{
	TestWindow window(400, 300);
	REQUIRE(window.id() != 0);
	const OBSSourceAutoRelease overlay = createTestPattern(160, 90, "Overlay");
	const HoldingScene user{overlay};
	PreviewRenderer preview;
	preview.setOverlays(overlaysOf(overlay), 0);
	SECTION("no width")
	{
		preview.setFrame({40.0f, 60.0f, 0.0f, 180.0f, 8.0f, 2.0f});
	}
	SECTION("no height")
	{
		preview.setFrame({40.0f, 60.0f, 320.0f, 0.0f, 8.0f, 2.0f});
	}
	preview.setEnabled(true);
	REQUIRE(preview.createDisplay(displayOf(window, 400, 300)));
	// The corners of the selection's box, at its place along the side that is left.
	const auto onlyBackground = [&] {
		return near(window.pixel(42, 152), 0x202020) && near(window.pixel(202, 62), 0x202020);
	};
	REQUIRE(waitFor(onlyBackground, 5s));
	const uint32_t frames = obs_get_total_frames();
	REQUIRE(waitFor([&] { return obs_get_total_frames() - frames > 5; }, 5s));
	CHECK(onlyBackground());
}

TEST_CASE_METHOD(ObsFixture, "the overlay preview draws only while it is enabled, at the size of its window",
		 "[obs][preview]")
{
	TestWindow window(200, 150);
	REQUIRE(window.id() != 0);
	const OBSSourceAutoRelease overlay = createTestPattern(160, 90, "Overlay");
	const HoldingScene user{overlay};
	PreviewRenderer preview;
	preview.setOverlays(overlaysOf(overlay), std::nullopt);
	preview.setFrame({0.0f, 0.0f, 160.0f, 90.0f, 8.0f, 1.0f});
	const auto framesPass = [] {
		const uint32_t frames = obs_get_total_frames();
		return waitFor([&] { return obs_get_total_frames() - frames > 5; }, 5s);
	};

	// Made while it is not enabled, as when the dialog opens minimized.
	REQUIRE(preview.createDisplay(displayOf(window, 200, 150)));
	REQUIRE(framesPass());
	CHECK_FALSE(near(window.pixel(20, 20), 0x5A5A5A));
	preview.setEnabled(true);
	REQUIRE(waitFor([&] { return near(window.pixel(20, 20), 0x5A5A5A); }, 5s));
	CHECK(near(window.pixel(180, 120), 0x202020));

	// Where only the larger display reaches.
	window.resize(300, 200);
	preview.resize(300, 200);
	preview.setFrame({140.0f, 110.0f, 160.0f, 90.0f, 8.0f, 1.0f});
	CHECK(waitFor([&] { return near(window.pixel(290, 190), 0x5A5A5A); }, 5s));

	preview.setEnabled(false);
	REQUIRE(framesPass());
	preview.setFrame({0.0f, 0.0f, 160.0f, 90.0f, 8.0f, 1.0f});
	REQUIRE(framesPass());
	CHECK(near(window.pixel(290, 190), 0x5A5A5A));
}

TEST_CASE_METHOD(ObsFixture, "an overlay preview enabled twice shows its overlays until it is disabled once",
		 "[obs][preview]")
{
	TestWindow window(200, 150);
	REQUIRE(window.id() != 0);
	const OBSSourceAutoRelease overlay = createTestPattern(160, 90, "Overlay");
	const HoldingScene user{overlay};
	PreviewRenderer preview;
	preview.setOverlays(overlaysOf(overlay), std::nullopt);
	REQUIRE(preview.createDisplay(displayOf(window, 200, 150)));
	preview.setEnabled(true);
	preview.setEnabled(true);
	CHECK(obs_source_showing(overlay));
	preview.setEnabled(false);
	CHECK_FALSE(obs_source_showing(overlay));
}

TEST_CASE_METHOD(ObsFixture, "an overlay preview has no display when OBS cannot draw into its window", "[obs][preview]")
{
	PreviewRenderer preview;
	gs_init_data info = {};
	{
		const TestWindow gone(200, 150);
		REQUIRE(gone.id() != 0);
		info = displayOf(gone, 200, 150);
	}
	preview.setEnabled(true);
	CHECK_FALSE(preview.createDisplay(info));
	CHECK_FALSE(preview.hasDisplay());
	CHECK_FALSE(preview.showing());
}
