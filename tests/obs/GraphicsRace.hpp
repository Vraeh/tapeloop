// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <obs.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace tapeloop::test {

// A scene of the user's to nest in another, where OBS draws it through a texture of its
// item, as it does an item that is cropped, scaled with a filter or blended. The main
// canvas keeps it until it is removed, which it is when it goes, if the test has not
// removed it before.
class NestedScene {
public:
	explicit NestedScene(obs_source_t *content);
	~NestedScene();

	NestedScene(const NestedScene &) = delete;
	NestedScene &operator=(const NestedScene &) = delete;
	NestedScene(NestedScene &&) = delete;
	NestedScene &operator=(NestedScene &&) = delete;

	obs_source_t *source() const { return obs_scene_get_source(scene_); }

private:
	OBSSceneAutoRelease scene_;
};

// A draw callback, of the main canvas or of a display, that keeps the graphics thread
// inside the graphics context for a few milliseconds of every frame, as a slow source
// does, before anything else of that canvas or display is drawn. What the test thread
// does as one starts meets the graphics thread on its way to the rest of the frame.
class SlowDraw {
public:
	// The signature of both kinds of callback; the parameter is the SlowDraw.
	static void draw(void *param, uint32_t, uint32_t) noexcept;

	// Returns as a draw starts, with at least one whole frame drawn since the call.
	void waitForFrame();

private:
	std::mutex mutex_;
	std::condition_variable started_;
	uint64_t draws_ = 0;
};

// A draw that drops the last reference to a source, for which libobs takes the lock of its
// list of sources, as a source of the user's may do while it draws. Either of its source,
// where a scene that shows it has its own lock too, or a draw callback of the main canvas.
class DroppingDraw {
public:
	// Registers the type of its source, so it must outlive libobs's use of that. One at a
	// time.
	DroppingDraw();
	~DroppingDraw();

	DroppingDraw(const DroppingDraw &) = delete;
	DroppingDraw &operator=(const DroppingDraw &) = delete;
	DroppingDraw(DroppingDraw &&) = delete;
	DroppingDraw &operator=(DroppingDraw &&) = delete;

	OBSSourceAutoRelease createSource();
	// The signature of a draw callback; the parameter is the DroppingDraw.
	static void draw(void *param, uint32_t, uint32_t) noexcept;

	// Holds the graphics thread in the next draw until drop(), and returns once it is there.
	void hold();
	// Lets that draw drop the reference and go on.
	void drop();

private:
	enum class Step { Idle, Asked, Held, Dropping };

	std::mutex mutex_;
	std::condition_variable changed_;
	Step step_ = Step::Idle;
	OBSSourceAutoRelease last_;
};

// Keeps libobs from running what is queued for the thread that destroys sources, from the
// call until it goes.
class HeldDestroyQueue {
public:
	HeldDestroyQueue();
	~HeldDestroyQueue();

	HeldDestroyQueue(const HeldDestroyQueue &) = delete;
	HeldDestroyQueue &operator=(const HeldDestroyQueue &) = delete;
	HeldDestroyQueue(HeldDestroyQueue &&) = delete;
	HeldDestroyQueue &operator=(HeldDestroyQueue &&) = delete;

private:
	static void wait(void *param) noexcept;

	std::mutex mutex_;
	std::condition_variable changed_;
	bool held_ = true;
	bool done_ = false;
};

// Ends the process, as a failure and with a message, when a step takes far longer than it
// can: threads that wait for each other inside libobs cannot be stopped, and neither can
// libobs be shut down around them.
class Watchdog {
public:
	Watchdog();
	~Watchdog();

	Watchdog(const Watchdog &) = delete;
	Watchdog &operator=(const Watchdog &) = delete;
	Watchdog(Watchdog &&) = delete;
	Watchdog &operator=(Watchdog &&) = delete;

	// What the test does from now on, with the whole time limit again.
	void step(const char *name);

private:
	void watch();

	std::mutex mutex_;
	std::condition_variable changed_;
	std::string step_ = "starting";
	std::chrono::steady_clock::time_point deadline_;
	bool done_ = false;
	std::thread thread_;
};

} // namespace tapeloop::test
