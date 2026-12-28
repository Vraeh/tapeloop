// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/ExportAudio.hpp"

#include "core/AacConfig.hpp"
#include "core/BufferSettings.hpp"

#include <algorithm>
#include <utility>

namespace tapeloop {

namespace {

constexpr int64_t kPacketSamples = 1024;

// Times are rounded, so two packets of a run can be this much nearer to each other, or
// further, than what is between them.
constexpr int64_t kRounding = 1;

// No replay is this long, but a manifest can say anything. What is missing after this much is
// left out, and the container makes the packet before it last longer.
constexpr Nanoseconds kMaxSilence = 2 * kMaxBufferLength;

int64_t floorDiv(int64_t value, int64_t divisor) noexcept
{
	return value / divisor - (value % divisor < 0 ? 1 : 0);
}

// The last place that is a packet or more before a sample, whole packets away from another.
int64_t placeBefore(int64_t sample, int64_t other) noexcept
{
	return kPacketSamples * floorDiv(sample - kPacketSamples - other, kPacketSamples) + other;
}

int32_t rateOf(const AudioFormat &format) noexcept
{
	return static_cast<int32_t>(format.sampleRate);
}

} // namespace

ExportAudio::ExportAudio(const AudioFormat &format, Nanoseconds firstPicture, Nanoseconds start, AudioSlice lead)
	: format_(format),
	  firstPicture_(firstPicture),
	  start_(start),
	  lead_(std::move(lead)),
	  silence_(silentAacPacket(format)),
	  silenceLeft_(rescale(kMaxSilence.count(), kNanosecondTimebase, {1, rateOf(format)}) / kPacketSamples),
	  next_(-kPacketSamples)
{
}

std::span<const ExportAudio::Packet> ExportAudio::add(AudioSlice slice, Nanoseconds end)
{
	packets_.clear();
	slice_ = std::move(slice);
	for (const EncodedAudioPacket &packet : slice_.packets) {
		const int64_t sample = sampleAt(packet.time);
		// Two slices that follow each other share the packets around the time between them.
		if (sample <= last_) {
			continue;
		}
		if (!started_) {
			startTrack(sample);
		}
		place(packet, sample);
		last_ = sample;
	}
	// What is heard next can start a packet before `end`, and the one it is decoded after,
	// another one before.
	addSilence(floorDiv(sampleAt(end) - next_, kPacketSamples) - 2);
	return packets_;
}

std::span<const ExportAudio::Packet> ExportAudio::finish(Nanoseconds end)
{
	packets_.clear();
	addSilence(floorDiv(sampleAt(end) - next_ + kPacketSamples - 1, kPacketSamples));
	return packets_;
}

int64_t ExportAudio::sampleAt(Nanoseconds time) const noexcept
{
	return rescale(saturatingSub(time, start_).count(), kNanosecondTimebase, {1, rateOf(format_)});
}

void ExportAudio::startTrack(int64_t sample)
{
	started_ = true;
	const int64_t first = placeBefore(0, sample);
	next_ = placeBefore(sampleAt(firstPicture_), sample);
	for (const EncodedAudioPacket &packet : lead_.packets) {
		const int64_t time = sampleAt(packet.time);
		// What is heard from the start on has the places from `first` on.
		if (first - time <= kPacketSamples / 2 + kRounding) {
			break;
		}
		place(packet, time);
	}
	addSilence((first - next_) / kPacketSamples);
}

void ExportAudio::place(const EncodedAudioPacket &packet, int64_t sample)
{
	const int64_t late = sample - next_;
	if (late < -kPacketSamples / 2 - kRounding) {
		return;
	}
	if (late > kPacketSamples / 2 + kRounding) {
		addSilence(floorDiv(late + kPacketSamples / 2, kPacketSamples));
	}
	packets_.push_back({packet.data, next_});
	next_ += kPacketSamples;
}

void ExportAudio::addSilence(int64_t packets)
{
	if (packets <= 0) {
		return;
	}
	if (!started_) {
		startTrack(next_);
	}
	const int64_t filled = std::min(packets, silenceLeft_);
	for (int64_t i = 0; i < filled; ++i) {
		packets_.push_back({silence_, next_ + i * kPacketSamples});
	}
	silenceLeft_ -= filled;
	next_ += packets * kPacketSamples;
}

} // namespace tapeloop
