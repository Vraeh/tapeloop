// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <util/base.h>

#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace tapeloop::test {

// Counts the log lines whose format holds `text`, from any thread, keeps the last of them,
// and passes every line on. libobs cannot tell when another thread is done with a handler
// it has read, so the handler stays set once a counter has set it, and finds the counters
// alive itself.
struct LogCounter {
	const char *text;
	std::atomic<int> lines{0};
	// Not a string: a line may be logged where a test allows no allocation.
	std::array<char, 1024> last{};

	explicit LogCounter(const char *counted) : text(counted)
	{
		const std::scoped_lock lock(mutex_);
		log_handler_t current = nullptr;
		void *currentParam = nullptr;
		base_get_log_handler(&current, &currentParam);
		if (current != count) {
			previous_ = current;
			previousParam_ = currentParam;
			base_set_log_handler(count, nullptr);
		}
		alive_.push_back(this);
	}
	~LogCounter()
	{
		const std::scoped_lock lock(mutex_);
		std::erase(alive_, this);
	}
	LogCounter(const LogCounter &) = delete;
	LogCounter &operator=(const LogCounter &) = delete;

	bool lastHolds(const char *part) const noexcept
	{
		const std::lock_guard lock(mutex_);
		return std::strstr(last.data(), part) != nullptr;
	}
	std::string lastLine() const
	{
		const std::lock_guard lock(mutex_);
		return last.data();
	}

	static void count(int level, const char *format, va_list args, void *) noexcept
	{
		log_handler_t next = nullptr;
		void *nextParam = nullptr;
		{
			const std::scoped_lock lock(mutex_);
			for (LogCounter *counter : alive_) {
				if (std::strstr(format, counter->text)) {
					++counter->lines;
					va_list copy;
					va_copy(copy, args);
					std::vsnprintf(counter->last.data(), counter->last.size(), format, copy);
					va_end(copy);
				}
			}
			next = previous_;
			nextParam = previousParam_;
		}
		next(level, format, args, nextParam);
	}

private:
	static inline std::mutex mutex_;
	static inline std::vector<LogCounter *> alive_;
	static inline log_handler_t previous_ = nullptr;
	static inline void *previousParam_ = nullptr;
};

} // namespace tapeloop::test
