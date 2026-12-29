// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "HeldStops.hpp"
#include "LogCounter.hpp"
#include "NoNewThreads.hpp"
#include "ObsFixture.hpp"
#include "TestEncoders.hpp"
#include "TestPattern.hpp"
#include "ViewComputer.hpp"

#include "obs/CaptureManager.hpp"
#include "obs/ManagerDockBackend.hpp"
#include "obs/SourceCapture.hpp"

#include <catch2/catch_test_macros.hpp>
#include <obs.hpp>

#include <sys/resource.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

using namespace std::chrono_literals;
using tapeloop::ViewMemoryGate;
using tapeloop::obs::CaptureManager;
using tapeloop::obs::CaptureState;
using tapeloop::obs::ManagerDockBackend;
using tapeloop::obs::SourceCapture;
using tapeloop::obs::StartResult;
using tapeloop::obs::ViewTrouble;
using tapeloop::test::capturing;
using tapeloop::test::createTestPattern;
using tapeloop::test::IdleHost;
using tapeloop::test::LogCounter;
using tapeloop::test::NoNewThreads;
using tapeloop::test::ObsFixture;
using tapeloop::test::ViewComputer;
using tapeloop::test::waitFor;
using tapeloop::ui::SourceState;

namespace {

// The sanitizers reserve terabytes of address space, which no cap of it can allow for.
// Their allocator refuses large blocks instead, with the options CMakeLists.txt gives the
// test that needs it.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kCanCapAddressSpace = false;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
constexpr bool kCanCapAddressSpace = false;
#else
constexpr bool kCanCapAddressSpace = true;
#endif
#else
constexpr bool kCanCapAddressSpace = true;
#endif

// The largest side a capture allows: the render texture of its view takes 256 MiB.
constexpr uint32_t kLargestSide = 8192;
constexpr rlim_t kRoomLeft = rlim_t{128} * 1024 * 1024;

// While alive, the process can map no more than room bytes above what it has mapped.
class AddressSpaceCap {
public:
	explicit AddressSpaceCap(rlim_t room)
	{
		rlim_t pages = 0;
		if (!(std::ifstream("/proc/self/statm") >> pages) || ::getrlimit(RLIMIT_AS, &before_) != 0) {
			throw std::runtime_error("cannot read the address space in use");
		}
		rlimit capped = before_;
		capped.rlim_cur = pages * static_cast<rlim_t>(::sysconf(_SC_PAGESIZE)) + room;
		if (::setrlimit(RLIMIT_AS, &capped) != 0) {
			throw std::system_error(errno, std::generic_category(), "cannot cap the address space");
		}
	}
	~AddressSpaceCap() { ::setrlimit(RLIMIT_AS, &before_); }

	AddressSpaceCap(const AddressSpaceCap &) = delete;
	AddressSpaceCap &operator=(const AddressSpaceCap &) = delete;

private:
	rlimit before_{};
};

// Ends the process, with a line that says why, if it is still alive after half a
// minute: a deadlock inside libobs cannot be undone from outside.
class DeadlockWatchdog {
public:
	DeadlockWatchdog() : thread_([this] { watch(); }) {}
	~DeadlockWatchdog()
	{
		{
			const std::lock_guard lock(mutex_);
			done_ = true;
		}
		changed_.notify_one();
		thread_.join();
	}

	DeadlockWatchdog(const DeadlockWatchdog &) = delete;
	DeadlockWatchdog &operator=(const DeadlockWatchdog &) = delete;

private:
	void watch()
	{
		std::unique_lock lock(mutex_);
		if (!changed_.wait_for(lock, 30s, [this] { return done_; })) {
			std::fputs("The start of the capture deadlocked with the graphics thread\n", stderr);
			std::_Exit(EXIT_FAILURE);
		}
	}

	std::mutex mutex_;
	std::condition_variable changed_;
	bool done_ = false;
	std::thread thread_;
};

// While alive, a capture whose encoder failed is restarted by the next poll.
class NoRestartWait {
public:
	NoRestartWait() { CaptureManager::setRestartWait(0ms); }
	~NoRestartWait() { CaptureManager::setRestartWait(CaptureManager::kRestartWait); }

	NoRestartWait(const NoRestartWait &) = delete;
	NoRestartWait &operator=(const NoRestartWait &) = delete;
};

// Counts the frames of the graphics thread.
class Ticks {
public:
	Ticks() { obs_add_tick_callback(count, this); }
	~Ticks() { obs_remove_tick_callback(count, this); }

	Ticks(const Ticks &) = delete;
	Ticks &operator=(const Ticks &) = delete;

	bool advance()
	{
		const uint64_t from = ticks_;
		return waitFor([&] { return ticks_ > from + 5; }, 10s);
	}

private:
	static void count(void *param, float) noexcept { ++static_cast<Ticks *>(param)->ticks_; }

	std::atomic<uint64_t> ticks_{0};
};

// Gives back whatever this thread holds of the context, and tells how many times it was
// entered.
int releaseContext()
{
	int entered = 0;
	for (; gs_get_context(); ++entered) {
		gs_leave_context();
	}
	return entered;
}

// Has the graphics thread hold the context all the time but for a gap in the middle of its
// views, with its lock on them held. libobs gives the context up between any two views, for
// microseconds; this way a thread that wants the context always gets it there.
class ContextGap {
public:
	ContextGap()
	{
		obs_add_tick_callback(freeViews, nullptr);
		obs_add_main_rendered_callback(freeContext, this);
		waitForGap();
	}
	~ContextGap()
	{
		closing_ = true;
		waitForGap();
		obs_remove_main_rendered_callback(freeContext, this);
		obs_remove_tick_callback(freeViews, nullptr);
	}

	ContextGap(const ContextGap &) = delete;
	ContextGap &operator=(const ContextGap &) = delete;

private:
	// Without the gap a start tells nothing of the lock.
	void waitForGap()
	{
		const int from = gaps_;
		CHECK(waitFor([&] { return gaps_ >= from + 2; }, 10s));
	}

	// A start takes the lock on the views before the context, and between two frames it is
	// free for so little that a start can wait seconds for it.
	static void freeViews(void *, float) noexcept { std::this_thread::sleep_for(5ms); }

	static void freeContext(void *param) noexcept
	{
		auto *gap = static_cast<ContextGap *>(param);
		releaseContext();
		std::this_thread::sleep_for(20ms);
		// Once for the caller, which leaves it, and once more to hold it until the next
		// gap.
		obs_enter_graphics();
		if (!gap->closing_) {
			obs_enter_graphics();
		}
		++gap->gaps_;
	}

	std::atomic<bool> closing_{false};
	std::atomic<int> gaps_{0};
};

// Set on a thread, makes the source below enter the graphics there, once, and stay in
// them.
thread_local bool entersGraphics = false;

OBSSourceAutoRelease createEnteringSource()
{
	obs_source_info info = {};
	info.id = "tapeloop_test_entering";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW;
	info.get_name = [](void *) noexcept {
		return "Tapeloop test entering source";
	};
	info.create = [](obs_data_t *, obs_source_t *source) noexcept -> void * {
		return source;
	};
	info.destroy = [](void *) noexcept {
	};
	info.get_width = [](void *) noexcept -> uint32_t {
		if (std::exchange(entersGraphics, false)) {
			obs_enter_graphics();
		}
		return 640;
	};
	info.get_height = [](void *) noexcept -> uint32_t {
		return 360;
	};
	info.video_render = [](void *, gs_effect_t *) noexcept {
	};
	obs_register_source(&info);
	return obs_source_create(info.id, "entering", nullptr, nullptr);
}

bool capturesAgain(SourceCapture &capture, obs_source_t *source)
{
	return capture.start(source, {}) == StartResult::Started &&
	       waitFor([&] { return capture.buffer()->stats().gopCount >= 1; }, 60s);
}

bool runs(const CaptureManager &manager, const std::string &uuid)
{
	return manager.status(uuid).stats.state == CaptureState::Running;
}

int threadCount()
{
	std::ifstream status("/proc/self/status");
	for (std::string word; status >> word;) {
		int count = 0;
		if (word == "Threads:" && status >> count) {
			return count;
		}
	}
	throw std::runtime_error("cannot count the threads");
}

} // namespace

TEST_CASE_METHOD(ObsFixture, "a view without memory for its textures leaves the graphics running",
		 "[obs][capture][texture-memory]")
{
	// libobs loses the video output of the view, which is its own allocation, one for its
	// semaphore and six for its frames, and the four textures already made to convert it.
	allowLostAllocations(1 + 1 + 6 + 4);
	OBSSourceAutoRelease pattern = createTestPattern(kLargestSide, kLargestSide);
	Ticks ticks;
	REQUIRE(ticks.advance());

	SourceCapture capture;
	const LogCounter failedTextures("device_texture_create (GL) failed");
	StartResult result = StartResult::Started;
	int entered = 0;
	{
		const DeadlockWatchdog watchdog;
		const ContextGap gap;
		std::optional<AddressSpaceCap> cap;
		if (kCanCapAddressSpace) {
			cap.emplace(kRoomLeft);
		}
		result = capture.start(pattern, {});
		// Before the gap closes, which waits for the graphics thread.
		entered = releaseContext();
	}
	CHECK(entered == 0);
	CHECK(result == StartResult::ViewFailed);
	// A view can fail before its textures, which locks nothing.
	CHECK(failedTextures.lines > 0);
	CHECK(ticks.advance());

	// The limit of a sanitizer stays until the process ends.
	OBSDataAutoRelease smaller = obs_data_create();
	obs_data_set_int(smaller, "width", 640);
	obs_data_set_int(smaller, "height", 360);
	obs_source_update(pattern, smaller);
	REQUIRE(waitFor([&] { return obs_source_get_width(pattern) == 640; }, 5s));
	CHECK(capturesAgain(capture, pattern));
}

TEST_CASE_METHOD(ObsFixture, "a view that fails outside the graphics is not said to have locked them", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	SourceCapture capture;
	const LogCounter failedOutputs("Could not open video output");
	const LogCounter unlocked("Tapeloop unlocked them");
	StartResult result = StartResult::Started;
	{
		const NoNewThreads none;
		result = capture.start(pattern, {});
	}
	CHECK(releaseContext() == 0);
	CHECK(result == StartResult::ViewFailed);
	CHECK(failedOutputs.lines == 1);
	CHECK(unlocked.lines == 0);
	CHECK(capturesAgain(capture, pattern));
}

TEST_CASE_METHOD(ObsFixture, "a capture does not start with the graphics context entered", "[obs][capture]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	Ticks ticks;
	SourceCapture capture;
	StartResult result = StartResult::Started;
	{
		const DeadlockWatchdog watchdog;
		obs_enter_graphics();
		result = capture.start(pattern, {});
	}
	CHECK(releaseContext() == 1);
	CHECK(result == StartResult::InsideGraphics);
	CHECK(ticks.advance());
	CHECK(capturesAgain(capture, pattern));
}

TEST_CASE_METHOD(ObsFixture, "a start from inside the graphics does not let go of the source", "[obs][capture]")
{
	OBSSourceAutoRelease tooLarge = createTestPattern(kLargestSide + 1, 360);
	SourceCapture capture;
	capture.hold(tooLarge);
	StartResult result = StartResult::Started;
	{
		const DeadlockWatchdog watchdog;
		obs_enter_graphics();
		result = capture.start(tooLarge, {});
	}
	CHECK(releaseContext() == 1);
	CHECK(result == StartResult::InsideGraphics);
	CHECK(obs_source_showing(tooLarge));

	CHECK(capture.start(tooLarge, {}) == StartResult::SourceTooLarge);
	CHECK_FALSE(obs_source_showing(tooLarge));
}

TEST_CASE_METHOD(ObsFixture, "a source that enters the graphics while its capture starts does not start",
		 "[obs][capture]")
{
	OBSSourceAutoRelease source = createEnteringSource();
	Ticks ticks;
	SourceCapture capture;
	StartResult result = StartResult::Started;
	{
		const DeadlockWatchdog watchdog;
		entersGraphics = true;
		result = capture.start(source, {});
	}
	CHECK(releaseContext() == 1);
	CHECK(result == StartResult::InsideGraphics);
	CHECK(ticks.advance());
	CHECK(capturesAgain(capture, source));
}

TEST_CASE_METHOD(ObsFixture, "a source whose view fails does not hold back another", "[obs][capture][view-memory]")
{
	OBSSourceAutoRelease failing = createTestPattern(640, 360, "failing");
	OBSSourceAutoRelease other = createTestPattern(640, 360, "other");
	const std::string uuid = obs_source_get_uuid(failing);
	const std::string otherUuid = obs_source_get_uuid(other);
	IdleHost host;
	ViewComputer computer;
	CaptureManager manager(host, {}, computer.conditions());
	manager.setSettings(capturing({uuid}));
	{
		const NoNewThreads none;
		REQUIRE(manager.manualStart());
	}
	REQUIRE(releaseContext() == 0);
	CHECK(manager.status(uuid).viewTrouble == ViewTrouble::WaitingForMemory);
	CHECK(obs_source_showing(failing));

	manager.setSettings(capturing({uuid, otherUuid}));
	CHECK(runs(manager, otherUuid));
	CHECK_FALSE(runs(manager, uuid));

	computer.now += ViewMemoryGate::kFirstRetry;
	manager.poll();
	CHECK(runs(manager, uuid));
	CHECK(manager.status(uuid).viewTrouble == ViewTrouble::None);
}

TEST_CASE_METHOD(ObsFixture, "a view that keeps failing waits for the user", "[obs][capture][view-memory]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	const std::string uuid = obs_source_get_uuid(pattern);
	IdleHost host;
	ViewComputer computer;
	CaptureManager manager(host, {}, computer.conditions());
	manager.setSettings(capturing({uuid}));
	const LogCounter failedViews("Could not open video output");
	const LogCounter waiting("trying again on its own");
	const LogCounter givenUp("untick it in the dock and tick it again");
	{
		const NoNewThreads none;
		REQUIRE(manager.manualStart());
		// Every try after the first is rehearsed, and the rehearsals pass.
		for (int failures = 1; failures <= ViewMemoryGate::kRehearsedViews; ++failures) {
			CHECK(failedViews.lines == failures);
			CHECK(manager.status(uuid).viewTrouble == ViewTrouble::WaitingForMemory);
			computer.now += ViewMemoryGate::kLongestRetry;
			manager.poll();
		}
		CHECK(manager.status(uuid).viewTrouble == ViewTrouble::WaitingForUser);
		CHECK_FALSE(obs_source_showing(pattern));

		const int looks = computer.looks;
		computer.now += 1h;
		manager.poll();
		manager.setSettings(manager.settings());
		CHECK(computer.looks == looks);
		CHECK(failedViews.lines == 1 + ViewMemoryGate::kRehearsedViews);
	}
	CHECK(releaseContext() == 0);
	manager.poll();
	CHECK_FALSE(runs(manager, uuid));
	CHECK(waiting.lines == 1);
	CHECK(givenUp.lines == 1);

	SECTION("who starts the buffers again")
	{
		REQUIRE(manager.manualStop());
		REQUIRE(manager.manualStart());
	}
	SECTION("who selects the source again")
	{
		manager.setSettings(capturing({}));
		manager.setSettings(capturing({uuid}));
	}
	CHECK(runs(manager, uuid));
	CHECK(manager.status(uuid).viewTrouble == ViewTrouble::None);
}

TEST_CASE_METHOD(ObsFixture, "a source left to the user is not restarted for its encoder",
		 "[obs][capture][view-memory]")
{
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	const std::string uuid = obs_source_get_uuid(pattern);
	IdleHost host;
	ViewComputer computer;
	const NoRestartWait noWait;
	CaptureManager manager(host, {}, computer.conditions());
	tapeloop::test::enableTestNvenc();
	tapeloop::BufferSettings settings = capturing({uuid});
	settings.replayEncoder = tapeloop::test::kNvencH264Id;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(runs(manager, uuid));
	tapeloop::test::failTestNvenc(true);
	CHECK(waitFor([&] { return manager.status(uuid).stats.state == CaptureState::Failed; }, 60s));
	tapeloop::test::failTestNvenc(false);

	const LogCounter restarts("restarting its capture (try");
	const LogCounter gaveUp("is not restarted again after its encoder failed");
	{
		const NoNewThreads none;
		// The first try is not rehearsed.
		for (int failures = 0; failures <= ViewMemoryGate::kRehearsedViews; ++failures) {
			manager.poll();
			computer.now += ViewMemoryGate::kLongestRetry;
		}
	}
	REQUIRE(releaseContext() == 0);
	for (int poll = 0; poll < 5; ++poll) {
		manager.poll();
		CHECK(manager.status(uuid).viewTrouble == ViewTrouble::WaitingForUser);
		CHECK(manager.status(uuid).stats.state == CaptureState::Stopped);
	}
	CHECK(restarts.lines == 1);
	CHECK(gaveUp.lines == 0);
}

TEST_CASE_METHOD(ObsFixture, "a source left to the user beside an encoder left asks for a restart of OBS",
		 "[obs][capture][view-memory][texture-failure]")
{
	using tapeloop::test::HeldStops;
	if (!tapeloop::test::kDisconnectsSeen) {
		SKIP("a texture encoder that failed can only be let go on Linux");
	}
	allowLostAllocations(tapeloop::test::kLostByTextureFailure);
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	const std::string uuid = obs_source_get_uuid(pattern);
	IdleHost host;
	ViewComputer computer;
	const NoRestartWait noWait;
	HeldStops stops;
	HeldStops::letGo();
	CaptureManager manager(host, {}, computer.conditions());
	tapeloop::test::registerTestTextureNvenc();
	tapeloop::test::enableTestNvenc();
	tapeloop::BufferSettings settings = capturing({uuid});
	settings.replayEncoder = tapeloop::test::kNvencTextureId;
	manager.setSettings(settings);
	REQUIRE(manager.manualStart());
	REQUIRE(runs(manager, uuid));
	const LogCounter left("never stopped and was left as it is");
	HeldStops::holdFailures();
	tapeloop::test::failTestNvenc(true);
	CHECK(waitFor([&] { return manager.status(uuid).stats.state == CaptureState::Failed; }, 60s));
	tapeloop::test::failTestNvenc(false);

	{
		const NoNewThreads none;
		for (int failures = 0; failures <= ViewMemoryGate::kRehearsedViews; ++failures) {
			CHECK_FALSE(manager.status(uuid).encoderLeft);
			manager.poll();
			computer.now += ViewMemoryGate::kLongestRetry;
		}
	}
	REQUIRE(releaseContext() == 0);
	for (int poll = 0; poll < 5; ++poll) {
		computer.now += 1h;
		manager.poll();
		CHECK(manager.status(uuid).viewTrouble == ViewTrouble::WaitingForUser);
		CHECK(manager.status(uuid).stats.state == CaptureState::Failed);
		CHECK(manager.status(uuid).encoderLeft);
	}
	CHECK(left.lines == 1);
	REQUIRE(manager.manualStop());
	HeldStops::letGo();
	CHECK(HeldStops::endOutputs() == 1);
}

TEST_CASE_METHOD(ObsFixture, "a source left to the user is tried again when it is ticked again",
		 "[obs][capture][dock][view-memory]")
{
	struct RecordingHost : IdleHost {
		bool recording = false;
		bool recordingActive() const override { return recording; }
	};
	OBSSourceAutoRelease pattern = createTestPattern(640, 360);
	const auto ticked = capturing({obs_source_get_uuid(pattern)});
	RecordingHost host;
	ViewComputer computer;
	CaptureManager manager(host, {}, computer.conditions());
	ManagerDockBackend backend(manager);
	const auto state = [&] {
		return backend.sources().front().state;
	};
	backend.setSettings(ticked);
	host.recording = true;
	{
		const NoNewThreads none;
		manager.poll();
		CHECK(state() == SourceState::WaitingForVideoMemory);
		for (int i = 0; i < ViewMemoryGate::kRehearsedViews; ++i) {
			computer.now += ViewMemoryGate::kLongestRetry;
			manager.poll();
		}
		CHECK(state() == SourceState::NoVideoMemory);
	}
	REQUIRE(releaseContext() == 0);

	// The buffers follow the recording, so nothing else starts them again meanwhile.
	CHECK_FALSE(backend.manualControlEnabled());
	CHECK_FALSE(backend.toggleRunning());
	backend.setSettings(capturing({}));
	CHECK(state() == SourceState::Stopped);
	backend.setSettings(ticked);
	CHECK(state() == SourceState::Running);
}

TEST_CASE_METHOD(ObsFixture, "a failed rehearsal creates no view and leaves the graphics running",
		 "[obs][capture][view-memory][texture-memory]")
{
	OBSSourceAutoRelease failing = createTestPattern(640, 360, "failing");
	OBSSourceAutoRelease large = createTestPattern(kLargestSide, kLargestSide, "large");
	const std::string uuid = obs_source_get_uuid(failing);
	const std::string largeUuid = obs_source_get_uuid(large);
	IdleHost host;
	ViewComputer computer;
	CaptureManager manager(host, {}, computer.conditions());
	manager.setSettings(capturing({uuid}));
	{
		// Any failure has every source rehearsed for a while.
		const NoNewThreads none;
		REQUIRE(manager.manualStart());
	}
	REQUIRE(releaseContext() == 0);
	Ticks ticks;
	REQUIRE(ticks.advance());

	const LogCounter failedTextures("device_texture_create (GL) failed");
	const LogCounter failedViews("Could not create a view");
	const int threads = threadCount();
	int entered = 0;
	{
		const DeadlockWatchdog watchdog;
		const ContextGap gap;
		std::optional<AddressSpaceCap> cap;
		if (kCanCapAddressSpace) {
			cap.emplace(kRoomLeft);
		}
		manager.setSettings(capturing({largeUuid}));
		entered = releaseContext();
	}
	CHECK(entered == 0);
	CHECK(failedTextures.lines > 0);
	CHECK(failedViews.lines == 0);
	// The kernel may count the watchdog for a moment after it was joined.
	CHECK(waitFor([&] { return threadCount() == threads; }, 5s));
	CHECK(manager.status(largeUuid).viewTrouble == ViewTrouble::WaitingForMemory);
	CHECK(ticks.advance());

	OBSDataAutoRelease smaller = obs_data_create();
	obs_data_set_int(smaller, "width", 640);
	obs_data_set_int(smaller, "height", 360);
	obs_source_update(large, smaller);
	REQUIRE(waitFor([&] { return obs_source_get_width(large) == 640; }, 5s));
	computer.now += ViewMemoryGate::kFirstRetry;
	manager.poll();
	CHECK(runs(manager, largeUuid));
}
