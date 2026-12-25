// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/FileIo.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <thread>
#include <utility>

namespace tapeloop::test {

// Keeps whoever writes a replay file waiting at its first step until it is let go: with
// it the thread a store runs its jobs on is busy for as long as a test needs. Made after
// the store, so that a test that fails lets go before the store closes.
class HeldWrites {
public:
	HeldWrites()
	{
		held() = true;
		setFileHook([](FileStep, uint64_t, size_t) {
			while (held()) {
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		});
	}
	~HeldWrites()
	{
		letGo();
		setFileHook(nullptr);
	}

	HeldWrites(const HeldWrites &) = delete;
	HeldWrites &operator=(const HeldWrites &) = delete;
	HeldWrites(HeldWrites &&) = delete;
	HeldWrites &operator=(HeldWrites &&) = delete;

	static void letGo() { held() = false; }

private:
	static std::atomic<bool> &held()
	{
		static std::atomic<bool> value{false};
		return value;
	}
};

// Keeps whoever opens one file to read it waiting until it is let go, or for a minute, as a
// disk that does not answer would. One at a time, made after the store for the same reason.
class HeldRead {
public:
	explicit HeldRead(std::filesystem::path path)
	{
		holdInstead(std::move(path));
		setOpenHook(wait);
	}
	~HeldRead()
	{
		letGo();
		setOpenHook(nullptr);
	}

	HeldRead(const HeldRead &) = delete;
	HeldRead &operator=(const HeldRead &) = delete;
	HeldRead(HeldRead &&) = delete;
	HeldRead &operator=(HeldRead &&) = delete;

	// Lets go of the file held so far.
	static void holdInstead(std::filesystem::path path)
	{
		State &held = state();
		{
			const std::lock_guard lock(held.mutex);
			held.path = std::move(path);
			held.asked = false;
		}
		held.changed.notify_all();
	}
	static void letGo() { holdInstead({}); }

	// Whether someone came to read the file held; false if nobody does for long.
	static bool waitAsked()
	{
		State &held = state();
		std::unique_lock lock(held.mutex);
		return held.changed.wait_for(lock, std::chrono::seconds(20), [&held] { return held.asked; });
	}

private:
	struct State {
		std::mutex mutex;
		std::condition_variable changed;
		// Empty when nothing is held.
		std::filesystem::path path;
		bool asked = false;
	};

	static State &state()
	{
		static State value;
		return value;
	}

	static void wait(const std::filesystem::path &path)
	{
		State &held = state();
		std::unique_lock lock(held.mutex);
		if (path != held.path) {
			return;
		}
		held.asked = true;
		held.changed.notify_all();
		// A test whose own thread comes to read, which is the one that would let go, has to
		// fail rather than hang.
		if (!held.changed.wait_for(lock, std::chrono::seconds(60), [&] { return path != held.path; })) {
			held.path.clear();
		}
	}
};

} // namespace tapeloop::test
