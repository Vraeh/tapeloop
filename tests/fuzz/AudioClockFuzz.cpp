// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioClock.hpp"

#include "FuzzInput.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

using tapeloop::AudioClock;
using tapeloop::AudioFormat;
using tapeloop::CapturedAudio;
using tapeloop::framesToTime;
using tapeloop::Nanoseconds;
using tapeloop::saturatingAdd;
using tapeloop::TimedAudio;
using tapeloop::fuzz::FuzzInput;
using tapeloop::fuzz::require;

namespace {

__extension__ typedef __int128 Int128;

constexpr Int128 kLastTime = std::numeric_limits<int64_t>::max();
constexpr Int128 kFirstTime = std::numeric_limits<int64_t>::min();
constexpr Int128 kJump = 2'000'000'000;
constexpr Int128 kSnap = 70'000'000;
// Audio can be a sample off, which at the lowest rates is more than kSnap.
constexpr uint32_t kLowestRate = 8000;

Int128 inRange(Int128 time)
{
	return std::clamp(time, kFirstTime, kLastTime);
}

Int128 duration(Int128 frames, uint32_t sampleRate)
{
	return std::min(frames * 1'000'000'000 / sampleRate, kLastTime);
}

bool readable(const CapturedAudio &packet)
{
	constexpr std::array<uint32_t, 7> kLayouts{1, 2, 3, 4, 5, 6, 8};
	const AudioFormat &format = packet.format;
	return format.sampleRate > 0 && format.sampleRate <= uint32_t{std::numeric_limits<int32_t>::max()} &&
	       std::find(kLayouts.begin(), kLayouts.end(), format.layout) != kLayouts.end() &&
	       format.channels == format.layout && packet.arrival.count() >= 0;
}

bool onObsClock(const CapturedAudio &packet)
{
	const Int128 delay = Int128{packet.arrival.count()} - Int128{packet.rawTime};
	return delay > -kJump && delay < kJump;
}

Int128 distance(Int128 a, Int128 b)
{
	return a < b ? b - a : a - b;
}

// How far the packet is stamped from where the one before it ended, or nothing next to the
// ends of the source's clock, where a small step can wrap around.
std::optional<Int128> stepOf(const CapturedAudio &last, const CapturedAudio &packet)
{
	constexpr Int128 kLastRaw = std::numeric_limits<uint64_t>::max();
	const Int128 expected = Int128{last.rawTime} + duration(last.frames, last.format.sampleRate);
	const Int128 raw = packet.rawTime;
	if (std::min(expected, raw) < kJump || std::max(expected, raw) > kLastRaw - kJump) {
		return std::nullopt;
	}
	return distance(raw, expected);
}

bool same(const TimedAudio &a, const TimedAudio &b)
{
	return a.time == b.time && a.frames == b.frames && a.rawTime == b.rawTime && a.syncOffset == b.syncOffset &&
	       a.run == b.run && a.discontinuity == b.discontinuity;
}

AudioFormat readFormat(FuzzInput &input)
{
	constexpr std::array<AudioFormat, 5> kFormats{
		{{48000, 2, 2}, {44100, 2, 2}, {48000, 1, 1}, {48000, 6, 6}, {48000, 8, 8}}};
	const size_t choice = input.byte() % (kFormats.size() + 1);
	if (choice < kFormats.size()) {
		return kFormats[choice];
	}
	AudioFormat format;
	format.sampleRate = static_cast<uint32_t>(input.i32());
	format.channels = input.byte() % 10;
	format.layout = input.flag() ? format.channels : input.byte() % 10;
	return format;
}

Nanoseconds readBufferStart(FuzzInput &input, const CapturedAudio &packet)
{
	switch (input.byte() % 4) {
	case 0:
		return Nanoseconds{0};
	case 1:
		return Nanoseconds{input.i64()};
	case 2: {
		// Around where the packet would start it, up to 3 ms either way.
		const auto off = static_cast<int64_t>(input.below(6'000'001)) - 3'000'000;
		return saturatingAdd(saturatingAdd(packet.arrival, packet.syncOffset), Nanoseconds{off});
	}
	default: {
		const uint64_t ticks = input.below(8);
		return saturatingAdd(packet.bufferStart, framesToTime(ticks * 1024, packet.format.sampleRate));
	}
	}
}

// Follows the runs of a clock that never knows where the buffer starts, in 128 bits, so that
// nothing here can overflow.
class Model {
public:
	// A packet without frames gives nothing to check, but the audio after it can go on from
	// wherever it was placed.
	void skip(const CapturedAudio &packet)
	{
		if (packet.source != source_) {
			source_ = packet.source;
			last_.reset();
		}
		skipped_ = true;
		steady_ = 0;
		correction_.reset();
	}

	void check(const CapturedAudio &packet, const TimedAudio &timed)
	{
		require(timed.frames == packet.frames && timed.rawTime == packet.rawTime);
		const Int128 time = timed.time.count();
		if (packet.source != source_) {
			source_ = packet.source;
			last_.reset();
			skipped_ = false;
		}
		if (skipped_) {
			checkSkipped(packet, timed);
			steady_ = 0;
			second_ = false;
		} else if (!last_) {
			checkFirst(packet, timed);
			steady_ = 0;
			correction_.reset();
			second_ = true;
		} else {
			checkNext(packet, timed);
			checkCorrection(packet, timed);
			second_ = false;
		}
		skipped_ = false;

		if (timed.discontinuity) {
			start_ = time;
			frames_ = 0;
		}
		frames_ += packet.frames;
		last_ = packet;
		offset_ = timed.syncOffset;
		run_ = timed.run;
	}

private:
	// With nothing of the source before it, a packet plays when it is stamped if that is on
	// the OBS clock, and when it arrived if not.
	void checkFirst(const CapturedAudio &packet, const TimedAudio &timed) const
	{
		const Int128 place = onObsClock(packet) ? Int128{packet.rawTime} : Int128{packet.arrival.count()};
		require(timed.discontinuity && timed.syncOffset == packet.syncOffset);
		require(timed.time.count() == inRange(inRange(place) + packet.syncOffset.count()));
		require(timed.run == (run_ ? *run_ + 1 : 0));
	}

	void checkSkipped(const CapturedAudio &packet, const TimedAudio &timed) const
	{
		if (!last_) {
			require(timed.discontinuity && timed.run == (run_ ? *run_ + 1 : 0));
			return;
		}
		const Int128 time = timed.time.count();
		const Int128 end = std::min(start_ + duration(frames_, last_->format.sampleRate), kLastTime);
		const bool newRun = packet.format != last_->format || time < end;
		require(timed.discontinuity || time == end);
		require(timed.run == *run_ + (newRun ? 1 : 0));
		require(timed.discontinuity || !newRun);
	}

	void checkNext(const CapturedAudio &packet, const TimedAudio &timed)
	{
		const Int128 time = timed.time.count();
		const Int128 end = std::min(start_ + duration(frames_, last_->format.sampleRate), kLastTime);
		const bool newFormat = packet.format != last_->format;

		// Audio that goes on touches what came before it, and only a new format or a step
		// back starts a run.
		require(timed.discontinuity || time == end);
		require(timed.run == *run_ + (newFormat || time < end ? 1 : 0));
		require(timed.discontinuity || timed.run == *run_);

		require(timed.syncOffset == packet.syncOffset || timed.syncOffset == Nanoseconds{0} ||
			(time == end && timed.syncOffset == offset_));
		const bool newOffset = packet.syncOffset != last_->syncOffset;
		if (onObsClock(packet)) {
			if (time != end) {
				require(timed.syncOffset == packet.syncOffset);
				const Int128 arrival = packet.arrival.count();
				const Int128 offset = packet.syncOffset.count();
				require(time >= inRange(inRange(arrival - kJump - kSnap) + offset));
				require(time <= inRange(inRange(arrival + kJump + kSnap) + offset));
			}
			// An offset set from zero may wait, but not one that replaces another.
			if (newOffset && last_->syncOffset != Nanoseconds{0}) {
				require(timed.syncOffset == packet.syncOffset);
			}
		}

		// A source that stamps each packet where the last one ended can be moved to its
		// arrival by one packet and back by the next, and then plays on unbroken. Not in the
		// first 70 ms of the OBS clock, where the place libobs expects can wrap below zero.
		const Int128 length = duration(last_->frames, last_->format.sampleRate);
		const bool clear = onObsClock(packet) ? packet.arrival.count() >= kSnap
						      : stepOf(*last_, packet) && placeOf(timed);
		const bool steady = !newFormat && !newOffset && length > 0 && clear &&
				    onObsClock(packet) == onObsClock(*last_) &&
				    Int128{packet.rawTime} == Int128{last_->rawTime} + length;
		steady_ = steady ? std::min(steady_ + 1, 3) : 0;
		require(steady_ < 3 || !timed.discontinuity);
	}

	// Where a packet was put before its offset, or nothing next to the ends of the OBS clock,
	// where the place can have wrapped around or been cut, also if the audio then goes on
	// from less than a sample before the end.
	static std::optional<Int128> placeOf(const TimedAudio &timed)
	{
		const Int128 time = timed.time.count();
		const Int128 place = time - timed.syncOffset.count();
		if (time <= kFirstTime + kJump || time >= kLastTime - kJump || place < 2 * kJump ||
		    place >= kLastTime) {
			return std::nullopt;
		}
		return place;
	}

	// A source off the OBS clock keeps the difference between the two clocks until a jump
	// over two seconds, which starts it again at its arrival. The last stamp and the one
	// libobs expected can be up to 70 ms apart, and there the rules leave a margin.
	void checkCorrection(const CapturedAudio &packet, const TimedAudio &timed)
	{
		const std::optional<Int128> step = stepOf(*last_, packet);
		const std::optional<Int128> place = placeOf(timed);
		if (onObsClock(packet) || packet.format.sampleRate < kLowestRate || !step || !place) {
			correction_.reset();
			return;
		}
		const Int128 time = timed.time.count();
		const bool contiguous = time ==
					std::min(start_ + duration(frames_, last_->format.sampleRate), kLastTime);
		const bool newOffset = packet.syncOffset != last_->syncOffset;
		const bool restarted = *step > kJump + kSnap;
		if (restarted) {
			const bool moved = newOffset && last_->syncOffset != Nanoseconds{0};
			require(contiguous || *place == packet.arrival.count());
			require(timed.syncOffset == (moved ? packet.syncOffset : Nanoseconds{0}));
		}

		// The offset of the first packet can make the second one look like a jump.
		const bool canJump = *step >= kJump - kSnap || (second_ && last_->syncOffset != Nanoseconds{0});
		const Int128 correction = *place - Int128{packet.rawTime};
		// Audio that goes on is timed by its samples and not by its stamps, and a stamp up to
		// 70 ms off is not used even when a new offset moves the audio.
		const bool exact = !contiguous && !newOffset;
		if (correction_ && !canJump) {
			require(distance(correction, *correction_) <= (exact ? 0 : 2 * kSnap));
		}
		if (exact) {
			correction_ = correction;
		} else if (canJump) {
			correction_.reset();
		}
	}

	std::optional<uint64_t> source_;
	// The last packet with audio of that source, and the run it was given.
	std::optional<CapturedAudio> last_;
	std::optional<uint64_t> run_;
	bool skipped_ = false;
	bool second_ = false;
	Nanoseconds offset_{0};
	// What is added to the stamps of a source off the OBS clock, once a packet shows it.
	std::optional<Int128> correction_;
	Int128 start_ = 0;
	Int128 frames_ = 0;
	int steady_ = 0;
};

// What holds wherever the buffer is said to start: it can move the audio, but forward within
// a run, and only when it moves itself.
class BufferModel {
public:
	void skip(const CapturedAudio &packet)
	{
		follow(packet);
		skipped_ = true;
		steady_ = 0;
	}

	void check(const CapturedAudio &packet, const TimedAudio &timed)
	{
		follow(packet);
		require(timed.frames == packet.frames && timed.rawTime == packet.rawTime);
		const Int128 time = timed.time.count();
		if (last_) {
			const Int128 end = std::min(start_ + duration(frames_, last_->format.sampleRate), kLastTime);
			const bool newRun = packet.format != last_->format || time < end;
			require(timed.discontinuity || (time == end && !newRun));
			require(timed.run == *run_ + (newRun ? 1 : 0));
			require(skipped_ || timed.syncOffset == packet.syncOffset ||
				timed.syncOffset == Nanoseconds{0} || timed.syncOffset == offset_);
			checkSteady(packet, timed);
		} else {
			require(timed.discontinuity && timed.run == (run_ ? *run_ + 1 : 0));
		}
		skipped_ = false;

		if (timed.discontinuity) {
			start_ = time;
			frames_ = 0;
		}
		frames_ += packet.frames;
		last_ = packet;
		offset_ = timed.syncOffset;
		run_ = timed.run;
	}

private:
	void follow(const CapturedAudio &packet)
	{
		if (packet.source != source_) {
			source_ = packet.source;
			last_.reset();
			skipped_ = false;
			steady_ = 0;
		}
	}

	// A source on the OBS clock that stamps each packet where the last one ended plays on
	// unbroken while its buffer stays where it was.
	void checkSteady(const CapturedAudio &packet, const TimedAudio &timed)
	{
		const Int128 length = duration(last_->frames, last_->format.sampleRate);
		const bool steady = !skipped_ && packet.format == last_->format &&
				    packet.syncOffset == last_->syncOffset &&
				    packet.bufferStart == last_->bufferStart && length > 0 && onObsClock(packet) &&
				    onObsClock(*last_) && packet.arrival.count() >= kSnap &&
				    Int128{packet.rawTime} == Int128{last_->rawTime} + length;
		steady_ = steady ? std::min(steady_ + 1, 3) : 0;
		require(steady_ < 3 || !timed.discontinuity);
	}

	std::optional<uint64_t> source_;
	std::optional<CapturedAudio> last_;
	std::optional<uint64_t> run_;
	bool skipped_ = false;
	Nanoseconds offset_{0};
	Int128 start_ = 0;
	Int128 frames_ = 0;
	int steady_ = 0;
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	FuzzInput input(data, size);

	CapturedAudio packet;
	packet.format = {48000, 2, 2};
	packet.frames = 480;
	packet.arrival = Nanoseconds{input.i64()};
	packet.rawTime = input.flag() ? input.u64() : static_cast<uint64_t>(packet.arrival.count());

	AudioClock clock;
	// Gets only the packets that can be read, and nothing for a start of the buffer that is
	// not known, to show that the others change nothing.
	AudioClock undisturbed;
	// Never gets the start of the buffer.
	AudioClock blind;
	Model model;
	BufferModel bufferModel;
	bool bufferKnown = false;
	while (!input.empty()) {
		uint64_t count = 1;
		switch (input.byte() % 9) {
		case 0:
			count += input.byte() % 64;
			break;
		case 1:
			// Up to 100 ms either way, around the 70 ms libobs smooths over.
			packet.rawTime += input.below(200'000'001) - 100'000'000;
			break;
		case 2:
			packet.rawTime = input.flag() ? input.u64() : static_cast<uint64_t>(packet.arrival.count());
			break;
		case 3:
			if (input.flag()) {
				packet.arrival = Nanoseconds{input.i64()};
			} else {
				// Time without packets, up to 3 s.
				const uint64_t pause = input.below(3'000'000'000);
				packet.arrival =
					saturatingAdd(packet.arrival, Nanoseconds{static_cast<int64_t>(pause)});
				packet.rawTime += input.flag() ? pause : 0;
			}
			break;
		case 4:
			// The offsets OBS's own dialog allows, or any.
			packet.syncOffset = Nanoseconds{
				input.flag() ? input.i64()
					     : static_cast<int64_t>(input.below(20'950'000'001)) - 950'000'000};
			break;
		case 5:
			packet.format = readFormat(input);
			break;
		case 6:
			packet.frames = input.flag() ? static_cast<uint32_t>(input.i32())
						     : static_cast<uint32_t>(input.below(4096));
			break;
		case 7:
			packet.source = input.byte();
			break;
		default:
			packet.bufferStart = readBufferStart(input, packet);
			break;
		}

		for (; count > 0; --count) {
			const std::optional<TimedAudio> timed = clock.place(packet);
			require(timed.has_value() == (readable(packet) && packet.frames > 0));
			if (!readable(packet)) {
				break;
			}
			CapturedAudio plain = packet;
			plain.bufferStart = std::max(packet.bufferStart, Nanoseconds{0});
			const std::optional<TimedAudio> expected = undisturbed.place(plain);
			plain.bufferStart = Nanoseconds{0};
			const std::optional<TimedAudio> unseen = blind.place(plain);
			require(expected.has_value() == timed.has_value() && unseen.has_value() == timed.has_value());
			bufferKnown = bufferKnown || packet.bufferStart > Nanoseconds{0};
			if (!timed) {
				model.skip(packet);
				bufferModel.skip(packet);
				break;
			}
			require(same(*timed, *expected));
			require(bufferKnown || same(*timed, *unseen));
			model.check(packet, *unseen);
			bufferModel.check(packet, *timed);

			const Nanoseconds length = framesToTime(packet.frames, packet.format.sampleRate);
			packet.rawTime += static_cast<uint64_t>(length.count());
			packet.arrival = saturatingAdd(packet.arrival, length);
		}
	}
	return 0;
}
