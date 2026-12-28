// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "AacAudio.hpp"
#include "AllocationCounter.hpp"

#include "core/AacConfig.hpp"
#include "core/AudioDecoder.hpp"
#include "core/AudioRing.hpp"
#include "core/AudioRun.hpp"
#include "core/AudioSlice.hpp"
#include "core/CapturedAudio.hpp"
#include "decode/AacDecoder.hpp"
#include "decode/AacEncoder.hpp"
#include "decode/FFmpegHeaders.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

extern "C" {
#include <libavutil/mem.h>
}

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::aacLcConfig;
using tapeloop::AudioCodec;
using tapeloop::AudioDecodeStatus;
using tapeloop::AudioFormat;
using tapeloop::AudioRing;
using tapeloop::AudioRun;
using tapeloop::AudioSlice;
using tapeloop::DecodedAudio;
using tapeloop::DecodedAudioSink;
using tapeloop::Nanoseconds;
using tapeloop::silentAacPacket;
using tapeloop::decode::AacDecoder;
using tapeloop::decode::AacEncoder;
using tapeloop::test::AllocationCounter;
using tapeloop::test::CollectedAudio;
using tapeloop::test::CollectedSamples;
using tapeloop::test::DecodedPart;
using tapeloop::test::DecodedSamples;
using tapeloop::test::decodeSlice;
using tapeloop::test::Encoded;
using tapeloop::test::encodeRun;
using tapeloop::test::kAllocationHooks;
using tapeloop::test::kStart;
using tapeloop::test::Planes;
using tapeloop::test::program;
using tapeloop::test::pushRun;
using tapeloop::test::silence;
using tapeloop::test::sliceOf;
using tapeloop::test::tone;

namespace {

constexpr AudioFormat kMono{48000, 1, 1};
constexpr AudioFormat kStereo{48000, 2, 2};
constexpr size_t kPacket = 1024;

// Tones that come and go slowly enough for the encoder to put no noise in their place.
Planes softTones(uint32_t channels, uint32_t sampleRate, size_t frames)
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

// Those parts of the samples of a run that a slice of it gave out too.
DecodedSamples sameParts(const DecodedSamples &whole, const DecodedSamples &of)
{
	DecodedSamples same;
	same.planes.resize(whole.planes.size());
	size_t at = 0;
	for (const DecodedPart &part : whole.parts) {
		if (std::ranges::find(of.parts, part) != of.parts.end()) {
			same.parts.push_back(part);
			for (size_t i = 0; i < whole.planes.size(); ++i) {
				const std::span samples = std::span(whole.planes[i]).subspan(at, part.frames);
				same.planes[i].insert(same.planes[i].end(), samples.begin(), samples.end());
			}
		}
		at += part.frames;
	}
	return same;
}

DecodedSamples joined(DecodedSamples first, const DecodedSamples &second)
{
	first.parts.insert(first.parts.end(), second.parts.begin(), second.parts.end());
	for (size_t i = 0; i < first.planes.size(); ++i) {
		first.planes[i].insert(first.planes[i].end(), second.planes[i].begin(), second.planes[i].end());
	}
	return first;
}

// The bits of a packet, most significant first.
class Bits {
public:
	Bits &put(uint32_t value, int count)
	{
		for (int i = count - 1; i >= 0; --i) {
			if (used_ % 8 == 0) {
				bytes_.push_back(0);
			}
			bytes_.back() |= static_cast<uint8_t>((value >> i & 1) << (7 - used_ % 8));
			++used_;
		}
		return *this;
	}
	Bits &align()
	{
		used_ = bytes_.size() * 8;
		return *this;
	}
	const std::vector<uint8_t> &bytes() const { return bytes_; }

private:
	std::vector<uint8_t> bytes_;
	size_t used_ = 0;
};

// The elements of a packet, by their id_syn_ele.
constexpr uint32_t kSingleChannel = 0;
constexpr uint32_t kChannelPair = 1;
constexpr uint32_t kProgramConfig = 5;
constexpr uint32_t kFill = 6;
constexpr uint32_t kEnd = 7;

// One channel of silence: a long window without a band.
Bits &putSilence(Bits &bits, uint32_t reserved = 0)
{
	return bits.put(0, 8).put(reserved, 1).put(0, 10).put(0, 3);
}

Bits &putSilentElement(Bits &bits, uint32_t element, uint32_t reserved = 0)
{
	bits.put(element, 3).put(0, 4);
	if (element == kSingleChannel) {
		return putSilence(bits, reserved);
	}
	bits.put(0, 1);
	putSilence(bits, reserved);
	return putSilence(bits);
}

// A packet of silence, of one element.
std::vector<uint8_t> silentPacket(uint32_t element, uint32_t reserved = 0)
{
	Bits bits;
	return putSilentElement(bits, element, reserved).put(kEnd, 3).bytes();
}

// A packet of silence after the header of an ADTS stream, which FFmpeg takes at the start of
// any packet, with this samplingFrequencyIndex.
Bits adtsPacket(uint32_t rateIndex, uint32_t channels)
{
	Bits bits;
	bits.put(0xfff, 12).put(1, 4).put(1, 2).put(rateIndex, 4).put(0, 1).put(channels, 3).put(0, 4);
	bits.put(200, 13).put(0x7ff, 11).put(0, 2);
	return putSilentElement(bits, channels == 1 ? kSingleChannel : kChannelPair);
}

// Ends the packet with something of SBR, which doubles the rate and the samples of what a
// decoder takes for that.
std::vector<uint8_t> withSbr(Bits bits)
{
	return bits.put(kFill, 3).put(4, 4).put(0xd, 4).put(0, 28).put(kEnd, 3).bytes();
}

// A pair of channels that says of itself that it is the only one of the program, in front of
// the listener or behind.
std::vector<uint8_t> packetWithLayout(bool behind)
{
	Bits bits;
	bits.put(kProgramConfig, 3).put(0, 4).put(1, 2).put(3, 4);
	bits.put(behind ? 0 : 1, 4).put(0, 4).put(behind ? 1 : 0, 4).put(0, 2).put(0, 3).put(0, 4).put(0, 3);
	bits.put(1, 1).put(0, 4).align().put(0, 8);
	return putSilentElement(bits, kChannelPair).put(kEnd, 3).bytes();
}

// A packet whose last channel has a filter of the noise shape that grows until its samples are
// no longer finite.
std::vector<uint8_t> overflowingPacket(uint32_t element)
{
	Bits bits;
	bits.put(element, 3).put(0, 4);
	if (element == kChannelPair) {
		putSilence(bits.put(0, 1));
	}
	// The loudest gain, and 40 bands of which only the first has anything.
	bits.put(255, 8).put(0, 1).put(0, 2).put(0, 1).put(40, 6).put(0, 1);
	bits.put(11, 4).put(1, 5).put(0, 4).put(31, 5).put(8, 5).put(0, 1).put(0, 1);
	// One filter over all of them, with 12 coefficients that make it unstable.
	bits.put(1, 1).put(1, 2).put(1, 1).put(49, 6).put(12, 5).put(0, 1).put(0, 1);
	for (int i = 0; i < 12; ++i) {
		bits.put(7, 4);
	}
	// The two largest numbers a line can have, twice.
	bits.put(0, 1).put(4, 5).put(0, 2);
	for (int i = 0; i < 2; ++i) {
		bits.put(0xff, 8).put(0, 1).put(4095, 12);
	}
	return bits.put(0, 4).put(kEnd, 3).bytes();
}

std::vector<uint8_t> twice(std::vector<uint8_t> packet)
{
	const std::vector<uint8_t> second = packet;
	packet.insert(packet.end(), second.begin(), second.end());
	return packet;
}

std::vector<uint8_t> padded(std::vector<uint8_t> packet, size_t size)
{
	packet.resize(size);
	return packet;
}

// A run of six packets with this one in place of the fourth.
Encoded runWith(const AudioFormat &format, const std::vector<uint8_t> &packet)
{
	Encoded encoded = encodeRun(format, silence(format.channels, 5 * kPacket));
	encoded.packets[3].data = packet;
	return encoded;
}

} // namespace

TEST_CASE("What is heard is decoded at its time and without the priming")
{
	const uint32_t layout = GENERATE(1u, 2u, 3u, 4u, 5u, 6u, 8u);
	const uint32_t sampleRate = GENERATE(44100u, 48000u);
	CAPTURE(layout, sampleRate);
	const AudioFormat format{sampleRate, layout, layout};
	const Planes audio = softTones(layout, sampleRate, 48'500);
	const DecodedSamples decoded = decodeSlice(sliceOf(encodeRun(format, audio)));

	REQUIRE(decoded.parts.size() == 48);
	size_t frames = 0;
	for (const DecodedPart &part : decoded.parts) {
		CHECK(part.time == kStart + Nanoseconds{static_cast<int64_t>(frames) * 1'000'000'000 / sampleRate});
		CHECK(part.frames == std::min(kPacket, 48'500 - frames));
		CHECK(part.format == format);
		frames += part.frames;
	}
	CHECK(frames == 48'500);

	REQUIRE(decoded.planes.size() == layout);
	for (size_t i = 0; i < layout; ++i) {
		// An LFE of AAC holds only the lowest frequencies.
		if (layout >= 6 && i == 3) {
			continue;
		}
		CAPTURE(i);
		REQUIRE(decoded.planes[i].size() == frames);
		float worst = 0.0f;
		for (size_t j = 0; j < frames; ++j) {
			worst = std::max(worst, std::abs(decoded.planes[i][j] - audio[i][j]));
		}
		CHECK(worst < 0.005f);
	}
}

TEST_CASE("A span decoded alone is as in the whole run")
{
	const uint32_t layout = GENERATE(1u, 2u, 3u, 4u, 5u, 6u, 8u);
	const uint32_t sampleRate = GENERATE(44100u, 48000u);
	CAPTURE(layout, sampleRate);
	const size_t frames = sampleRate;
	AudioRing ring;
	pushRun(ring, encodeRun({sampleRate, layout, layout}, softTones(layout, sampleRate, frames)));
	const DecodedSamples whole = decodeSlice(sliceOf(ring));

	size_t parts = 0;
	for (auto from = 0ms; from < 1000ms; from += 250ms) {
		CAPTURE(from);
		const DecodedSamples span = decodeSlice(sliceOf(ring, kStart + from, kStart + from + 250ms));
		REQUIRE(span.parts.size() >= 11);
		CHECK(span.parts.front().time <= kStart + from);
		CHECK(span == sameParts(whole, span));
		parts += span.parts.size();
	}
	CHECK(parts >= whole.parts.size());
}

// The encoder sends some bands as nothing but how loud they are, and a decoder fills them
// with noise that depends on all it decoded before.
TEST_CASE("The noise of a span decoded alone is as loud as in the whole run")
{
	AudioRing ring;
	pushRun(ring, encodeRun(kStereo, program(2, 48000, 48000)));
	const DecodedSamples whole = decodeSlice(sliceOf(ring));
	const DecodedSamples span = decodeSlice(sliceOf(ring, kStart + 400ms, kStart + 700ms));
	const DecodedSamples same = sameParts(whole, span);

	REQUIRE(span.parts.size() >= 14);
	REQUIRE(span.parts == same.parts);
	for (size_t i = 0; i < 2; ++i) {
		double difference = 0.0;
		double before = 0.0;
		double after = 0.0;
		for (size_t j = 0; j < span.planes[i].size(); ++j) {
			difference += std::pow(span.planes[i][j] - same.planes[i][j], 2.0);
			before += std::pow(same.planes[i][j], 2.0);
			after += std::pow(span.planes[i][j], 2.0);
		}
		CHECK(difference < 0.1 * before);
		CHECK(std::abs(after / before - 1.0) < 0.01);
	}
}

TEST_CASE("A run that starts inside a slice is decoded as if it was alone")
{
	const Planes audio = program(2, 48000, 6'000);
	const Encoded first = encodeRun(kStereo, audio);
	// Right after the first one, after a gap, and in place of its end.
	const Nanoseconds start = kStart + GENERATE(125ms, 400ms, 80ms);
	const Encoded second = encodeRun(kStereo, audio, start);
	AudioRing ring;
	pushRun(ring, first);
	const DecodedSamples before = decodeSlice(sliceOf(ring, kStart, start));
	pushRun(ring, second);

	const DecodedSamples both = decodeSlice(sliceOf(ring));
	CHECK(both == joined(before, decodeSlice(sliceOf(second))));
}

TEST_CASE("After a hole in a run the decoder starts again")
{
	const Encoded encoded = encodeRun(kStereo, program(2, 48000, 20'000));
	AudioSlice slice = sliceOf(encoded);
	REQUIRE(slice.packets.size() == 21);
	AudioSlice before = slice;
	before.packets.resize(8);
	AudioSlice after = slice;
	after.packets.erase(after.packets.begin(), after.packets.begin() + 12);
	after.packets.front().preroll = true;

	slice.packets.erase(slice.packets.begin() + 8, slice.packets.begin() + 12);
	slice.packets[8].preroll = true;
	CHECK(decodeSlice(slice) == joined(decodeSlice(before), decodeSlice(after)));
}

TEST_CASE("Priming of several packets goes to one decoder")
{
	AudioSlice slice = sliceOf(encodeRun(kStereo, program(2, 48000, 10'000)));
	const DecodedSamples whole = decodeSlice(slice);
	slice.packets[1].preroll = true;
	slice.packets[2].preroll = true;
	const DecodedSamples rest = decodeSlice(slice);
	CHECK(rest.parts.size() == 8);
	CHECK(rest == sameParts(whole, rest));
}

TEST_CASE("A slice without audio decodes to nothing")
{
	AacDecoder decoder;
	CollectedSamples collected;
	CHECK(decoder.decode({}, collected) == AudioDecodeStatus::Ok);
	CHECK(collected.all.parts.empty());
}

TEST_CASE("The decoder knows the configuration of every run the encoder can make")
{
	const uint32_t sampleRate = GENERATE(96000u, 88200u, 64000u, 48000u, 44100u, 32000u, 24000u, 22050u, 16000u,
					     12000u, 11025u, 8000u, 7350u);
	const uint32_t layout = GENERATE(1u, 2u, 3u, 4u, 5u, 6u, 8u);
	CAPTURE(sampleRate, layout);
	const AudioFormat format{sampleRate, layout, layout};
	const Encoded encoded = encodeRun(format, silence(layout, 3 * kPacket));
	const std::optional<std::array<uint8_t, 5>> config = aacLcConfig(format);
	REQUIRE(config);
	CHECK(std::ranges::equal(encoded.run->config, *config));
	const DecodedSamples decoded = decodeSlice(sliceOf(encoded));
	CHECK(decoded.parts.size() == 3);
	CHECK(decoded.planes == silence(layout, 3 * kPacket));
}

TEST_CASE("A silent packet decodes to silence in every layout")
{
	const uint32_t layout = GENERATE(1u, 2u, 3u, 4u, 5u, 6u, 8u);
	CAPTURE(layout);
	const AudioFormat format{48000, layout, layout};
	Encoded encoded = encodeRun(format, silence(layout, 3 * kPacket));
	for (CollectedAudio::Packet &packet : encoded.packets) {
		packet.data = silentAacPacket(format);
	}
	const DecodedSamples decoded = decodeSlice(sliceOf(encoded));
	CHECK(decoded.parts.size() == 3);
	CHECK(decoded.planes == silence(layout, 3 * kPacket));
}

TEST_CASE("Silent packets among those of a sound change only what is next to them")
{
	const AudioFormat format{48000, 2, 2};
	const std::vector<float> note = tone(440, 0.5, 48000, 12 * kPacket);
	Encoded encoded = encodeRun(format, {note, note});
	const Planes whole = decodeSlice(sliceOf(encoded)).planes;
	// The first packet is the priming, so these last from 4 to 7 packets into the sound.
	for (size_t i = 5; i < 8; ++i) {
		REQUIRE_FALSE(encoded.packets[i].preroll);
		encoded.packets[i].data = silentAacPacket(format);
	}
	const Planes cut = decodeSlice(sliceOf(encoded)).planes;
	for (size_t channel = 0; channel < 2; ++channel) {
		REQUIRE(cut[channel].size() == whole[channel].size());
		const auto from = [&](const Planes &planes, size_t packet) {
			return planes[channel].begin() + static_cast<ptrdiff_t>(packet * kPacket);
		};
		CHECK(std::equal(from(cut, 0), from(cut, 4), from(whole, 0)));
		CHECK(std::all_of(from(cut, 5), from(cut, 7), [](float sample) { return sample == 0; }));
		// Not equal: the decoder makes up the noise the encoder left out, and other each time.
		CHECK(std::equal(from(cut, 8), cut[channel].end(), from(whole, 8),
				 [](float one, float other) { return std::abs(one - other) < 0.01f; }));
	}
}

TEST_CASE("Audio in any other configuration is not decoded")
{
	struct Case {
		std::string what;
		std::vector<uint8_t> config;
	};
	const Case refused = GENERATE(
		Case{"none", {}}, Case{"cut short", {0x11, 0x90, 0x56, 0xe5}},
		Case{"without a word on SBR", {0x11, 0x90}},
		Case{"with bytes after it", {0x11, 0x90, 0x56, 0xe5, 0x00, 0x00}},
		Case{"AAC Main", {0x09, 0x90, 0x56, 0xe5, 0x00}}, Case{"AAC LTP", {0x21, 0x90, 0x56, 0xe5, 0x00}},
		Case{"44.1 kHz", {0x12, 0x10, 0x56, 0xe5, 0x00}}, Case{"mono", {0x11, 0x88, 0x56, 0xe5, 0x00}},
		Case{"channels in the packets", {0x11, 0x80, 0x56, 0xe5, 0x00}},
		Case{"packets of 960 samples", {0x11, 0x94, 0x56, 0xe5, 0x00}},
		Case{"with a core coder", {0x11, 0x92, 0x56, 0xe5, 0x00}},
		Case{"with an extension", {0x11, 0x91, 0x56, 0xe5, 0x00}}, Case{"SBR", {0x11, 0x90, 0x56, 0xe5, 0x98}},
		Case{"SBR first", {0x29, 0x91, 0x88, 0x00, 0x00}});
	CAPTURE(refused.what);
	const Encoded encoded = encodeRun(kStereo, silence(2, 3 * kPacket));
	AudioRun run = *encoded.run;
	run.config = refused.config;
	AacDecoder decoder;
	CollectedSamples collected;
	CHECK(decoder.decode(sliceOf({std::make_shared<const AudioRun>(run), encoded.packets}), collected) ==
	      AudioDecodeStatus::Unsupported);
	CHECK(collected.all.parts.empty());
}

TEST_CASE("Audio that is not what the decoder is for is not decoded")
{
	const Encoded encoded = encodeRun(kStereo, silence(2, 3 * kPacket));
	AudioSlice slice;
	AudioRun run = *encoded.run;
	SECTION("in a format that is none")
	{
		run.format = GENERATE(AudioFormat{44100, 2, 2}, AudioFormat{44056, 2, 2}, AudioFormat{48000, 1, 1});
		slice = sliceOf({std::make_shared<const AudioRun>(run), encoded.packets});
		REQUIRE(slice.run() != nullptr);
	}
	SECTION("of another codec")
	{
		run.codec = static_cast<AudioCodec>(1);
		slice = sliceOf({std::make_shared<const AudioRun>(run), encoded.packets});
		REQUIRE(slice.run() != nullptr);
	}
	SECTION("without a run")
	{
		slice = sliceOf(encoded);
		slice.packets.front().data = encoded.packets.front().data;
		slice.packets.resize(1);
		slice.blocks.clear();
	}
	AacDecoder decoder;
	CollectedSamples collected;
	CHECK(decoder.decode(slice, collected) == AudioDecodeStatus::Unsupported);
	CHECK(collected.all.parts.empty());
}

TEST_CASE("A packet that is not what its run says ends the slice")
{
	struct Case {
		std::string what;
		AudioFormat format;
		std::vector<uint8_t> packet;
	};
	const Case broken = GENERATE(
		Case{"noise", kStereo, std::vector<uint8_t>(300, 0xa5)},
		Case{"no audio", kMono, Bits().put(kEnd, 3).bytes()}, Case{"half a packet", kStereo, {0x20, 0x00}},
		Case{"a reserved bit", kMono, silentPacket(kSingleChannel, 1)},
		Case{"two frames", kMono, twice(silentPacket(kSingleChannel))},
		Case{"more bytes than a packet has", kMono, padded(silentPacket(kSingleChannel), 769)},
		Case{"a header with another rate", kStereo, adtsPacket(4, 2).put(kEnd, 3).bytes()},
		Case{"a header with other channels", kStereo, adtsPacket(3, 1).put(kEnd, 3).bytes()},
		Case{"channels the run does not have", kMono, packetWithLayout(false)},
		Case{"channels in other places", kStereo, packetWithLayout(true)},
		Case{"samples that are not finite", kMono, overflowingPacket(kSingleChannel)},
		Case{"such samples in one channel", kStereo, overflowingPacket(kChannelPair)});
	CAPTURE(broken.what);
	const Encoded encoded = runWith(broken.format, broken.packet);
	AacDecoder decoder;
	CollectedSamples collected;
	CHECK(decoder.decode(sliceOf(encoded), collected) == AudioDecodeStatus::InvalidData);
	// What came before it is good, and nothing comes after it.
	CHECK(collected.all.parts.size() == 2);
	CHECK(collected.all.planes == silence(broken.format.channels, 2 * kPacket));

	// The same as pre-roll.
	AudioSlice slice = sliceOf(encoded);
	slice.packets.erase(slice.packets.begin(), slice.packets.begin() + 3);
	slice.packets.front().preroll = true;
	CollectedSamples none;
	CHECK(decoder.decode(slice, none) == AudioDecodeStatus::InvalidData);
	CHECK(none.all.parts.empty());

	// It leaves nothing behind.
	const AudioSlice good = sliceOf(encodeRun(kStereo, program(2, 48000, 5'000)));
	CollectedSamples again;
	CHECK(decoder.decode(good, again) == AudioDecodeStatus::Ok);
	CHECK(again.all == decodeSlice(good));
}

TEST_CASE("A first packet cannot turn SBR on")
{
	const AudioFormat format = GENERATE(kMono, kStereo);
	Encoded encoded = encodeRun(format, silence(format.channels, 3 * kPacket));
	AacDecoder decoder;
	CollectedSamples collected;
	SECTION("by itself")
	{
		Bits element;
		putSilentElement(element, format.channels == 1 ? kSingleChannel : kChannelPair);
		encoded.packets.front().data = withSbr(element);
		CHECK(decoder.decode(sliceOf(encoded), collected) == AudioDecodeStatus::Ok);
		CHECK(collected.all.planes == silence(format.channels, 3 * kPacket));
	}
	SECTION("with a header, which does away with the configuration")
	{
		encoded.packets.front().data = withSbr(adtsPacket(3, format.channels));
		CHECK(decoder.decode(sliceOf(encoded), collected) == AudioDecodeStatus::InvalidData);
		CHECK(collected.all.parts.empty());
	}
}

TEST_CASE("A packet can have more in it than the audio")
{
	Bits element;
	putSilentElement(element, kSingleChannel);
	struct Case {
		std::string what;
		AudioFormat format;
		std::vector<uint8_t> packet;
	};
	const Case odd =
		GENERATE_COPY(Case{"the largest size", kMono, padded(silentPacket(kSingleChannel), 768)},
			      Case{"the largest size for two", kStereo, padded(silentPacket(kChannelPair), 1536)},
			      Case{"SBR that nothing announced", kMono, withSbr(element)},
			      Case{"a header that is right", kStereo, adtsPacket(3, 2).put(kEnd, 3).bytes()},
			      Case{"the channels it has", kStereo, packetWithLayout(false)});
	CAPTURE(odd.what);
	const DecodedSamples decoded = decodeSlice(sliceOf(runWith(odd.format, odd.packet)));
	CHECK(decoded.parts.size() == 5);
	CHECK(decoded.planes == silence(odd.format.channels, 5 * kPacket));
}

TEST_CASE("A packet of a size that AAC does not have ends the slice")
{
	AudioSlice slice = sliceOf(encodeRun(kStereo, silence(2, 5 * kPacket)));
	const std::vector<uint8_t> tooLong(2 * 768 + 1);
	AudioDecodeStatus expected = AudioDecodeStatus::InvalidData;
	size_t heard = 2;
	SECTION("no samples")
	{
		slice.packets[3].samples = 0;
	}
	SECTION("too many samples")
	{
		slice.packets[3].samples = 1025;
	}
	SECTION("the most samples there are")
	{
		slice.packets[3].samples = 1024;
		expected = AudioDecodeStatus::Ok;
		heard = 5;
	}
	SECTION("no samples, before what is heard")
	{
		slice.packets.erase(slice.packets.begin(), slice.packets.begin() + 3);
		slice.packets.front().preroll = true;
		slice.packets.front().samples = 0;
		heard = 0;
	}
	SECTION("no bytes")
	{
		slice.packets[3].data = {};
	}
	SECTION("too many bytes")
	{
		slice.packets[3].data = tooLong;
	}
	AacDecoder decoder;
	CollectedSamples collected;
	CHECK(decoder.decode(slice, collected) == expected);
	CHECK(collected.all.parts.size() == heard);
}

TEST_CASE("Damaged packets only ever give out sound samples")
{
	// Checks each packet while it is there, all of it.
	class Checked final : public DecodedAudioSink {
	public:
		explicit Checked(const AudioFormat &format) : format_(format) {}

		void take(const DecodedAudio &audio) noexcept override
		{
			++taken;
			sound = sound && audio.format == format_ && audio.planes.size() == format_.channels &&
				audio.frames > 0 && audio.frames <= kPacket;
			for (const float *plane : audio.planes) {
				sound = sound && std::ranges::all_of(std::span(plane, audio.frames), [](float sample) {
						return std::isfinite(sample);
					});
			}
		}

		size_t taken = 0;
		bool sound = true;

	private:
		AudioFormat format_;
	};

	const uint32_t layout = GENERATE(1u, 2u, 6u);
	CAPTURE(layout);
	const AudioFormat format{48000, layout, layout};
	Encoded encoded = encodeRun(format, program(layout, 48000, 30'000));
	AudioSlice slice = sliceOf(encoded);
	uint32_t state = 1;
	const auto below = [&state](size_t limit) {
		state = state * 1'664'525 + 1'013'904'223;
		return static_cast<size_t>(state >> 8) % limit;
	};
	AacDecoder decoder;
	Checked checked(format);
	size_t refused = 0;
	for (int i = 0; i < 300; ++i) {
		AudioSlice damaged = slice;
		const size_t first = below(slice.packets.size() - 4);
		damaged.packets.assign(slice.packets.begin() + static_cast<std::ptrdiff_t>(first),
				       slice.packets.begin() + static_cast<std::ptrdiff_t>(first) + 4);
		damaged.packets.front().preroll = true;
		std::vector<uint8_t> data(damaged.packets[2].data.begin(), damaged.packets[2].data.end());
		for (size_t j = below(4) + 1; j > 0; --j) {
			data[below(data.size())] = static_cast<uint8_t>(below(256));
		}
		data.resize(data.size() - below(2) * below(data.size()));
		damaged.packets[2].data = data;
		const AudioDecodeStatus status = decoder.decode(damaged, checked);
		REQUIRE((status == AudioDecodeStatus::Ok || status == AudioDecodeStatus::InvalidData));
		refused += status == AudioDecodeStatus::InvalidData ? 1 : 0;
	}
	CHECK(checked.sound);
	CHECK(refused > 30);
	CHECK(checked.taken > 300);
}

TEST_CASE("The AAC decoder reports that memory ran out")
{
	const AudioSlice slice = sliceOf(encodeRun(kStereo, program(2, 48000, 5'000)));
	const DecodedSamples whole = decodeSlice(slice);
	AacDecoder decoder;
	SECTION("on opening")
	{
		const size_t most = GENERATE(16u, 80u, 256u, 700u, 1024u, 4096u, 16'384u, 65'536u);
		CAPTURE(most);
		CollectedSamples collected;
		av_max_alloc(most);
		const AudioDecodeStatus status = decoder.decode(slice, collected);
		av_max_alloc(INT_MAX);
		CHECK(status == AudioDecodeStatus::OutOfMemory);
		CHECK(collected.all.parts.empty());
	}
	SECTION("on decoding")
	{
		class Starved final : public DecodedAudioSink {
		public:
			void take(const DecodedAudio &) noexcept override
			{
				++taken;
				av_max_alloc(16);
			}

			size_t taken = 0;
		};
		Starved starved;
		const AudioDecodeStatus status = decoder.decode(slice, starved);
		av_max_alloc(INT_MAX);
		CHECK(status == AudioDecodeStatus::OutOfMemory);
		CHECK(starved.taken == 1);
	}
	CollectedSamples collected;
	CHECK(decoder.decode(slice, collected) == AudioDecodeStatus::Ok);
	CHECK(collected.all == whole);
}

TEST_CASE("The AAC decoder allocates nothing of ours")
{
	if (!kAllocationHooks) {
		return;
	}
	class Count final : public DecodedAudioSink {
	public:
		void take(const DecodedAudio &audio) noexcept override { frames += audio.frames; }
		size_t frames = 0;
	};
	const AudioSlice slice = sliceOf(encodeRun(kStereo, program(2, 48000, 48'000)));
	AacDecoder decoder;
	Count count;
	AudioDecodeStatus status = AudioDecodeStatus::Unsupported;
	size_t allocations = 0;
	{
		const AllocationCounter counter;
		status = decoder.decode(slice, count);
		allocations = counter.count();
	}
	CHECK(status == AudioDecodeStatus::Ok);
	CHECK(count.frames == 48'000);
	CHECK(allocations == 0);
}
