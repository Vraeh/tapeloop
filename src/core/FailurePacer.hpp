// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/MediaTime.hpp"

#include <chrono>
#include <cstdint>
#include <optional>

namespace tapeloop {

// Paces the log lines of a failure that can repeat every frame, to one per interval. Used
// from one thread.
class FailurePacer {
public:
	explicit FailurePacer(Nanoseconds interval = std::chrono::minutes{1}) noexcept : interval_(interval) {}

	// At least one failure. Empty when nothing is to be said now; otherwise how many
	// went unsaid.
	std::optional<uint64_t> fail(Nanoseconds now, uint64_t failures = 1) noexcept;

private:
	Nanoseconds interval_;
	std::optional<Nanoseconds> lastSaid_;
	uint64_t unsaid_ = 0;
};

// For failures that something else counts; the count may start again from zero. Used from
// one thread.
class CountedFailurePacer {
public:
	explicit CountedFailurePacer(Nanoseconds interval = std::chrono::minutes{1}) noexcept : pacer_(interval) {}

	std::optional<uint64_t> read(uint64_t count, Nanoseconds now) noexcept;

private:
	FailurePacer pacer_;
	uint64_t seen_ = 0;
};

} // namespace tapeloop
