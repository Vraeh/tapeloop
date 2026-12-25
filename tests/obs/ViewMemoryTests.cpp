// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "HeldStops.hpp"
#include "LogCounter.hpp"
#include "ObsFixture.hpp"
#include "TestPattern.hpp"
#include "ViewComputer.hpp"

#include "core/ViewMemory.hpp"
#include "obs/CaptureManager.hpp"
#include "obs/RenderAdapter.hpp"
#include "obs/SourceCapture.hpp"
#include "obs/ViewRehearsal.hpp"

#include <catch2/catch_test_macros.hpp>
#include <obs.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

using namespace std::chrono_literals;
using tapeloop::FrameSize;
using tapeloop::viewMemoryCost;
using tapeloop::ViewMemoryGate;
using tapeloop::obs::CaptureManager;
using tapeloop::obs::CaptureState;
using tapeloop::obs::rehearseView;
using tapeloop::obs::SourceCapture;
using tapeloop::obs::videoMemoryRoom;
using tapeloop::obs::ViewTrouble;
using tapeloop::test::capturing;
using tapeloop::test::createTestPattern;
using tapeloop::test::HeldStops;
using tapeloop::test::IdleHost;
using tapeloop::test::LogCounter;
using tapeloop::test::ObsFixture;
using tapeloop::test::ViewComputer;
using tapeloop::test::waitFor;

namespace {

constexpr uint64_t kMiB = uint64_t{1} << 20;
constexpr uint64_t kPlenty = 4096 * kMiB;

// Its view takes more than what is let in however little memory there is.
constexpr FrameSize kLarge{5120, 1440};
// The encoder here is x264, which takes no textures.
constexpr uint64_t kLargeCost = 5120 * 1440 * 17;
static_assert(kLargeCost > ViewMemoryGate::kFloor);
constexpr FrameSize kSmall{640, 360};
// Room for a small view and not for a large one.
constexpr uint64_t kTight = 150 * kMiB;
static_assert(kTight < kLargeCost + ViewMemoryGate::kReserve);

void resize(obs_source_t *source, FrameSize size)
{
	OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_int(settings, "width", size.width);
	obs_data_set_int(settings, "height", size.height);
	obs_source_update(source, settings);
	REQUIRE(waitFor(
		[&] {
			return obs_source_get_width(source) == size.width &&
			       obs_source_get_height(source) == size.height;
		},
		5s));
}

OBSSourceAutoRelease createPattern(FrameSize size, const char *name = "pattern")
{
	return createTestPattern(size.width, size.height, name);
}

bool runs(const CaptureManager &manager, const std::string &uuid)
{
	return manager.status(uuid).stats.state == CaptureState::Running;
}

// Two large captures that stop together can take a busy computer longer than the plugin
// waits, and a view it leaves behind goes on taking its room.
struct PatientStops {
	PatientStops() { SourceCapture::setStopTimeout(60s); }
	~PatientStops() { SourceCapture::setStopTimeout(SourceCapture::kStopTimeout); }

	PatientStops(const PatientStops &) = delete;
	PatientStops &operator=(const PatientStops &) = delete;
};

} // namespace

TEST_CASE_METHOD(ObsFixture, "a source refused for low video memory starts once there is room", "[obs][view-memory]")
{
	CHECK(viewMemoryCost(kLarge, kLarge, false) == kLargeCost);
	OBSSourceAutoRelease pattern = createPattern(kLarge);
	const std::string uuid = obs_source_get_uuid(pattern);
	IdleHost host;
	ViewComputer computer;
	computer.room = kTight;
	CaptureManager manager(host, {}, computer.conditions());
	const LogCounter refused("of free video memory");
	manager.setSettings(capturing({uuid}));
	REQUIRE(manager.manualStart());
	CHECK_FALSE(runs(manager, uuid));
	CHECK(manager.status(uuid).viewTrouble == ViewTrouble::WaitingForMemory);
	// A window or a game keeps its size up to date only while something shows it.
	CHECK(obs_source_showing(pattern));

	computer.room = kPlenty;
	for (int i = 0; i < 5; ++i) {
		computer.now += 1s;
		manager.poll();
	}
	CHECK(computer.looks == 1);
	CHECK_FALSE(runs(manager, uuid));

	computer.room = kTight;
	computer.now += ViewMemoryGate::kRecheck;
	manager.poll();
	CHECK(computer.looks == 2);
	CHECK_FALSE(runs(manager, uuid));

	computer.room = kPlenty;
	computer.now += ViewMemoryGate::kRecheck;
	manager.poll();
	CHECK(runs(manager, uuid));
	CHECK(manager.status(uuid).viewTrouble == ViewTrouble::None);
	CHECK(refused.lines == 1);
}

TEST_CASE_METHOD(ObsFixture, "a refused source is asked for again as soon as its size changes", "[obs][view-memory]")
{
	OBSSourceAutoRelease pattern = createPattern(kLarge);
	const std::string uuid = obs_source_get_uuid(pattern);
	IdleHost host;
	ViewComputer computer;
	computer.room = kTight;
	CaptureManager manager(host, {}, computer.conditions());
	manager.setSettings(capturing({uuid}));
	REQUIRE(manager.manualStart());
	REQUIRE_FALSE(runs(manager, uuid));

	resize(pattern, kSmall);
	manager.poll();
	CHECK(runs(manager, uuid));
	CHECK(manager.status(uuid).viewTrouble == ViewTrouble::None);
}

TEST_CASE_METHOD(ObsFixture, "the sources of one start share the room reported once", "[obs][view-memory]")
{
	OBSSourceAutoRelease first = createPattern(kLarge, "first");
	OBSSourceAutoRelease second = createPattern(kLarge, "second");
	OBSSourceAutoRelease small = createPattern(kSmall, "small");
	const std::string uuids[] = {obs_source_get_uuid(first), obs_source_get_uuid(second),
				     obs_source_get_uuid(small)};
	IdleHost host;
	ViewComputer computer;
	// For either large view, not for both.
	computer.room = kLargeCost + ViewMemoryGate::kReserve + 32 * kMiB;
	CaptureManager manager(host, {}, computer.conditions());
	manager.setSettings(capturing({uuids[0], uuids[1], uuids[2]}));
	REQUIRE(manager.manualStart());
	CHECK(computer.looks == 1);
	CHECK(runs(manager, uuids[0]) != runs(manager, uuids[1]));
	// The one refused does not hold the small one back.
	CHECK(runs(manager, uuids[2]));
}

TEST_CASE_METHOD(ObsFixture, "a running source that grows past the room comes back with its buffer",
		 "[obs][view-memory]")
{
	OBSSourceAutoRelease pattern = createPattern(kSmall);
	const std::string uuid = obs_source_get_uuid(pattern);
	IdleHost host;
	ViewComputer computer;
	computer.room = kPlenty;
	CaptureManager manager(host, {}, computer.conditions());
	manager.setSettings(capturing({uuid}));
	REQUIRE(manager.manualStart());
	const tapeloop::SourceBuffer *buffer = manager.buffer(uuid);
	REQUIRE(buffer);
	REQUIRE(waitFor([&] { return buffer->stats().gopCount >= 1; }, 60s));
	const auto oldest = buffer->stats().oldestTime;

	computer.room = kTight;
	resize(pattern, kLarge);
	manager.poll();
	CHECK_FALSE(runs(manager, uuid));
	CHECK(manager.status(uuid).viewTrouble == ViewTrouble::WaitingForMemory);

	computer.room = kPlenty;
	computer.now += ViewMemoryGate::kRecheck;
	manager.poll();
	CHECK(runs(manager, uuid));
	CHECK(manager.buffer(uuid) == buffer);
	CHECK(buffer->stats().oldestTime == oldest);
}

TEST_CASE_METHOD(ObsFixture, "a running source that shrinks goes on whatever the room", "[obs][view-memory]")
{
	OBSSourceAutoRelease pattern = createPattern(kLarge);
	const std::string uuid = obs_source_get_uuid(pattern);
	IdleHost host;
	ViewComputer computer;
	computer.room = kPlenty;
	CaptureManager manager(host, {}, computer.conditions());
	manager.setSettings(capturing({uuid}));
	REQUIRE(manager.manualStart());
	REQUIRE(runs(manager, uuid));

	// The report may not count yet what the view that just stopped gave back.
	computer.room = 0;
	resize(pattern, {4800, 1440});
	manager.poll();
	CHECK(runs(manager, uuid));
	CHECK(manager.status(uuid).stats.outputSize == FrameSize{4800, 1440});
}

TEST_CASE_METHOD(ObsFixture, "a running source that grows needs room only for what it adds", "[obs][view-memory]")
{
	OBSSourceAutoRelease pattern = createPattern(kLarge);
	const std::string uuid = obs_source_get_uuid(pattern);
	IdleHost host;
	ViewComputer computer;
	computer.room = kPlenty;
	CaptureManager manager(host, {}, computer.conditions());
	manager.setSettings(capturing({uuid}));
	REQUIRE(manager.manualStart());
	REQUIRE(runs(manager, uuid));

	constexpr FrameSize kLarger{5760, 1440};
	computer.room = viewMemoryCost(kLarger, kLarger, false) - kLargeCost + ViewMemoryGate::kReserve;
	resize(pattern, kLarger);
	manager.poll();
	CHECK(runs(manager, uuid));
	CHECK(manager.status(uuid).stats.outputSize == kLarger);
}

TEST_CASE_METHOD(ObsFixture, "a view whose encoder never stopped makes no room for the next", "[obs][view-memory]")
{
	HeldStops stops;
	OBSSourceAutoRelease pattern = createPattern(kLarge);
	const std::string uuid = obs_source_get_uuid(pattern);
	IdleHost host;
	ViewComputer computer;
	computer.room = kPlenty;
	CaptureManager manager(host, {}, computer.conditions());
	manager.setSettings(capturing({uuid}));
	REQUIRE(manager.manualStart());
	REQUIRE(runs(manager, uuid));

	constexpr FrameSize kLarger{5760, 1440};
	computer.room = viewMemoryCost(kLarger, kLarger, false) - kLargeCost + ViewMemoryGate::kReserve;
	resize(pattern, kLarger);
	manager.poll();
	REQUIRE_FALSE(runs(manager, uuid));
	CHECK(manager.status(uuid).viewTrouble == ViewTrouble::WaitingForMemory);
	CHECK(HeldStops::endOutputs() == 1);
}

TEST_CASE_METHOD(ObsFixture, "a source that grew past the room comes back at its old size", "[obs][view-memory]")
{
	OBSSourceAutoRelease pattern = createPattern(kLarge);
	const std::string uuid = obs_source_get_uuid(pattern);
	IdleHost host;
	ViewComputer computer;
	computer.room = kPlenty;
	CaptureManager manager(host, {}, computer.conditions());
	manager.setSettings(capturing({uuid}));
	REQUIRE(manager.manualStart());
	REQUIRE(runs(manager, uuid));

	computer.room = kTight;
	resize(pattern, {7680, 2160});
	manager.poll();
	REQUIRE_FALSE(runs(manager, uuid));

	resize(pattern, kLarge);
	manager.poll();
	CHECK(runs(manager, uuid));
	CHECK(manager.status(uuid).viewTrouble == ViewTrouble::LowMemory);

	// Its place does not outlive the buffers.
	REQUIRE(manager.manualStop());
	REQUIRE(manager.manualStart());
	CHECK_FALSE(runs(manager, uuid));
}

TEST_CASE_METHOD(ObsFixture, "an edit while a restart waits for room keeps its buffer", "[obs][view-memory]")
{
	OBSSourceAutoRelease pattern = createPattern(kSmall);
	const std::string uuid = obs_source_get_uuid(pattern);
	IdleHost host;
	ViewComputer computer;
	computer.room = kPlenty;
	CaptureManager manager(host, {}, computer.conditions());
	tapeloop::BufferSettings settings = capturing({uuid});
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	const tapeloop::SourceBuffer *buffer = manager.buffer(uuid);
	REQUIRE(buffer);
	REQUIRE(waitFor([&] { return buffer->stats().gopCount >= 1; }, 60s));
	const auto oldest = buffer->stats().oldestTime;

	computer.room = kTight;
	resize(pattern, kLarge);
	manager.poll();
	REQUIRE_FALSE(runs(manager, uuid));

	SECTION("through the restart")
	{
		settings.activateOffAir = !settings.activateOffAir;
		manager.setSettings(settings);
		CHECK_FALSE(runs(manager, uuid));
		computer.room = kPlenty;
		computer.now += ViewMemoryGate::kRecheck;
		manager.poll();
		CHECK(runs(manager, uuid));
		CHECK(manager.buffer(uuid) == buffer);
		CHECK(buffer->stats().oldestTime == oldest);
	}
	SECTION("and starts it by itself when there is room")
	{
		computer.room = kPlenty;
		settings.activateOffAir = !settings.activateOffAir;
		manager.setSettings(settings);
		CHECK(runs(manager, uuid));
		CHECK(buffer->stats().oldestTime == oldest);
	}
	SECTION("but not past a stop of the buffers")
	{
		REQUIRE(manager.manualStop());
		computer.room = kPlenty;
		REQUIRE(manager.manualStart());
		CHECK(runs(manager, uuid));
		CHECK(buffer->stats().oldestTime != oldest);
	}
}

TEST_CASE_METHOD(ObsFixture, "a restart does not lend a later one the room of its old view", "[obs][view-memory]")
{
	const PatientStops stops;
	OBSSourceAutoRelease patterns[] = {createPattern(kSmall, "one"), createPattern(kSmall, "other")};
	const std::string uuids[] = {obs_source_get_uuid(patterns[0]), obs_source_get_uuid(patterns[1])};
	const tapeloop::BufferSettings settings = capturing({uuids[0], uuids[1]});
	// The order the manager goes through them.
	const size_t first = settings.selectedSources().front() == uuids[0] ? 0 : 1;
	const size_t second = 1 - first;
	resize(patterns[first], kLarge);
	IdleHost host;
	ViewComputer computer;
	computer.room = kPlenty;
	tapeloop::obs::ViewConditions conditions = computer.conditions();
	const CaptureManager *watched = nullptr;
	// What the first one gives back shows as soon as it stops.
	conditions.room = [&]() -> std::optional<uint64_t> {
		return *computer.room + (watched && !runs(*watched, uuids[first]) ? kLargeCost : 0);
	};
	CaptureManager manager(host, {}, conditions);
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(runs(manager, uuids[0]));
	REQUIRE(runs(manager, uuids[1]));

	watched = &manager;
	computer.room = 240 * kMiB;
	resize(patterns[first], {4800, 1440});
	resize(patterns[second], kLarge);
	manager.poll();
	CHECK(runs(manager, uuids[first]));
	CHECK_FALSE(runs(manager, uuids[second]));
	CHECK(manager.status(uuids[second]).viewTrouble == ViewTrouble::WaitingForMemory);
}

TEST_CASE_METHOD(ObsFixture, "a restart takes from the room only what it adds", "[obs][view-memory]")
{
	const PatientStops stops;
	OBSSourceAutoRelease patterns[] = {createPattern(kLarge, "one"), createPattern(kLarge, "other")};
	const std::string uuids[] = {obs_source_get_uuid(patterns[0]), obs_source_get_uuid(patterns[1])};
	const tapeloop::BufferSettings settings = capturing({uuids[0], uuids[1]});
	const size_t first = settings.selectedSources().front() == uuids[0] ? 0 : 1;
	const size_t second = 1 - first;
	IdleHost host;
	ViewComputer computer;
	computer.room = kPlenty;
	CaptureManager manager(host, {}, computer.conditions());
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(runs(manager, uuids[0]));
	REQUIRE(runs(manager, uuids[1]));

	constexpr FrameSize kLarger{5760, 1440};
	constexpr FrameSize kLargest{6400, 1440};
	const uint64_t largerCost = viewMemoryCost(kLarger, kLarger, false);
	const uint64_t largestCost = viewMemoryCost(kLargest, kLargest, false);
	computer.room = (largerCost - kLargeCost) + (largestCost - kLargeCost) + ViewMemoryGate::kReserve;
	resize(patterns[first], kLarger);
	resize(patterns[second], kLargest);
	SECTION("which is enough for both")
	{
		manager.poll();
		CHECK(runs(manager, uuids[first]));
		CHECK(runs(manager, uuids[second]));
	}
	SECTION("which is not enough for the later one")
	{
		--*computer.room;
		manager.poll();
		CHECK(runs(manager, uuids[first]));
		CHECK_FALSE(runs(manager, uuids[second]));
		CHECK(manager.status(uuids[second]).viewTrouble == ViewTrouble::WaitingForMemory);
	}
}

TEST_CASE_METHOD(ObsFixture, "an encoder that takes no textures is not counted a queue of them", "[obs][view-memory]")
{
	constexpr FrameSize kQuadHd{2560, 1440};
	REQUIRE(viewMemoryCost(kQuadHd, kQuadHd) > ViewMemoryGate::kFloor);
	OBSSourceAutoRelease pattern = createPattern(kQuadHd);
	const std::string uuid = obs_source_get_uuid(pattern);
	IdleHost host;
	ViewComputer computer;
	computer.room = 100 * kMiB;
	CaptureManager manager(host, {}, computer.conditions());
	manager.setSettings(capturing({uuid}));
	REQUIRE(manager.manualStart());
	CHECK(runs(manager, uuid));
}

TEST_CASE_METHOD(ObsFixture, "a refused source that loses its size now and then is logged once", "[obs][view-memory]")
{
	OBSSourceAutoRelease pattern = createPattern(kLarge);
	const std::string uuid = obs_source_get_uuid(pattern);
	IdleHost host;
	ViewComputer computer;
	computer.room = kTight;
	CaptureManager manager(host, {}, computer.conditions());
	const LogCounter refused("of free video memory");
	manager.setSettings(capturing({uuid}));
	REQUIRE(manager.manualStart());
	for (int i = 0; i < 3; ++i) {
		resize(pattern, {0, kLarge.height});
		manager.poll();
		CHECK(manager.status(uuid).viewTrouble == ViewTrouble::None);
		resize(pattern, kLarge);
		manager.poll();
		CHECK(manager.status(uuid).viewTrouble == ViewTrouble::WaitingForMemory);
	}
	CHECK(refused.lines == 1);

	// Once it has run, a refusal is news.
	computer.room = kPlenty;
	computer.now += ViewMemoryGate::kRecheck;
	manager.poll();
	REQUIRE(runs(manager, uuid));
	computer.room = kTight;
	resize(pattern, {7680, 2160});
	manager.poll();
	CHECK(refused.lines == 2);
}

TEST_CASE_METHOD(ObsFixture, "a small source runs on low video memory and says so while it lasts", "[obs][view-memory]")
{
	OBSSourceAutoRelease pattern = createPattern(kSmall);
	const std::string uuid = obs_source_get_uuid(pattern);
	IdleHost host;
	ViewComputer computer;
	computer.room = 64 * kMiB;
	CaptureManager manager(host, {}, computer.conditions());
	const LogCounter low("Video memory is short");
	manager.setSettings(capturing({uuid}));
	REQUIRE(manager.manualStart());
	CHECK(runs(manager, uuid));
	CHECK(manager.status(uuid).viewTrouble == ViewTrouble::LowMemory);

	// Through a restart on a size that takes no more.
	resize(pattern, {640, 352});
	manager.poll();
	CHECK(runs(manager, uuid));
	CHECK(manager.status(uuid).viewTrouble == ViewTrouble::LowMemory);

	const int looks = computer.looks;
	for (int i = 0; i < 5; ++i) {
		computer.now += 1s;
		manager.poll();
	}
	CHECK(computer.looks == looks);
	computer.now += ViewMemoryGate::kRecheck;
	manager.poll();
	CHECK(computer.looks == looks + 1);
	CHECK(manager.status(uuid).viewTrouble == ViewTrouble::LowMemory);

	// A report that fails once does not say that the memory is back.
	computer.room.reset();
	computer.now += ViewMemoryGate::kRecheck;
	manager.poll();
	CHECK(manager.status(uuid).viewTrouble == ViewTrouble::LowMemory);

	computer.room = kPlenty;
	computer.now += ViewMemoryGate::kRecheck;
	manager.poll();
	CHECK(manager.status(uuid).viewTrouble == ViewTrouble::None);
	computer.now += ViewMemoryGate::kRecheck;
	manager.poll();
	CHECK(computer.looks == looks + 3);
	CHECK(low.lines == 1);
}

TEST_CASE_METHOD(ObsFixture, "a source too large for a view is captured once it is not", "[obs][view-memory]")
{
	OBSSourceAutoRelease pattern = createPattern({8193, 360});
	const std::string uuid = obs_source_get_uuid(pattern);
	IdleHost host;
	ViewComputer computer;
	CaptureManager manager(host, {}, computer.conditions());
	const LogCounter tooLarge("larger than the");
	tapeloop::BufferSettings settings = capturing({uuid});
	settings.activateOffAir = true;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	CHECK(manager.status(uuid).viewTrouble == ViewTrouble::TooLarge);

	// No width is what a window reports once nothing shows it.
	for (const uint32_t width : {8194u, 0u}) {
		resize(pattern, {width, 360});
		manager.poll();
		manager.poll();
		CHECK(manager.status(uuid).viewTrouble == ViewTrouble::TooLarge);
		CHECK_FALSE(obs_source_showing(pattern));
		CHECK_FALSE(obs_source_active(pattern));
	}
	CHECK(tooLarge.lines == 1);

	resize(pattern, kSmall);
	manager.poll();
	CHECK(runs(manager, uuid));
	CHECK(manager.status(uuid).viewTrouble == ViewTrouble::None);
}

TEST_CASE_METHOD(ObsFixture, "stopped buffers say nothing of the video memory", "[obs][view-memory]")
{
	OBSSourceAutoRelease pattern = createPattern(kLarge);
	const std::string uuid = obs_source_get_uuid(pattern);
	IdleHost host;
	ViewComputer computer;
	computer.room = kTight;
	CaptureManager manager(host, {}, computer.conditions());
	manager.setSettings(capturing({uuid}));
	REQUIRE(manager.manualStart());
	REQUIRE(manager.status(uuid).viewTrouble == ViewTrouble::WaitingForMemory);

	REQUIRE(manager.manualStop());
	CHECK(manager.status(uuid).viewTrouble == ViewTrouble::None);
	CHECK_FALSE(obs_source_showing(pattern));
	computer.now += ViewMemoryGate::kRecheck;
	manager.poll();
	CHECK(computer.looks == 1);
}

// The fixture counts what libobs allocates, which has the textures of OpenGL but not those of
// Direct3D 11.
TEST_CASE_METHOD(ObsFixture, "a rehearsal leaves nothing behind", "[obs][view-memory]")
{
	CHECK(rehearseView({kSmall, kSmall, true}));
	CHECK(gs_get_context() == nullptr);
	CHECK(rehearseView({{641, 361}, kSmall, false}));
	CHECK(gs_get_context() == nullptr);
}

TEST_CASE_METHOD(ObsFixture, "asking for the room leaves the graphics context", "[obs][view-memory]")
{
#ifdef _WIN32
	// How much depends on the computer, and one without a graphics card may report none.
	videoMemoryRoom();
#else
	CHECK_FALSE(videoMemoryRoom());
#endif
	CHECK(gs_get_context() == nullptr);
}
