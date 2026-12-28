// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioIntake.hpp"

#include <cstddef>

namespace tapeloop {

void AudioIntake::drain(TimedAudioSink *sink) noexcept
{
	for (size_t taken = 0; taken < RawAudioRing::kPacketCapacity; ++taken) {
		const RawAudioPacket *packet = ring_.front();
		if (packet == nullptr) {
			return;
		}
		take(*packet, sink);
		ring_.pop();
	}
}

AudioIntakeStats AudioIntake::stats() const noexcept
{
	AudioIntakeStats stats;
	stats.packets = packets_.load(std::memory_order_relaxed);
	stats.frames = frames_.load(std::memory_order_relaxed);
	stats.runs = runs_.load(std::memory_order_relaxed);
	stats.discontinuities = discontinuities_.load(std::memory_order_relaxed);
	stats.losses = ring_.losses();
	const int64_t lastArrival = lastArrival_.load(std::memory_order_relaxed);
	if (lastArrival >= 0) {
		stats.lastArrival = Nanoseconds{lastArrival};
	}
	const int64_t lastTime = lastTime_.load(std::memory_order_relaxed);
	if (lastTime != kNoTime) {
		stats.lastTime = Nanoseconds{lastTime};
	}
	return stats;
}

void AudioIntake::take(const RawAudioPacket &packet, TimedAudioSink *sink) noexcept
{
	// The clock gets every packet, because libobs did: also one that has lost its samples.
	std::optional<TimedAudio> timed = clock_.place(packet.captured);
	if (timed) {
		runs_.store(timed->run + 1, std::memory_order_relaxed);
		lastTime_.store(timed->time.count(), std::memory_order_relaxed);
	}
	if (timed && !packet.samplesLost) {
		timed->discontinuity = timed->discontinuity || gap_;
		gap_ = false;
		frames_.fetch_add(timed->frames, std::memory_order_relaxed);
		if (timed->discontinuity) {
			discontinuities_.fetch_add(1, std::memory_order_relaxed);
		}
	} else if (packet.captured.frames != 0) {
		gap_ = true;
	}
	if (timed && sink != nullptr) {
		sink->take(*timed, packet);
	}
	lastArrival_.store(packet.captured.arrival.count(), std::memory_order_relaxed);
	packets_.fetch_add(1, std::memory_order_relaxed);
}

} // namespace tapeloop
