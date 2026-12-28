// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "core/AacConfig.hpp"
#include "core/AudioEncoder.hpp"
#include "core/AudioRing.hpp"
#include "core/AudioRun.hpp"
#include "core/CapturedAudio.hpp"
#include "core/MediaTime.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace tapeloop::test {

// Which samples a packet of the FakeAudioEncoder holds, counted from the first one heard in
// its run, and which run that is.
struct HeldSamples {
	int64_t first = 0;
	int64_t count = 0;
	Nanoseconds runStart{0};

	bool operator==(const HeldSamples &) const = default;
};

// Gives out packets the way FFmpeg's AAC encoder does: 1024 samples each, a priming packet
// before the first sample, each packet once the samples of two more are in, and a last one
// with the samples that are left. It only counts the samples it gets. The bytes of a packet
// say which ones it holds, so a reader can check them against its time.
class FakeAudioEncoder final : public AudioEncoder {
public:
	static constexpr int64_t kPacketSamples = 1024;

	// Of the packets of the runs started from now on. Those of a stereo run at 192 kbps
	// and 48 kHz have about as many bytes as this.
	size_t packetSize = 512;

	// Gives the runs started from now on the configuration a real encoder gives, for a
	// format AAC has.
	bool realConfig = false;

	// The configuration of a run in this format, another one for each.
	static std::vector<uint8_t> configFor(const AudioFormat &format)
	{
		return {static_cast<uint8_t>(format.layout), static_cast<uint8_t>(format.sampleRate & 0xff),
			static_cast<uint8_t>((format.sampleRate >> 8) & 0xff),
			static_cast<uint8_t>((format.sampleRate >> 16) & 0xff)};
	}

	// Empty when these are not the bytes of a packet, whole and as they were made.
	static std::optional<HeldSamples> heldSamples(std::span<const uint8_t> data)
	{
		HeldSamples held;
		if (data.size() < sizeof(held)) {
			return std::nullopt;
		}
		std::memcpy(&held, data.data(), sizeof(held));
		for (size_t i = sizeof(held); i < data.size(); ++i) {
			if (data[i] != filling(held, i)) {
				return std::nullopt;
			}
		}
		return held;
	}

	AudioEncodeStatus start(const AudioFormat &format, Nanoseconds time) noexcept override
	{
		run_.reset();
		if (!format.valid()) {
			return AudioEncodeStatus::Unsupported;
		}
		try {
			data_.resize(std::max(packetSize, sizeof(HeldSamples)));
			std::vector<uint8_t> config = configFor(format);
			if (realConfig) {
				const auto real = aacLcConfig(format).value();
				config.assign(real.begin(), real.end());
			}
			run_ = std::make_shared<const AudioRun>(
				AudioRun{AudioCodec::AacLc, format, std::move(config), time});
		} catch (const std::bad_alloc &) {
			return AudioEncodeStatus::OutOfMemory;
		}
		taken_ = 0;
		next_ = -kPacketSamples;
		return AudioEncodeStatus::Ok;
	}

	std::shared_ptr<const AudioRun> run() const noexcept override { return run_; }

	AudioEncodeStatus encode(std::span<const float *const> planes, uint32_t frames,
				 AudioPacketSink &sink) noexcept override
	{
		if (!run_ || planes.size() != run_->format.channels) {
			run_.reset();
			return AudioEncodeStatus::Failed;
		}
		taken_ += frames;
		while (next_ + 3 * kPacketSamples <= taken_) {
			giveOut(sink);
		}
		return AudioEncodeStatus::Ok;
	}

	AudioEncodeStatus finish(AudioPacketSink &sink) noexcept override
	{
		if (!run_) {
			return AudioEncodeStatus::Failed;
		}
		while (taken_ > 0 && next_ < taken_) {
			giveOut(sink);
		}
		run_.reset();
		return AudioEncodeStatus::Ok;
	}

private:
	static uint8_t filling(const HeldSamples &held, size_t offset)
	{
		const int64_t packet = held.first / kPacketSamples;
		return static_cast<uint8_t>((static_cast<uint64_t>(packet) * 131 + offset * 7) & 0xff);
	}

	void giveOut(AudioPacketSink &sink) noexcept
	{
		const HeldSamples held{next_, std::min(kPacketSamples, taken_ - next_), run_->start};
		std::memcpy(data_.data(), &held, sizeof(held));
		for (size_t i = sizeof(held); i < data_.size(); ++i) {
			data_[i] = filling(held, i);
		}
		sink.take({data_, run_->timeOf(next_), static_cast<uint32_t>(held.count), next_ < 0});
		next_ += held.count;
	}

	std::shared_ptr<const AudioRun> run_;
	// The samples the run got, and the first one of the next packet.
	int64_t taken_ = 0;
	int64_t next_ = 0;
	std::vector<uint8_t> data_;
};

// Keeps a copy of every packet it gets.
class CollectedAudio final : public AudioPacketSink {
public:
	struct Packet {
		std::vector<uint8_t> data;
		Nanoseconds time{0};
		uint32_t samples = 0;
		bool preroll = false;

		bool operator==(const Packet &) const = default;
	};

	void take(const EncodedAudioPacket &packet) noexcept override
	{
		packets.push_back(
			{{packet.data.begin(), packet.data.end()}, packet.time, packet.samples, packet.preroll});
	}

	std::vector<Packet> packets;
};

// Puts every packet of an encoder in a ring that has the memory for them, and counts those
// the ring does not keep.
class RingSink final : public AudioPacketSink {
public:
	explicit RingSink(AudioRing &ring) : ring_(ring) {}

	void take(const EncodedAudioPacket &packet) noexcept override
	{
		if (!ring_.push(packet)) {
			++refused;
		}
	}

	size_t refused = 0;

private:
	AudioRing &ring_;
};

// Gives the encoder this many frames of silence for its open run, in one call.
inline AudioEncodeStatus encodeSilence(AudioEncoder &encoder, uint32_t frames, AudioPacketSink &sink)
{
	const std::shared_ptr<const AudioRun> run = encoder.run();
	const std::vector<float> silence(frames);
	const std::vector<const float *> planes(run ? run->format.channels : 0, silence.data());
	return encoder.encode(planes, frames, sink);
}

} // namespace tapeloop::test
