// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <util/base.h>

#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace tapeloop::test {

// Counts the log lines whose format holds `text`, keeps the last of them, and passes every
// line on.
struct LogCounter {
	const char *text;
	int lines = 0;
	// Not a string: a line may be logged where a test allows no allocation.
	std::array<char, 512> last{};
	log_handler_t previous = nullptr;
	void *previousParam = nullptr;

	explicit LogCounter(const char *counted) : text(counted)
	{
		base_get_log_handler(&previous, &previousParam);
		base_set_log_handler(count, this);
	}
	~LogCounter() { base_set_log_handler(previous, previousParam); }
	LogCounter(const LogCounter &) = delete;
	LogCounter &operator=(const LogCounter &) = delete;

	bool lastHolds(const char *part) const noexcept { return std::strstr(last.data(), part) != nullptr; }

	static void count(int level, const char *format, va_list args, void *param)
	{
		auto *counter = static_cast<LogCounter *>(param);
		if (std::strstr(format, counter->text)) {
			++counter->lines;
			va_list copy;
			va_copy(copy, args);
			std::vsnprintf(counter->last.data(), counter->last.size(), format, copy);
			va_end(copy);
		}
		counter->previous(level, format, args, counter->previousParam);
	}
};

} // namespace tapeloop::test
