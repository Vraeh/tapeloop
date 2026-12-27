// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <util/base.h>

#include <array>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

namespace tapeloop::test {

// Counts the log lines whose format holds `text`, keeps the last of them, and passes
// every line on.
struct LogCounter {
	const char *text;
	int lines = 0;
	mutable std::mutex lastMutex;
	// Not a string: a line may be logged where a test allows no allocation.
	std::array<char, 1024> last{};
	log_handler_t previous = nullptr;
	void *previousParam = nullptr;
	std::chrono::steady_clock::time_point firstAt;
	std::chrono::steady_clock::time_point lastAt;

	explicit LogCounter(const char *counted) : text(counted)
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

	// From the first of them to the last.
	std::chrono::steady_clock::duration span()
	{
		const std::lock_guard lock(lastMutex);
		return lastAt - firstAt;
	}

	static void count(int level, const char *format, va_list args, void *param)
	{
		auto *counter = static_cast<LogCounter *>(param);
		if (std::strstr(format, counter->text)) {
			const auto now = std::chrono::steady_clock::now();
			const bool first = ++counter->lines == 1;
			const std::lock_guard lock(counter->lastMutex);
			va_list copy;
			va_copy(copy, args);
			std::vsnprintf(counter->last.data(), counter->last.size(), format, copy);
			va_end(copy);
			counter->lastAt = now;
			if (first) {
				counter->firstAt = now;
			}
		}
		counter->previous(level, format, args, counter->previousParam);
	}
};

} // namespace tapeloop::test
