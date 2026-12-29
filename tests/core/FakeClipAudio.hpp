// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AudioDecoder.hpp"
#include "core/AudioRing.hpp"
#include "core/AudioRun.hpp"
#include "core/AudioSlice.hpp"
#include "core/AudioTimeline.hpp"
#include "core/AudioWindow.hpp"
#include "core/CapturedAudio.hpp"
#include "core/GopSource.hpp"
#include "core/MediaTime.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <vector>

namespace tapeloop::test {

// So many channels that a sample can say what it is.
inline constexpr AudioFormat kQuad{48'000, 4, 4};

// The time of a frame of a clip that starts at zero.
inline Nanoseconds quadTime(int64_t frame)
{
	return Nanoseconds{rescale(frame, {1, 48'000}, kNanosecondTimebase)};
}

// What a FakeAudioDecoder gives for each frame, by channel: a gain, the number of the frame and
// that of the run. All three are multiplied by the fades, so the last two are told by dividing.
struct Sound {
	// The numbers go in steps this small, since the window limits what is louder than 4.
	static constexpr float kStep = 0x1p-22f;

	float gain = 0.0f;
	// Rounded, and meaningless when the gain is almost nothing.
	int64_t frame = 0;
	int64_t run = 0;

	static Sound of(float gain, float frame, float run)
	{
		if (gain < 1e-4f) {
			return {gain};
		}
		return {gain, static_cast<int64_t>(frame / (kStep * gain) + 0.5f) - 1,
			static_cast<int64_t>(run / (kStep * gain) + 0.5f) - 1};
	}
};

// Only goes on when it is told to.
struct FakeClock {
	static inline Nanoseconds now{0};
	static Nanoseconds read() noexcept { return now; }
};

// The audio of a clip, whose packets say which frames they hold, with parts of it that cannot
// be read. Every place is a frame of the clip at 48 kHz.
class FakeClipAudio final : public GopSource {
public:
	static constexpr int64_t kPacketFrames = 1024;

	struct Run {
		int64_t first = 0;
		int64_t last = 0;
		AudioFormat format;
		int64_t priming = 0;
		// Where the last packet that the next run leaves of it ends.
		int64_t kept = 0;
	};

	struct Fault {
		int64_t first = 0;
		int64_t last = 0;
		// Otherwise it is unavailable.
		bool damaged = false;
		// How many reads of it still fail, all of them if negative.
		int reads = -1;
	};

	struct Read {
		Nanoseconds from{0};
		Nanoseconds to{0};
	};

	explicit FakeClipAudio(Nanoseconds clipStart) : clipStart_(clipStart) {}

	// Later runs take the place of what is left of those before. The first packet has some
	// priming in it if `priming` is not a multiple of its length.
	void addRun(int64_t first, int64_t last, const AudioFormat &format = kQuad, int64_t priming = kPacketFrames)
	{
		const auto run = std::make_shared<const AudioRun>(AudioRun{AudioCodec::AacLc,
									   format,
									   {static_cast<uint8_t>(format.channels)},
									   clipStart_ + quadTime(first)});
		ring_.startRun(run);
		for (int64_t sample = -priming; sample < last - first; sample += kPacketFrames) {
			const int64_t samples = std::min(kPacketFrames, last - first - sample);
			const std::array<int64_t, 2> held{first + sample, static_cast<int64_t>(runs_.size())};
			std::array<uint8_t, sizeof(held)> data{};
			std::memcpy(data.data(), held.data(), data.size());
			static_cast<void>(ring_.push(
				{data, run->timeOf(sample), static_cast<uint32_t>(samples), sample + samples <= 0}));
		}
		if (!runs_.empty() && first < runs_.back().last) {
			Run &before = runs_.back();
			const int64_t start = before.first - before.priming;
			before.kept = std::min(before.last, start + (first - start + kPacketFrames - 1) /
									    kPacketFrames * kPacketFrames);
		}
		runs_.push_back({first, last, format, priming, last});
		blocks_ = ring_.clip(Nanoseconds::min(), Nanoseconds::max());
	}

	// The run heard at a frame, if any.
	std::optional<int64_t> runAt(int64_t frame) const
	{
		for (size_t i = runs_.size(); i-- > 0;) {
			if (runs_[i].first <= frame) {
				return frame < runs_[i].last ? std::optional{static_cast<int64_t>(i)} : std::nullopt;
			}
		}
		return std::nullopt;
	}

	// How far a frame is from the last one before a run starts or is no longer heard, or from the
	// first one after.
	int64_t distanceToEdge(int64_t frame) const
	{
		int64_t distance = std::numeric_limits<int64_t>::max();
		for (size_t i = 0; i < runs_.size(); ++i) {
			const int64_t heard = i + 1 < runs_.size() ? std::min(runs_[i].last, runs_[i + 1].first)
								   : runs_[i].last;
			for (const int64_t edge : {runs_[i].first, heard}) {
				distance = std::min(distance, frame < edge ? edge - 1 - frame : frame - edge);
			}
		}
		return distance;
	}

	// Whether a run has audio for a frame. One that another took the place of has it to the end
	// of the packet that it was in.
	bool holds(int64_t run, int64_t frame) const
	{
		if (run < 0 || run >= static_cast<int64_t>(runs_.size())) {
			return false;
		}
		const Run &held = runs_[static_cast<size_t>(run)];
		return held.format == kQuad && frame >= held.first && frame < held.kept;
	}

	const std::vector<Run> &runs() const { return runs_; }
	const std::vector<std::shared_ptr<const AudioBlock>> &blocks() const { return blocks_; }

	size_t gopCount() const noexcept override { return 0; }
	size_t packetCount(size_t) const noexcept override { return 0; }
	FrameLocation locate(Nanoseconds) const noexcept override { return {}; }
	std::vector<Nanoseconds> frameTimes() const override { return {}; }
	GopRead read(size_t) noexcept override { return {}; }

	AudioRead readAudio(Nanoseconds from, Nanoseconds to) noexcept override
	{
		reads.push_back({from, to});
		if (readTakes > Nanoseconds{0}) {
			FakeClock::now += readTakes;
		}
		std::vector<Fault *> damage;
		for (Fault &fault : faults) {
			if (fault.reads == 0 || clipStart_ + quadTime(fault.first) >= to ||
			    clipStart_ + quadTime(fault.last) <= from) {
				continue;
			}
			fault.reads -= fault.reads > 0 ? 1 : 0;
			if (!fault.damaged) {
				AudioRead read;
				read.unavailable = true;
				read.reason = "it is away";
				return read;
			}
			damage.push_back(&fault);
		}
		AudioRead read = tapeloop::readAudio(blocks_, from, to);
		if (damage.empty()) {
			return read;
		}
		std::ranges::sort(damage, {}, &Fault::first);
		std::vector<AudioSlice> parts;
		for (const Fault *fault : damage) {
			parts.push_back(sliceAudio(blocks_, from, std::min(to, clipStart_ + quadTime(fault->first))));
			from = std::max(from, clipStart_ + quadTime(fault->last));
		}
		parts.push_back(sliceAudio(blocks_, from, to));
		read.slice = joinSlices(parts);
		read.damaged = true;
		read.reason = "it is broken";
		return read;
	}

	std::vector<Fault> faults;
	std::vector<Read> reads;
	Nanoseconds readTakes{0};

private:
	Nanoseconds clipStart_;
	AudioRing ring_;
	std::vector<Run> runs_;
	std::vector<std::shared_ptr<const AudioBlock>> blocks_;
};

// Decodes the packets of a FakeClipAudio. Every channel past the third has the gain.
class FakeAudioDecoder final : public AudioDecoder {
public:
	struct Fault {
		// The packet that holds this frame fails.
		int64_t frame = 0;
		AudioDecodeStatus status = AudioDecodeStatus::InvalidData;
		// All the times if negative.
		int times = -1;
	};

	AudioDecodeStatus decode(const AudioSlice &slice, DecodedAudioSink &sink) noexcept override
	{
		++decodes;
		const size_t channels = slice.run()->format.channels;
		for (const EncodedAudioPacket &packet : slice.packets) {
			std::array<int64_t, 2> held{};
			std::memcpy(held.data(), packet.data.data(), sizeof(held));
			for (Fault &fault : faults) {
				if (fault.times != 0 && fault.frame >= held[0] &&
				    fault.frame < held[0] + packet.samples) {
					fault.times -= fault.times > 0 ? 1 : 0;
					return fault.status;
				}
			}
			if (packet.preroll) {
				continue;
			}
			for (uint32_t i = 0; i < packet.samples; ++i) {
				frames_[i] = Sound::kStep * static_cast<float>(held[0] + i + 1);
				runs_[i] = Sound::kStep * static_cast<float>(held[1] + 1);
			}
			std::vector<const float *> planes(channels, gains_.data());
			for (size_t channel = 1; channel < std::min(channels, size_t{3}); ++channel) {
				planes[channel] = channel == 1 ? frames_.data() : runs_.data();
			}
			sink.take({packet.time, packet.samples, slice.run()->format, planes});
		}
		return AudioDecodeStatus::Ok;
	}

	std::vector<Fault> faults;
	int decodes = 0;

private:
	std::vector<float> gains_ = std::vector<float>(FakeClipAudio::kPacketFrames, 1.0f);
	std::vector<float> frames_ = std::vector<float>(FakeClipAudio::kPacketFrames);
	std::vector<float> runs_ = std::vector<float>(FakeClipAudio::kPacketFrames);
};

// Passes on what a timeline reads of a window filled from a FakeClipAudio, and counts the frames
// that are neither what the clip has there nor silent, those that are silent for no reason, and
// the steps that would click. What is passed on for a mirrored tick is told by the frame of the clip
// that it should be.
class CheckedClipPcm final : public PcmProvider {
public:
	CheckedClipPcm(const FakeClipAudio &source, int64_t clipFrames) : source_(source), clipFrames_(clipFrames) {}

	// The one for the next tick. Null if it has nothing to play, and then the timeline fades out
	// by itself and starts anew.
	PcmProvider *through(AudioWindow::Reading &reading, bool reversed = false)
	{
		reading_ = &reading;
		if (!reading.pcm() || reversed != reversed_) {
			last_.reset();
		}
		reversed_ = reversed;
		return reading.pcm() ? this : nullptr;
	}

	// The audio of [first, last) can be silent, and up to a piece around it.
	void allowSilence(int64_t first, int64_t last) { silent_.push_back({first - kReach, last + kReach}); }

	// Audio can meet another at the frame without a fade.
	void allowCut(int64_t frame) { cuts_.insert(frame); }

	PcmFormat format() const noexcept override { return reading_->format(); }

	void read(int64_t first, size_t frames, float *const *planes) noexcept override
	{
		reading_->read(first, frames, planes);
		if (first != readEnd_) {
			last_.reset();
		}
		for (size_t i = 0; i < frames; ++i) {
			const int64_t place = first + static_cast<int64_t>(i);
			const int64_t frame = reversed_ ? clipFrames_ - 1 - place : place;
			const Sound sound = Sound::of(planes[0][i], planes[1][i], planes[2][i]);
			// The window can lack the clip's last frame, and the first in reverse, where the
			// timeline fades.
			if (std::max(frame, place) + 1 < clipFrames_) {
				wrong += right(frame, sound) ? 0 : 1;
				clicks += last_ && !cuts_.contains(frame) && !goesOn(*last_, sound) ? 1 : 0;
				last_ = sound;
			} else {
				last_.reset();
			}
			heard += sound.gain > 0.0f ? 1 : 0;
		}
		readEnd_ = first + static_cast<int64_t>(frames);
	}

	int64_t wrong = 0;
	int64_t clicks = 0;
	int64_t heard = 0;

private:
	static constexpr int64_t kFade = 480;
	// Of a piece of 0.2 s, a fade and the most packets that the tests need for one to be heard.
	static constexpr int64_t kReach = 9'600 + 480 + 5 * 1'024;
	// The most that a gain changes in a frame, where two fades meet, and what rounding adds.
	static constexpr float kStep = 0.007f;

	bool right(int64_t frame, const Sound &sound) const
	{
		if (sound.gain < kStep) {
			const std::optional<int64_t> run = source_.runAt(frame);
			return !run || source_.distanceToEdge(frame) <= kFade || mayBeSilent(frame);
		}
		return sound.gain <= 1.0f && std::abs(sound.frame - frame) <= 1 &&
		       (source_.holds(sound.run, frame) || source_.holds(sound.run, sound.frame));
	}

	bool mayBeSilent(int64_t frame) const
	{
		return std::ranges::any_of(silent_, [frame](const FrameRange &range) {
			return frame >= range.begin && frame < range.end;
		});
	}

	bool goesOn(const Sound &before, const Sound &after) const
	{
		if (std::abs(after.gain - before.gain) > kStep) {
			return false;
		}
		return after.gain < 2 * kStep || after.run == before.run ||
		       touch(std::min(before.run, after.run), std::max(before.run, after.run));
	}

	// Whether the window can take two runs for the same audio.
	bool touch(int64_t before, int64_t after) const
	{
		return after == before + 1 && std::abs(source_.runs()[static_cast<size_t>(before)].kept -
						       source_.runs()[static_cast<size_t>(after)].first) <= 2;
	}

	const FakeClipAudio &source_;
	const int64_t clipFrames_;
	AudioWindow::Reading *reading_ = nullptr;
	bool reversed_ = false;
	std::vector<FrameRange> silent_;
	std::set<int64_t> cuts_;
	std::optional<Sound> last_;
	int64_t readEnd_ = std::numeric_limits<int64_t>::min();
};

} // namespace tapeloop::test
