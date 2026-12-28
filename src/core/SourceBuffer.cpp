// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/SourceBuffer.hpp"

#include <algorithm>
#include <cassert>
#include <optional>
#include <utility>

namespace tapeloop {

SourceBuffer::SourceBuffer(SourceBufferConfig config)
	: config_(config),
	  maxBytes_(config.maxBytes),
	  builder_(config.frameDuration)
{
	assert(config.frameDuration > Nanoseconds{0});
}

void SourceBuffer::push(const EncodedPacket &packet)
{
	// Freed after unlocking, so a capture does not wait for it.
	std::optional<GopBuffers> released;
	std::lock_guard lock(mutex_);

	// A keyframe is refused too: a GOP that starts with it could not be read back either.
	if (!validPacketTiming(packet.pts, packet.dts)) {
		if (synced_) {
			++discontinuities_;
			synced_ = false;
			sealLocked();
		}
		++droppedBeforeKeyframe_;
		return;
	}

	if (synced_ && (packet.time <= lastTime_ || packet.dts < lastDts_)) {
		++discontinuities_;
		synced_ = false;
		sealLocked();
	}

	// Eviction waits for a keyframe, so with an encoder that sends no more of them only
	// this keeps the GOP being built from taking all the memory.
	if (synced_ && !packet.keyframe && saturatingSub(packet.time, builder_.startTime()) > kMaxOpenGop) {
		++discontinuities_;
		++droppedOpenGops_;
		synced_ = false;
		released = builder_.release();
	}

	if (!synced_ && !packet.keyframe) {
		++droppedBeforeKeyframe_;
		return;
	}

	// Until the packet is stored, the buffer counts as waiting for a keyframe, so a
	// failed allocation never leaves a GOP with a frame missing.
	const bool restarting = !synced_;
	synced_ = false;

	if (packet.keyframe) {
		// After a failed seal the builder can still hold the previous GOP.
		sealLocked();
		released = builder_.takeExcess();
		// After a discontinuity the new run can start earlier than what is held.
		// Times in the buffer must keep increasing for clips to find frames, so the
		// GOPs that do not end before the new keyframe make way for it, before
		// eviction measures what is left.
		if (restarting) {
			dropFromLocked(packet.time);
		}
		evictLocked(packet.time);
	}

	builder_.append(packet);
	lastTime_ = packet.time;
	lastDts_ = packet.dts;
	synced_ = true;
}

void SourceBuffer::setCodecConfig(VideoCodec codec, std::span<const uint8_t> codecConfig)
{
	// The copy is made before locking, so the encoder thread never waits for it.
	std::shared_ptr<const CodecConfig> shared;
	if (!codecConfig.empty()) {
		shared = std::make_shared<const CodecConfig>(codecConfig.begin(), codecConfig.end());
	}

	std::lock_guard lock(mutex_);
	sealLocked();
	builder_.setCodecConfig(codec, std::move(shared));
	if (synced_) {
		++discontinuities_;
	}
	synced_ = false;
}

Clip SourceBuffer::clip(Nanoseconds duration) const
{
	std::vector<std::shared_ptr<const Gop>> gops;
	Nanoseconds from{0};
	Nanoseconds to{0};
	{
		std::lock_guard lock(mutex_);
		if (gops_.empty() && builder_.empty()) {
			return {};
		}
		to = newestTimeLocked();
		from = saturatingSub(to, std::max(duration, Nanoseconds{0}));
		gops = collectLocked(from, to);
	}
	return Clip(std::move(gops), from, to);
}

Clip SourceBuffer::clip(Nanoseconds from, Nanoseconds to) const
{
	std::vector<std::shared_ptr<const Gop>> gops;
	{
		std::lock_guard lock(mutex_);
		gops = collectLocked(from, to);
	}
	return Clip(std::move(gops), from, to);
}

SourceBufferStats SourceBuffer::stats() const
{
	std::lock_guard lock(mutex_);

	SourceBufferStats stats;
	stats.bytes = sealedBytes_ + builder_.byteSize();
	stats.gopCount = gops_.size() + (builder_.empty() ? 0 : 1);

	// GOPs that share a configuration are adjacent, because the buffer never goes back
	// to an earlier one, so counting at each change of pointer counts each one once.
	const CodecConfig *previous = nullptr;
	const auto countConfig = [&](const CodecConfig *codecConfig) {
		if (codecConfig && codecConfig != previous) {
			stats.configBytes += codecConfig->size();
		}
		previous = codecConfig;
	};
	for (const auto &gop : gops_) {
		countConfig(gop->codecConfig());
	}
	if (!builder_.empty()) {
		countConfig(builder_.codecConfig());
	}

	stats.oldestTime = oldestStartLocked().value_or(Nanoseconds{0});
	stats.newestTime = newestTimeLocked();
	stats.droppedBeforeKeyframe = droppedBeforeKeyframe_;
	stats.discontinuities = discontinuities_;
	stats.droppedOpenGops = droppedOpenGops_;
	return stats;
}

std::optional<Nanoseconds> SourceBuffer::oldestStart() const
{
	std::lock_guard lock(mutex_);
	return oldestStartLocked();
}

void SourceBuffer::clear()
{
	// Released after unlocking, so freeing the memory does not hold up the encoder.
	std::deque<std::shared_ptr<const Gop>> released;
	std::optional<GopBuffers> releasedOpen;
	{
		std::lock_guard lock(mutex_);
		released.swap(gops_);
		releasedOpen = builder_.release();
		sealedBytes_ = 0;
		synced_ = false;
		lastTime_ = Nanoseconds{0};
		lastDts_ = 0;
		droppedBeforeKeyframe_ = 0;
		discontinuities_ = 0;
		droppedOpenGops_ = 0;
	}
}

bool SourceBuffer::holds(const Gop &gop) const
{
	std::lock_guard lock(mutex_);
	const Nanoseconds start = gop.startTime();
	auto it = std::partition_point(gops_.begin(), gops_.end(),
				       [start](const auto &held) { return held->startTime() < start; });
	for (; it != gops_.end() && (*it)->startTime() == start; ++it) {
		if (it->get() == &gop) {
			return true;
		}
	}
	return false;
}

void SourceBuffer::setByteBudget(size_t maxBytes)
{
	std::lock_guard lock(mutex_);
	maxBytes_ = maxBytes;
}

size_t SourceBuffer::byteBudget() const
{
	std::lock_guard lock(mutex_);
	return maxBytes_;
}

std::vector<std::shared_ptr<const Gop>> SourceBuffer::collectLocked(Nanoseconds from, Nanoseconds to) const
{
	std::vector<std::shared_ptr<const Gop>> gops;
	if (from > to) {
		return gops;
	}

	const auto first = std::partition_point(gops_.begin(), gops_.end(),
						[from](const auto &gop) { return gop->lastTime() < from; });
	const auto last =
		std::partition_point(first, gops_.end(), [to](const auto &gop) { return gop->startTime() <= to; });
	gops.reserve(static_cast<size_t>(last - first) + 1);
	gops.insert(gops.end(), first, last);

	if (!builder_.empty() && builder_.startTime() <= to && builder_.lastTime() >= from) {
		gops.push_back(builder_.snapshot());
	}

	return gops;
}

void SourceBuffer::sealLocked()
{
	if (builder_.empty()) {
		return;
	}

	// Stored before the builder lets go of the packets, so a failed allocation loses
	// nothing.
	gops_.push_back(builder_.snapshot());
	builder_.clear();
	sealedBytes_ += gops_.back()->byteSize();
}

void SourceBuffer::expire(Nanoseconds now)
{
	std::optional<GopBuffers> released;
	std::lock_guard lock(mutex_);
	const Nanoseconds start = saturatingSub(now, config_.window);
	if (!builder_.empty() && saturatingAdd(builder_.lastTime(), config_.frameDuration) <= start) {
		released = builder_.release();
		synced_ = false;
	}
	dropEndingByLocked(start);
}

void SourceBuffer::evictLocked(Nanoseconds newest)
{
	// After a gap, as when a source comes back from an outage, what came before and ends
	// before the window goes at once rather than once the new footage fills the window.
	dropEndingByLocked(saturatingSub(newest, config_.window));
	while (gops_.size() > 1 && sealedBytes_ > maxBytes_) {
		sealedBytes_ -= gops_.front()->byteSize();
		gops_.pop_front();
	}
}

void SourceBuffer::dropEndingByLocked(Nanoseconds start)
{
	while (!gops_.empty() && gops_.front()->endTime() <= start) {
		sealedBytes_ -= gops_.front()->byteSize();
		gops_.pop_front();
	}
}

void SourceBuffer::dropFromLocked(Nanoseconds time)
{
	while (!gops_.empty() && gops_.back()->lastTime() >= time) {
		sealedBytes_ -= gops_.back()->byteSize();
		gops_.pop_back();
	}
}

std::optional<Nanoseconds> SourceBuffer::oldestStartLocked() const noexcept
{
	if (!gops_.empty()) {
		return gops_.front()->startTime();
	}
	if (!builder_.empty()) {
		return builder_.startTime();
	}
	return std::nullopt;
}

Nanoseconds SourceBuffer::newestTimeLocked() const noexcept
{
	if (!builder_.empty()) {
		return builder_.lastTime();
	}
	if (!gops_.empty()) {
		return gops_.back()->lastTime();
	}
	return Nanoseconds{0};
}

} // namespace tapeloop
