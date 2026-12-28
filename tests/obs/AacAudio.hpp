// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#pragma once

#include "FakeAudioEncoder.hpp"

#include "core/AudioDecoder.hpp"
#include "core/AudioRing.hpp"
#include "core/AudioRun.hpp"
#include "core/AudioSlice.hpp"
#include "core/CapturedAudio.hpp"
#include "decode/AacDecoder.hpp"
#include "decode/AacEncoder.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numbers>
#include <utility>
#include <vector>

namespace tapeloop::test {

// Two weeks into the OBS clock, and no whole number of samples or milliseconds.
inline constexpr Nanoseconds kStart{1'209'600'123'456'789};

using Planes = std::vector<std::vector<float>>;

struct Encoded {
	std::shared_ptr<const AudioRun> run;
	std::vector<CollectedAudio::Packet> packets;
};

inline AudioEncodeStatus encodePart(AudioEncoder &encoder, const Planes &audio, size_t first, size_t frames,
				    AudioPacketSink &sink)
{
	std::vector<const float *> planes;
	for (const std::vector<float> &plane : audio) {
		planes.push_back(plane.data() + first);
	}
	return encoder.encode(planes, static_cast<uint32_t>(frames), sink);
}

// As the plugin gives the capture manager.
inline std::unique_ptr<AudioEncoder> makeAacEncoder()
{
	return std::make_unique<decode::AacEncoder>();
}

// In calls of 10 ms, which do not line up with the packets.
inline Encoded encodeRun(AudioEncoder &encoder, const AudioFormat &format, const Planes &audio,
			 Nanoseconds start = kStart)
{
	CollectedAudio collected;
	REQUIRE(encoder.start(format, start) == AudioEncodeStatus::Ok);
	Encoded encoded{encoder.run(), {}};
	const size_t frames = audio.front().size();
	const size_t call = format.sampleRate / 100;
	for (size_t at = 0; at < frames; at += call) {
		REQUIRE(encodePart(encoder, audio, at, std::min(call, frames - at), collected) ==
			AudioEncodeStatus::Ok);
	}
	REQUIRE(encoder.finish(collected) == AudioEncodeStatus::Ok);
	encoded.packets = std::move(collected.packets);
	return encoded;
}

inline Encoded encodeRun(const AudioFormat &format, const Planes &audio, Nanoseconds start = kStart)
{
	decode::AacEncoder encoder;
	return encodeRun(encoder, format, audio, start);
}

inline void pushRun(AudioRing &ring, const Encoded &encoded)
{
	ring.startRun(encoded.run);
	for (const CollectedAudio::Packet &packet : encoded.packets) {
		REQUIRE(ring.push({packet.data, packet.time, packet.samples, packet.preroll}));
	}
}

inline AudioSlice sliceOf(const AudioRing &ring, Nanoseconds from = Nanoseconds::min(),
			  Nanoseconds to = Nanoseconds::max())
{
	return sliceAudio(ring.clip(from, to), from, to);
}

inline AudioSlice sliceOf(const Encoded &encoded)
{
	AudioRing ring;
	pushRun(ring, encoded);
	return sliceOf(ring);
}

struct DecodedPart {
	Nanoseconds time{0};
	uint32_t frames = 0;
	AudioFormat format;

	bool operator==(const DecodedPart &) const = default;
};

struct DecodedSamples {
	std::vector<DecodedPart> parts;
	Planes planes;

	bool operator==(const DecodedSamples &) const = default;
};

class CollectedSamples final : public DecodedAudioSink {
public:
	void take(const DecodedAudio &audio) noexcept override
	{
		all.parts.push_back({audio.time, audio.frames, audio.format});
		all.planes.resize(audio.planes.size());
		for (size_t i = 0; i < audio.planes.size(); ++i) {
			all.planes[i].insert(all.planes[i].end(), audio.planes[i], audio.planes[i] + audio.frames);
		}
	}

	DecodedSamples all;
};

inline DecodedSamples decodeSlice(const AudioSlice &slice)
{
	decode::AacDecoder decoder;
	CollectedSamples collected;
	REQUIRE(decoder.decode(slice, collected) == AudioDecodeStatus::Ok);
	return std::move(collected.all);
}

inline std::vector<float> tone(double frequency, double amplitude, uint32_t sampleRate, size_t frames)
{
	std::vector<float> samples(frames);
	for (size_t i = 0; i < frames; ++i) {
		samples[i] = static_cast<float>(
			amplitude * std::sin(2.0 * std::numbers::pi * frequency * static_cast<double>(i) / sampleRate));
	}
	return samples;
}

inline Planes silence(uint32_t channels, size_t frames)
{
	return Planes(channels, std::vector<float>(frames));
}

// Tones that come and go slowly enough for the encoder to put no noise in their place.
inline Planes softTones(uint32_t channels, uint32_t sampleRate, size_t frames)
{
	Planes planes;
	for (uint32_t i = 0; i < channels; ++i) {
		std::vector<float> plane = tone(440.0 + 110.0 * i, 0.2, sampleRate, frames);
		for (size_t j = 0; j < frames; ++j) {
			const double turn = static_cast<double>(j) / static_cast<double>(frames);
			plane[j] *= static_cast<float>(0.5 - 0.5 * std::cos(2.0 * std::numbers::pi * turn));
		}
		planes.push_back(std::move(plane));
	}
	return planes;
}

// Tones and noise, to keep the encoder busy.
inline Planes program(uint32_t channels, uint32_t sampleRate, size_t frames)
{
	Planes planes;
	uint32_t state = 1;
	for (uint32_t i = 0; i < channels; ++i) {
		std::vector<float> plane = tone(200.0 + 170.0 * i, 0.3, sampleRate, frames);
		for (float &sample : plane) {
			state = state * 1'664'525 + 1'013'904'223;
			sample += 0.1f * (static_cast<float>(state >> 16) / 32768.0f - 1.0f);
		}
		planes.push_back(std::move(plane));
	}
	return planes;
}

} // namespace tapeloop::test
