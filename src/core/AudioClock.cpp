// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioClock.hpp"

namespace tapeloop {

namespace {

// libobs's MAX_TS_VAR and TS_SMOOTHING_THRESHOLD.
constexpr uint64_t kJump = 2'000'000'000;
constexpr uint64_t kSnap = 70'000'000;

constexpr uint64_t distance(uint64_t a, uint64_t b) noexcept
{
	return a < b ? b - a : a - b;
}

// A place just before zero has wrapped around to the top of the range, and one past the end
// of int64 has not. Measured from the clock, both come out on their own side of it.
Nanoseconds onClock(uint64_t place, Nanoseconds clock) noexcept
{
	const uint64_t sinceClock = place - static_cast<uint64_t>(clock.count());
	return saturatingAdd(clock, Nanoseconds{static_cast<int64_t>(sinceClock)});
}

} // namespace

std::optional<TimedAudio> AudioClock::place(const CapturedAudio &packet) noexcept
{
	if (!packet.valid()) {
		return std::nullopt;
	}
	const uint32_t rate = packet.format.sampleRate;
	const auto arrival = static_cast<uint64_t>(packet.arrival.count());
	if (started_ && packet.source != source_) {
		// libobs keeps all of this per source, so nothing of the last one applies.
		const uint64_t runs = runs_;
		*this = AudioClock{};
		runs_ = runs;
	}
	source_ = packet.source;
	const bool first = !started_;
	started_ = true;

	const bool usesObsClock = distance(packet.rawTime, arrival) < kJump;
	if (usesObsClock) {
		adjust_ = 0;
	} else if (first) {
		adjust_ = arrival - packet.rawTime;
	}

	uint64_t raw = packet.rawTime;
	bool restarted = false;
	if (expectedRaw_ != 0) {
		const uint64_t off = distance(expectedRaw_, raw);
		if (off > kJump && !usesObsClock) {
			// libobs empties the source's buffer and starts it again at the clock.
			adjust_ = arrival - raw;
			expectedPlace_ = arrival;
			restarted = true;
		} else if (off < kSnap) {
			raw = expectedRaw_;
		}
	}
	// The sum of rounded lengths drifts from the samples, but the program has the same
	// drift in where it expects the next packet.
	expectedRaw_ = raw + static_cast<uint64_t>(framesToTime(packet.frames, rate).count());

	uint64_t position = raw + adjust_;
	bool append = false;
	if (expectedPlace_ != 0) {
		const uint64_t off = distance(expectedPlace_, position);
		append = off < kSnap;
		if (off > kJump) {
			adjust_ = arrival - packet.rawTime;
			position = arrival;
		}
	}

	// A new offset moves contiguous audio only if there was one before: set from zero, it
	// waits for the next packet that is placed instead of appended.
	if (packet.syncOffset != lastOffset_ && lastOffset_ != Nanoseconds{0}) {
		append = false;
	}
	lastOffset_ = packet.syncOffset;

	expectedPlace_ = expectedRaw_ + adjust_;
	if (first) {
		// Placing a packet before what the source has makes libobs expect the next one at
		// the start of this one, offset included. With an offset over 2 s the next packet
		// then looks like a jump and lands at its arrival. The audio thread moves the start
		// of what the source has, unseen from here, so this is done only for the first
		// packet, when there is nothing yet.
		expectedPlace_ = position + static_cast<uint64_t>(packet.syncOffset.count());
	}

	// Where the audio so far ends, at the rate it had, and so where more of it is appended.
	const Nanoseconds end = saturatingAdd(start_, framesToTime(frames_, format_.sampleRate));
	Nanoseconds time = end;
	bool contiguous = append && !restarted;
	if (!contiguous) {
		// After a restart the packet is appended to the empty buffer, so it plays without
		// the offset.
		placedOffset_ = append ? Nanoseconds{0} : packet.syncOffset;
		const Nanoseconds placed = saturatingAdd(onClock(position, packet.arrival), placedOffset_);
		// Audio can be placed right where the last ended, give or take the rounding.
		const Nanoseconds gap = saturatingSub(placed, end);
		const Nanoseconds sample = framesToTime(1, rate);
		contiguous = !first && gap >= -sample && gap <= sample;
		if (!contiguous) {
			time = placed;
		}
	}

	if (!contiguous) {
		start_ = time;
		frames_ = 0;
		apart_ = true;
	}
	if (packet.frames == 0) {
		return std::nullopt;
	}

	// A new format changes nothing in where libobs puts the source's audio, so only the run
	// is new.
	if (!lastEnd_ || time < *lastEnd_ || packet.format != format_) {
		++runs_;
		start_ = time;
		frames_ = 0;
		apart_ = true;
	}
	format_ = packet.format;
	frames_ += packet.frames;
	lastEnd_ = saturatingAdd(start_, framesToTime(frames_, rate));

	TimedAudio timed;
	timed.time = time;
	timed.frames = packet.frames;
	timed.rawTime = packet.rawTime;
	timed.syncOffset = placedOffset_;
	timed.run = runs_ - 1;
	timed.discontinuity = apart_;
	apart_ = false;
	return timed;
}

} // namespace tapeloop
