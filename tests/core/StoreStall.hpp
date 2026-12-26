// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <condition_variable>
#include <memory>
#include <mutex>
#include <utility>

namespace tapeloop::test {

// Stands for a disk that falls behind: the thread that lets go of an object held through the
// stall stops there until release(). So a store, once it has written a capture with a GOP
// held through it, leaves the captures asked for after it waiting, and still makes reads.
class StoreStall {
public:
	StoreStall() : state_(std::make_shared<State>()) {}
	~StoreStall() { release(); }

	StoreStall(const StoreStall &) = delete;
	StoreStall &operator=(const StoreStall &) = delete;
	StoreStall(StoreStall &&) = delete;
	StoreStall &operator=(StoreStall &&) = delete;

	// The same object, through an owner that stops whoever lets go of it last. The thread
	// that does must not be the one that calls release().
	template<typename T> std::shared_ptr<const T> hold(std::shared_ptr<const T> object) const
	{
		const T *held = object.get();
		return std::shared_ptr<const T>(held, [state = state_, object = std::move(object)](const T *) {
			std::unique_lock lock(state->mutex);
			state->reached = true;
			state->changed.notify_all();
			state->changed.wait(lock, [&state] { return state->released; });
		});
	}

	// Returns once a thread has stopped at the stall.
	void waitReached() const
	{
		std::unique_lock lock(state_->mutex);
		state_->changed.wait(lock, [this] { return state_->reached; });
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
	// Shared with the owners it hands out, which can outlive the stall.
	struct State {
		std::mutex mutex;
		std::condition_variable changed;
		bool reached = false;
		bool released = false;
	};

	std::shared_ptr<State> state_;
};

} // namespace tapeloop::test
