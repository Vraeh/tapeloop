// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioClock.hpp"

#include <algorithm>

namespace tapeloop {

namespace {

// libobs's MAX_TS_VAR and TS_SMOOTHING_THRESHOLD.
constexpr uint64_t kJump = 2'000'000'000;
constexpr uint64_t kSnap = 70'000'000;

// libobs's AUDIO_OUTPUT_FRAMES: what its audio thread takes from every source at a time.
constexpr uint64_t kTickFrames = 1024;
// How far from its expected place the start of the buffer can be: the delay of the resampler,
// and the time between libobs reading the clock and the callback doing it.
constexpr Nanoseconds kPlaceSlack{2'000'000};
// The part of it that is the time between the two reads, with room to spare.
constexpr Nanoseconds kReadSlack{100'000};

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

// Whether two places are a whole number of ticks apart, give or take the rounding. Counted in
// frames, because the rounding of one tick adds up to more than a sample in some minutes.
bool wholeTicksApart(Nanoseconds a, Nanoseconds b, uint32_t rate) noexcept
{
	const Nanoseconds apart = std::chrono::abs(saturatingSub(a, b));
	const Nanoseconds tick = framesToTime(kTickFrames, rate);
	const auto ticks = static_cast<uint64_t>(saturatingAdd(apart, tick / 2) / tick);
	return std::chrono::abs(apart - framesToTime(ticks * kTickFrames, rate)) <= framesToTime(1, rate);
}

} // namespace

std::optional<TimedAudio> AudioClock::place(const CapturedAudio &packet) noexcept
{
	if (!packet.valid()) {
		return std::nullopt;
	}
	const uint32_t rate = packet.format.sampleRate;
	if (started_ && packet.source != source_) {
		// libobs keeps all of this per source, so nothing of the last one applies.
		const uint64_t runs = runs_;
		*this = AudioClock{};
		runs_ = runs;
	}
	source_ = packet.source;
	const bool first = !started_;
	started_ = true;

	Placement placement = followTimestamps(packet, first);
	followBuffer(packet, first, placement);

	const Nanoseconds end = audioEnd();
	Nanoseconds time = end;
	bool contiguous = placement.append && !placement.restarted;
	if (!contiguous) {
		// After a restart the packet is appended to the empty buffer, so it plays without
		// the offset.
		placedOffset_ = placement.append ? Nanoseconds{0} : packet.syncOffset;
		const Nanoseconds placed = saturatingAdd(onClock(placement.position, packet.arrival), placedOffset_);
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
	lastEnd_ = audioEnd();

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

AudioClock::Placement AudioClock::followTimestamps(const CapturedAudio &packet, bool first) noexcept
{
	const auto arrival = static_cast<uint64_t>(packet.arrival.count());
	const bool usesObsClock = distance(packet.rawTime, arrival) < kJump;
	const bool jumped = expectedRaw_ != 0 && !usesObsClock && distance(expectedRaw_, packet.rawTime) > kJump;
	const bool restarted = jumped && startsBuffer(packet, packet.arrival);
	const bool snaps = expectedRaw_ != 0 && distance(expectedRaw_, packet.rawTime) < kSnap;
	const uint64_t snapped = snaps ? expectedRaw_ : packet.rawTime;
	// At the maximum audio buffering libobs can drop the audio of a source and take its
	// correction again, as on the first packet. A jump always has it taken again.
	const bool fresh = first || (!usesObsClock && !restarted &&
				     startsBuffer(packet, saturatingAdd(packet.arrival, packet.syncOffset)) &&
				     (jumped || !keepsCorrection(packet, snapped + adjust_)));
	if (usesObsClock) {
		adjust_ = 0;
	} else if (fresh) {
		adjust_ = arrival - packet.rawTime;
	}

	Placement placement;
	uint64_t raw = packet.rawTime;
	if (expectedRaw_ != 0 && !fresh) {
		if (jumped) {
			// libobs empties the source's buffer and starts it again at the clock.
			adjust_ = arrival - raw;
			expectedPlace_ = arrival;
			placement.restarted = true;
		} else {
			raw = snapped;
		}
	}
	// The sum of rounded lengths drifts from the samples, but the program has the same
	// drift in where it expects the next packet.
	expectedRaw_ = raw + static_cast<uint64_t>(framesToTime(packet.frames, packet.format.sampleRate).count());

	placement.position = raw + adjust_;
	if (expectedPlace_ != 0) {
		const uint64_t off = distance(expectedPlace_, placement.position);
		placement.append = off < kSnap;
		if (off > kJump) {
			adjust_ = arrival - packet.rawTime;
			placement.position = arrival;
		}
	}

	// A new offset moves contiguous audio only if there was one before: set from zero, it
	// waits for the next packet that is placed instead of appended.
	if (packet.syncOffset != lastOffset_ && lastOffset_ != Nanoseconds{0}) {
		placement.append = false;
	}
	lastOffset_ = packet.syncOffset;

	expectedPlace_ = expectedRaw_ + adjust_;
	return placement;
}

// Corrects where the packet goes with what the audio thread did to the buffer meanwhile.
void AudioClock::followBuffer(const CapturedAudio &packet, bool first, Placement &placement) noexcept
{
	// The packet after a jump is appended to the emptied buffer, without the offset.
	const bool appended = placement.restarted && placement.append;
	const auto offset = appended ? uint64_t{0} : static_cast<uint64_t>(packet.syncOffset.count());
	const Nanoseconds place = onClock(placement.position + offset, packet.arrival);
	const bool starts = startsBuffer(packet, place);
	if (starts) {
		const auto error = static_cast<uint64_t>(saturatingSub(packet.bufferStart, place).count());
		placement.position += error;
		placement.append = appended;
		adjust_ += error;
		expectedPlace_ += error;
	} else if (!placement.restarted) {
		followUnderruns(packet);
	}
	if ((starts && !appended) || (first && packet.bufferStart <= Nanoseconds{0})) {
		// libobs expects the packet after one placed at the start of the buffer where that
		// one starts, offset included. With an offset over 2 s the next packet then looks
		// like a jump and lands at its arrival.
		expectedPlace_ = placement.position + offset;
	}
	if (packet.bufferStart > Nanoseconds{0}) {
		bufferStart_ = packet.bufferStart;
	}
}

// Whether the start of the buffer is closer to where the correction there was puts the packet,
// at this position, than to where one taken from its arrival would.
bool AudioClock::keepsCorrection(const CapturedAudio &packet, uint64_t position) const noexcept
{
	const Nanoseconds kept = onClock(position + static_cast<uint64_t>(packet.syncOffset.count()), packet.arrival);
	const Nanoseconds taken = saturatingAdd(packet.arrival, packet.syncOffset);
	return std::chrono::abs(saturatingSub(packet.bufferStart, kept)) <
	       std::chrono::abs(saturatingSub(packet.bufferStart, taken));
}

// Whether the buffer starts with this packet, which would be placed there, and not where the
// audio thread left it at the end of a tick.
bool AudioClock::startsBuffer(const CapturedAudio &packet, Nanoseconds place) const noexcept
{
	const Nanoseconds start = packet.bufferStart;
	if (start <= Nanoseconds{0} || start == bufferStart_) {
		return false;
	}
	if (start == place) {
		return true;
	}
	const Nanoseconds off = std::chrono::abs(saturatingSub(start, place));
	if (bufferStart_ != Nanoseconds{0} && start > bufferStart_) {
		const uint32_t rate = packet.format.sampleRate;
		const bool close = off <= kReadSlack;
		// Audio left in the buffer keeps it from starting again for three ticks. One that
		// ran out to the sample has none left, and libobs never starts it again: its start
		// goes on with the ticks for as long as the source is silent.
		const bool soon = start <= saturatingAdd(audioEnd(), 3 * framesToTime(kTickFrames, rate));
		if (tickEnd_ == Nanoseconds{0}) {
			if (soon) {
				return false;
			}
		} else if ((soon || !close) && wholeTicksApart(start, tickEnd_, rate)) {
			return false;
		}
	}
	return off <= kPlaceSlack;
}

// A tick that finds too little in the buffer leaves it there and moves its start to the end of
// the tick, so what the buffer has, and what is appended to it, plays later by as much.
void AudioClock::followUnderruns(const CapturedAudio &packet) noexcept
{
	if (bufferStart_ == Nanoseconds{0} || packet.bufferStart <= bufferStart_) {
		return;
	}
	tickEnd_ = packet.bufferStart;
	// A buffer that ran out to the sample is not short, whatever the rounding says.
	const Nanoseconds halfSample = framesToTime(1, packet.format.sampleRate) / 2;
	const Nanoseconds late = saturatingSub(packet.bufferStart, saturatingAdd(audioEnd(), halfSample));
	if (late <= Nanoseconds{0}) {
		return;
	}
	const Nanoseconds tick = framesToTime(kTickFrames, packet.format.sampleRate);
	const Nanoseconds ticks = saturatingAdd((late - Nanoseconds{1}) / tick * tick, tick);
	// A buffer that started inside its first tick moves by the rest of it.
	start_ = saturatingAdd(audioEnd(), std::min(ticks, packet.bufferStart - bufferStart_));
	frames_ = 0;
	apart_ = true;
}

// Where the audio so far ends, at the rate it had, and so where more of it is appended.
Nanoseconds AudioClock::audioEnd() const noexcept
{
	return saturatingAdd(start_, framesToTime(frames_, format_.sampleRate));
}

} // namespace tapeloop
