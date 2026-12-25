// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/ViewMemory.hpp"

#include <algorithm>
#include <limits>

namespace tapeloop {
namespace {

constexpr uint64_t kMaxBytes = std::numeric_limits<uint64_t>::max();

uint64_t cappedAdd(uint64_t a, uint64_t b) noexcept
{
	return b > kMaxBytes - a ? kMaxBytes : a + b;
}

uint64_t pictureBytes(FrameSize size, uint64_t bytesPerPixel) noexcept
{
	const uint64_t pixels = uint64_t{size.width} * size.height;
	return pixels > kMaxBytes / bytesPerPixel ? kMaxBytes : pixels * bytesPerPixel;
}

bool fits(const ViewRequest &request) noexcept
{
	constexpr uint64_t kReserve = ViewMemoryGate::kReserve;
	const uint64_t extra = request.cost - std::min(request.cost, request.replaced);
	// What the old view frees is enough for one no larger, whatever the report shows.
	if (!request.room || extra == 0) {
		return true;
	}
	return *request.room >= kReserve && extra <= *request.room - kReserve;
}

} // namespace

uint64_t viewMemoryCost(FrameSize source, FrameSize output, bool encoderTextures) noexcept
{
	// The view is drawn in RGBA at the source's size.
	constexpr uint64_t kSourceBytes = 4;
	// At the replay's size: an RGBA texture (4), its conversion to NV12 (1.5), the NV12
	// texture shared with the encoder (1.5) and two sets of two to read it back (6).
	constexpr uint64_t kOutputBytes = 13;
	// The ten that queue for the encoder.
	constexpr uint64_t kQueueBytes = 15;
	return cappedAdd(pictureBytes(source, kSourceBytes),
			 pictureBytes(output, encoderTextures ? kOutputBytes + kQueueBytes : kOutputBytes));
}

ViewAnswer ViewMemoryGate::ask(const ViewHistory &source, const ViewRequest &request) const noexcept
{
	if (source.rehearsedViews_ >= kRehearsedViews) {
		return {.start = ViewStart::Wait, .doubt = ViewDoubt::Failed, .until = std::nullopt};
	}
	if (source.failure_) {
		if (const std::optional<Nanoseconds> until = heldBackUntil(*source.failure_, request)) {
			return {.start = ViewStart::Wait, .doubt = ViewDoubt::Failed, .until = until};
		}
	}

	if (!fits(request)) {
		if (request.cost > std::max(kFloor, request.ran)) {
			return {.start = ViewStart::Wait,
				.doubt = ViewDoubt::LowMemory,
				.until = saturatingAdd(request.now, kRecheck)};
		}
		return {.start = ViewStart::Rehearse, .doubt = ViewDoubt::LowMemory, .until = std::nullopt};
	}
	if (source.failedLast_ || (lastFailure_ && request.now < saturatingAdd(*lastFailure_, kRehearseFor))) {
		return {.start = ViewStart::Rehearse, .doubt = ViewDoubt::Failed, .until = std::nullopt};
	}
	return {};
}

std::optional<Nanoseconds> ViewMemoryGate::heldBackUntil(const ViewHistory::Failure &failure,
							 const ViewRequest &request) noexcept
{
	const Nanoseconds delay = failure.cost == request.cost ? failure.delay : kFirstRetry;
	const Nanoseconds retry = saturatingAdd(failure.at, delay);
	if (request.now >= retry) {
		return std::nullopt;
	}
	if (!failure.room) {
		return retry;
	}
	const Nanoseconds firstLook = saturatingAdd(failure.at, kRecheck);
	if (request.now < firstLook) {
		return firstLook;
	}
	if (request.room && *request.room >= *failure.room && *request.room - *failure.room >= request.cost) {
		return std::nullopt;
	}
	return std::min(retry, saturatingAdd(request.now, kRecheck));
}

void ViewMemoryGate::failed(ViewHistory &source, const ViewRequest &request, ViewFailure failure) noexcept
{
	lastFailure_ = request.now;
	source.failedLast_ = true;
	if (failure == ViewFailure::RehearsedView) {
		++source.rehearsedViews_;
	}

	ViewHistory::Failure next;
	next.cost = request.cost;
	next.at = request.now;
	next.delay = kFirstRetry;
	next.room = request.room;
	if (source.failure_ && source.failure_->cost == request.cost) {
		next.delay = std::min(source.failure_->delay * 2, kLongestRetry);
	}
	source.failure_ = next;
}

} // namespace tapeloop
