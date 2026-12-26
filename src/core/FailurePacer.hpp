// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/MediaTime.hpp"

#include <chrono>
#include <cstdint>
#include <optional>

namespace tapeloop {

// Paces the log lines of a failure that can repeat every frame: the first one is said at
// once and later ones at most once per interval, each with the number of failures left
// unsaid since the line before. Used from one thread.
class FailurePacer {
public:
	explicit FailurePacer(Nanoseconds interval = std::chrono::minutes{1}) noexcept : interval_(interval) {}

	// Counts failures seen at `now`, one or more. Empty when they are not to be said;
	// otherwise those left unsaid since the last line, all but one of these included.
	std::optional<uint64_t> fail(Nanoseconds now, uint64_t failures = 1) noexcept;

private:
	Nanoseconds interval_;
	std::optional<Nanoseconds> lastSaid_;
	uint64_t unsaid_ = 0;
};

// Paces the log lines of failures that something else counts, by the count read now and
// then. The count starts from zero again when what keeps it is emptied. Used from one
// thread.
class CountedFailurePacer {
public:
	explicit CountedFailurePacer(Nanoseconds interval = std::chrono::minutes{1}) noexcept : pacer_(interval) {}

	// Empty when `count`, read at `now`, has nothing to say; otherwise as FailurePacer::fail.
	std::optional<uint64_t> read(uint64_t count, Nanoseconds now) noexcept;

private:
	FailurePacer pacer_;
	uint64_t seen_ = 0;
};

} // namespace tapeloop
