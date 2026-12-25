// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include <cstddef>
#include <filesystem>
#include <vector>

namespace tapeloop::test {

// Counts the times the current thread asks the system about any of these files while the
// counter is alive, as std::filesystem does for a file's size or whether it exists. Only
// on Linux, where the test binary replaces libc's stat to make this possible.
class StatCounter {
public:
	explicit StatCounter(std::vector<std::filesystem::path> files);
	~StatCounter();

	StatCounter(const StatCounter &) = delete;
	StatCounter &operator=(const StatCounter &) = delete;
	StatCounter(StatCounter &&) = delete;
	StatCounter &operator=(StatCounter &&) = delete;

	size_t count() const noexcept { return count_; }

	// For the replacement of stat.
	static void asked(const char *file) noexcept;

private:
	const std::vector<std::filesystem::path> files_;
	size_t count_ = 0;
	StatCounter *previous_ = nullptr;
};

} // namespace tapeloop::test
