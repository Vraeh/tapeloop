// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <util/base.h>

#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <utility>

namespace tapeloop::test {

// Counts the log lines whose format holds `text`, keeps the last of them, and passes
// every line on.
struct LogCounter {
	const char *text;
	// Run for each of them before the code that logs it goes on. libobs is C: it must not throw.
	std::function<void()> then;
	int lines = 0;
	// Of the last one.
	int level = 0;
	mutable std::mutex lastMutex;
	// Not a string: a line may be logged where a test allows no allocation.
	std::array<char, 1024> last{};
	log_handler_t previous = nullptr;
	void *previousParam = nullptr;

	explicit LogCounter(const char *counted, std::function<void()> action = {})
		: text(counted),
		  then(std::move(action))
	{
		base_get_log_handler(&previous, &previousParam);
		base_set_log_handler(count, this);
	}
	~LogCounter() { base_set_log_handler(previous, previousParam); }
	LogCounter(const LogCounter &) = delete;
	LogCounter &operator=(const LogCounter &) = delete;

	bool lastHolds(const char *part) const noexcept
	{
		const std::lock_guard lock(lastMutex);
		return std::strstr(last.data(), part) != nullptr;
	}
	std::string lastLine() const
	{
		const std::lock_guard lock(lastMutex);
		return last.data();
	}

	static void count(int lineLevel, const char *format, va_list args, void *param)
	{
		auto *counter = static_cast<LogCounter *>(param);
		const bool counted = std::strstr(format, counter->text) != nullptr;
		if (counted) {
			++counter->lines;
			counter->level = lineLevel;
			const std::lock_guard lock(counter->lastMutex);
			va_list copy;
			va_copy(copy, args);
			std::vsnprintf(counter->last.data(), counter->last.size(), format, copy);
			va_end(copy);
		}
		counter->previous(lineLevel, format, args, counter->previousParam);
		if (counted && counter->then) {
			counter->then();
		}
	}
};

} // namespace tapeloop::test
