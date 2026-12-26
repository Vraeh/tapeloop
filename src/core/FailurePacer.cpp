// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/FailurePacer.hpp"

namespace tapeloop {

std::optional<uint64_t> FailurePacer::fail(Nanoseconds now, uint64_t failures) noexcept
{
	// A clock that went back would otherwise keep failures unsaid until it was past the
	// last line again.
	if (lastSaid_ && now >= *lastSaid_ && saturatingSub(now, *lastSaid_) < interval_) {
		unsaid_ += failures;
		return std::nullopt;
	}
	lastSaid_ = now;
	const uint64_t unsaid = unsaid_ + failures - 1;
	unsaid_ = 0;
	return unsaid;
}

std::optional<uint64_t> CountedFailurePacer::read(uint64_t count, Nanoseconds now) noexcept
{
	// A count lower than the last one started over, so all of it is new.
	const uint64_t failures = count < seen_ ? count : count - seen_;
	seen_ = count;
	if (failures == 0) {
		return std::nullopt;
	}
	return pacer_.fail(now, failures);
}

} // namespace tapeloop
