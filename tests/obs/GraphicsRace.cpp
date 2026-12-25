// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "GraphicsRace.hpp"

#include <cstdio>
#include <cstdlib>

using namespace std::chrono_literals;

namespace tapeloop::test {
namespace {

// Long enough for the test thread to wake up and get to work on a busy machine.
constexpr auto kDrawTime = 5ms;
// Many times what a step takes, sanitizers and a busy machine included.
constexpr auto kStepLimit = 30s;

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
