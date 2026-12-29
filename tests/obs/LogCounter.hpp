// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <util/base.h>

#include <array>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <utility>

namespace tapeloop::test {

// Counts the log lines whose format holds `text`, keeps the last of them, and passes
// every line on: to the counters made before it, then to the handler libobs had.
//
// libobs reads its handler and the handler's parameter one after the other with no lock, so
// a thread that logs can take the one from before a change and the other from after it, or
// still be inside a handler that was replaced. So all counters share one handler that takes
// nothing from its parameter and stays when they leave, and one that leaves waits for the
// calls inside it.
struct LogCounter {
	const char *text;
	// Run for each of them before the code that logs it goes on. It must not throw, as libobs is
	// C, or destroy this counter or one made after it.
	std::function<void()> then;
	int lines = 0;
	// Of the last one.
	int level = 0;
	mutable std::mutex lastMutex;
	// Not a string: a line may be logged where a test allows no allocation.
	std::array<char, 1024> last{};

	explicit LogCounter(const char *counted, std::function<void()> action = {})
		: text(counted),
		  then(std::move(action))
	{
		const std::lock_guard lock(listMutex_);
		log_handler_t handler = nullptr;
		void *param = nullptr;
		base_get_log_handler(&handler, &param);
		if (handler != handleLine) {
			handler_ = handler;
			handlerParam_ = param;
			// The parameter stays as it is: a thread may be about to give it to the
			// handler being replaced.
			base_set_log_handler(handleLine, param);
		}
		older_ = newest_;
		newest_ = this;
	}
	~LogCounter()
	{
		std::unique_lock lock(listMutex_);
		leaving_ = true;
		callLeft_.wait(lock, [this] { return calls_ == 0; });
		LogCounter **link = &newest_;
		while (*link != this) {
			link = &(*link)->older_;
		}
		*link = older_;
	}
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

private:
	static void handleLine(int lineLevel, const char *format, va_list args, void *) noexcept
	{
		passOn(nullptr, lineLevel, format, args);
	}

	// To the counter made before `from`, or to the newest one if `from` is null.
	static void passOn(const LogCounter *from, int lineLevel, const char *format, va_list args)
	{
		std::unique_lock lock(listMutex_);
		LogCounter *counter = from ? from->older_ : newest_;
		// Or threads that never stop logging would keep it from leaving.
		while (counter && counter->leaving_) {
			counter = counter->older_;
		}
		if (!counter) {
			const log_handler_t handler = handler_;
			void *param = handlerParam_;
			lock.unlock();
			handler(lineLevel, format, args, param);
			return;
		}
		++counter->calls_;
		lock.unlock();

		const bool counted = counter->count(lineLevel, format, args);
		passOn(counter, lineLevel, format, args);
		if (counted && counter->then) {
			counter->then();
		}

		lock.lock();
		if (--counter->calls_ == 0) {
			callLeft_.notify_all();
		}
	}

	bool count(int lineLevel, const char *format, va_list args)
	{
		if (!std::strstr(format, text)) {
			return false;
		}
		const std::lock_guard lock(lastMutex);
		++lines;
		level = lineLevel;
		va_list copy;
		va_copy(copy, args);
		std::vsnprintf(last.data(), last.size(), format, copy);
		va_end(copy);
		return true;
	}

	// Guards everything below. Never held while an action or the handler runs: they may log,
	// or wait for a thread that does.
	static inline std::mutex listMutex_;
	static inline std::condition_variable callLeft_;
	static inline LogCounter *newest_ = nullptr;
	static inline log_handler_t handler_ = nullptr;
	static inline void *handlerParam_ = nullptr;
	LogCounter *older_ = nullptr;
	int calls_ = 0;
	bool leaving_ = false;
};

} // namespace tapeloop::test
