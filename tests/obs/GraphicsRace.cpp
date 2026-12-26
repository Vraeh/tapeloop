// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "GraphicsRace.hpp"

#include "TestPattern.hpp"

#include <cstdio>
#include <cstdlib>
#include <utility>

using namespace std::chrono_literals;

namespace tapeloop::test {
namespace {

// Long enough for the test thread to wake up and get to work on a busy machine.
constexpr auto kDrawTime = 5ms;
// Many times what a step takes, sanitizers and a busy machine included.
constexpr auto kStepLimit = 30s;
constexpr const char *kDroppingDrawId = "tapeloop_test_dropping_draw";
constexpr uint32_t kDroppingDrawSize = 16;

const char *droppingDrawName(void *) noexcept
{
	return "Dropping draw";
}

void *createDroppingDraw(obs_data_t *, obs_source_t *source) noexcept
{
	return obs_source_get_type_data(source);
}

void destroyDroppingDraw(void *) noexcept {}

uint32_t droppingDrawSize(void *) noexcept
{
	return kDroppingDrawSize;
}

void renderDroppingDraw(void *data, gs_effect_t *) noexcept
{
	DroppingDraw::draw(data, kDroppingDrawSize, kDroppingDrawSize);
}

} // namespace

NestedScene::NestedScene(obs_source_t *content) : scene_(obs_scene_create("Nested scene"))
{
	obs_scene_add(scene_, content);
}

NestedScene::~NestedScene()
{
	obs_source_remove(source());
}

void SlowDraw::draw(void *param, uint32_t, uint32_t) noexcept
{
	auto &self = *static_cast<SlowDraw *>(param);
	{
		const std::lock_guard lock(self.mutex_);
		++self.draws_;
	}
	self.started_.notify_all();
	std::this_thread::sleep_for(kDrawTime);
}

void SlowDraw::waitForFrame()
{
	std::unique_lock lock(mutex_);
	// The next draw to start begins the frame, and the one after it ends it.
	const uint64_t wanted = draws_ + 2;
	started_.wait(lock, [&] { return draws_ >= wanted; });
}

DroppingDraw::DroppingDraw()
{
	obs_source_info info = {};
	info.id = kDroppingDrawId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW;
	info.get_name = droppingDrawName;
	info.create = createDroppingDraw;
	info.destroy = destroyDroppingDraw;
	info.get_width = droppingDrawSize;
	info.get_height = droppingDrawSize;
	info.video_render = renderDroppingDraw;
	info.type_data = this;
	obs_register_source(&info);
}

DroppingDraw::~DroppingDraw()
{
	drop();
}

OBSSourceAutoRelease DroppingDraw::createSource()
{
	return obs_source_create_private(kDroppingDrawId, "Dropping draw", nullptr);
}

void DroppingDraw::draw(void *param, uint32_t, uint32_t) noexcept
{
	auto &self = *static_cast<DroppingDraw *>(param);
	OBSSourceAutoRelease last;
	std::unique_lock lock(self.mutex_);
	if (self.step_ != Step::Asked) {
		return;
	}
	self.step_ = Step::Held;
	self.changed_.notify_all();
	self.changed_.wait(lock, [&self] { return self.step_ != Step::Held; });
	last = std::move(self.last_);
	self.step_ = Step::Idle;
	lock.unlock();
	last = nullptr;
}

void DroppingDraw::hold()
{
	OBSSourceAutoRelease source = createTestPattern(16, 16, "Dropped");
	std::unique_lock lock(mutex_);
	last_ = std::move(source);
	step_ = Step::Asked;
	changed_.wait(lock, [this] { return step_ == Step::Held; });
}

void DroppingDraw::drop()
{
	{
		const std::lock_guard lock(mutex_);
		step_ = Step::Dropping;
	}
	changed_.notify_all();
}

HeldDestroyQueue::HeldDestroyQueue()
{
	obs_queue_task(OBS_TASK_DESTROY, wait, this, false);
}

HeldDestroyQueue::~HeldDestroyQueue()
{
	std::unique_lock lock(mutex_);
	held_ = false;
	changed_.notify_all();
	changed_.wait(lock, [this] { return done_; });
}

void HeldDestroyQueue::wait(void *param) noexcept
{
	auto &self = *static_cast<HeldDestroyQueue *>(param);
	std::unique_lock lock(self.mutex_);
	self.changed_.wait(lock, [&self] { return !self.held_; });
	self.done_ = true;
	// With the lock held, as the queue goes right after it is let go.
	self.changed_.notify_all();
}

Watchdog::Watchdog() : deadline_(std::chrono::steady_clock::now() + kStepLimit), thread_([this] { watch(); }) {}

Watchdog::~Watchdog()
{
	{
		const std::lock_guard lock(mutex_);
		done_ = true;
	}
	changed_.notify_all();
	thread_.join();
}

void Watchdog::step(const char *name)
{
	const std::lock_guard lock(mutex_);
	step_ = name;
	deadline_ = std::chrono::steady_clock::now() + kStepLimit;
}

void Watchdog::watch()
{
	std::unique_lock lock(mutex_);
	while (!done_) {
		// The deadline only moves later, so a wait that ends early just waits again.
		changed_.wait_until(lock, deadline_);
		if (!done_ && std::chrono::steady_clock::now() >= deadline_) {
			std::fprintf(stderr, "FAILED: stuck for %d s %s; the test cannot go on and ends here\n",
				     static_cast<int>(std::chrono::seconds(kStepLimit).count()), step_.c_str());
			std::fflush(nullptr);
			std::_Exit(EXIT_FAILURE);
		}
	}
}

} // namespace tapeloop::test
