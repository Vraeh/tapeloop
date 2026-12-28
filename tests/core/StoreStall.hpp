// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/ReplayStore.hpp"

#include "StoredReplays.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace tapeloop::test {

// Stands for a disk that falls behind: stops the store's jobs at a known point until
// release(), so that the captures asked for next wait, while the store still makes reads.
// Declare it after the store, which could not close before the stall lets it go on.
//
// What stops the store is an object whose last owner waits as it lets go of it. A test that
// had a copy could be that owner when the store is faster, so none is handed out.
class StoreStall {
public:
	StoreStall() : state_(std::make_shared<State>()) {}
	~StoreStall() { release(); }

	StoreStall(const StoreStall &) = delete;
	StoreStall &operator=(const StoreStall &) = delete;
	StoreStall(StoreStall &&) = delete;
	StoreStall &operator=(StoreStall &&) = delete;

	// Asks for a capture and returns once the store has written it and stopped as it lets
	// go of its GOPs.
	void stop(ReplayStore &store, const std::filesystem::path &folder) const
	{
		std::vector<CaptureSource> sources;
		{
			Gops gops = makeGops(2);
			gops.back() = hold(gops.back());
			sources.push_back(sourceOf("stalled", gops));
		}
		// Moved all the way: a braced list would keep a copy until write() returns.
		store.write(captureOf(folder, std::move(sources), "stalled"));
		waitReached();
	}

	// For a capture that is to stop the store in the middle of its write, as it sets the
	// index of these files. Wait for it with waitReached().
	std::shared_ptr<ReplayFiles> files() const
	{
		auto files = std::make_shared<ReplayFiles>();
		files->set({}, hold(std::make_shared<const ReplayIndex>()));
		return files;
	}

	// Returns once the store has stopped.
	void waitReached() const
	{
		std::unique_lock lock(state_->mutex);
		REQUIRE(state_->changed.wait_for(lock, std::chrono::minutes(1), [this] { return state_->reached; }));
	}

	void release() const
	{
		{
			const std::lock_guard lock(state_->mutex);
			state_->released = true;
		}
		state_->changed.notify_all();
	}

private:
	// Shared with the owners of what is held, which can outlive the stall.
	struct State {
		std::mutex mutex;
		std::condition_variable changed;
		// The one that calls release(), so it never waits for it.
		const std::thread::id test = std::this_thread::get_id();
		bool reached = false;
		bool released = false;
	};

	// The same object, through an owner that stops whoever lets go of it last.
	template<typename T> std::shared_ptr<const T> hold(std::shared_ptr<const T> object) const
	{
		const T *held = object.get();
		return std::shared_ptr<const T>(held, [state = state_, object = std::move(object)](const T *) {
			if (std::this_thread::get_id() == state->test) {
				return;
			}
			std::unique_lock lock(state->mutex);
			state->reached = true;
			state->changed.notify_all();
			state->changed.wait(lock, [&state] { return state->released; });
		});
	}

	std::shared_ptr<State> state_;
};

} // namespace tapeloop::test
