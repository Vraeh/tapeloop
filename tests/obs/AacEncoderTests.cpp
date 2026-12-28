// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "AacAudio.hpp"
#include "AllocationCounter.hpp"
#include "FakeAudioEncoder.hpp"

#include "core/AudioRun.hpp"
#include "core/CapturedAudio.hpp"
#include "core/EncoderPolicy.hpp"
#include "decode/AacEncoder.hpp"
#include "decode/FFmpegHeaders.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

extern "C" {
#include <libavutil/log.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <numbers>
#include <random>
#include <span>
#include <vector>

using namespace std::chrono_literals;
using tapeloop::AudioCodec;
using tapeloop::AudioEncodeStatus;
using tapeloop::AudioFormat;
using tapeloop::AudioPacketSink;
using tapeloop::AudioRun;
using tapeloop::EncodedAudioPacket;
using tapeloop::Nanoseconds;
using tapeloop::replayAudioBitrateKbps;
using tapeloop::decode::AacEncoder;
using tapeloop::test::AllocationCounter;
using tapeloop::test::AllocationFailure;
using tapeloop::test::CollectedAudio;
using tapeloop::test::DecodedPart;
using tapeloop::test::DecodedSamples;
using tapeloop::test::decodeSlice;
using tapeloop::test::Encoded;
using tapeloop::test::encodePart;
using tapeloop::test::encodeRun;
using tapeloop::test::encodeSilence;
using tapeloop::test::kAllocationFailures;
using tapeloop::test::kAllocationHooks;
using tapeloop::test::kStart;
using tapeloop::test::Planes;
using tapeloop::test::program;
using tapeloop::test::silence;
using tapeloop::test::sliceOf;
using tapeloop::test::tone;

namespace {

constexpr AudioFormat kStereo{48000, 2, 2};
constexpr int64_t kPacket = 1024;
constexpr size_t kLfe = 3;

// The amplitude of one frequency in these samples.
double amplitudeOf(double frequency, std::span<const float> samples, uint32_t sampleRate)
{
	double real = 0.0;
	double imaginary = 0.0;
	for (size_t i = 0; i < samples.size(); ++i) {
		const double angle = 2.0 * std::numbers::pi * frequency * static_cast<double>(i) / sampleRate;
		// A window that lets no tone leak into another.
		const double window = 1.0 - std::cos(2.0 * std::numbers::pi * static_cast<double>(i) /
						     static_cast<double>(samples.size()));
		real += window * samples[i] * std::cos(angle);
		imaginary += window * samples[i] * std::sin(angle);
	}
	return 2.0 * std::hypot(real, imaginary) / static_cast<double>(samples.size());
}

} // namespace

TEST_CASE("Every channel of OBS's layouts comes back as itself")
{
	struct Case {
		uint32_t layout;
		// The channelConfiguration of the AudioSpecificConfig.
		int number;
		// Whether the channel after the first three goes as an LFE.
		bool lfe;
	};
	const Case expected = GENERATE(Case{1, 1, false}, Case{2, 2, false}, Case{3, 3, false}, Case{4, 4, false},
				       Case{5, 5, false}, Case{6, 6, true}, Case{8, 7, true});
	const uint32_t sampleRate = GENERATE(44100u, 48000u);
	CAPTURE(expected.layout, sampleRate);
	const AudioFormat format{sampleRate, expected.layout, expected.layout};
	std::vector<double> frequencies;
	Planes audio;
	for (size_t i = 0; i < format.channels; ++i) {
		// An LFE of AAC holds only the lowest frequencies.
		const bool low = expected.lfe && i == kLfe;
		frequencies.push_back(low ? 90.0 : 700.0 + 430.0 * static_cast<double>(i));
		audio.push_back(tone(frequencies.back(), 0.2, sampleRate, sampleRate));
	}

	AacEncoder encoder;
	const Encoded encoded = encodeRun(encoder, format, audio);
	CHECK(encoded.run->codec == AudioCodec::AacLc);
	CHECK(encoded.run->format == format);
	CHECK(encoded.run->start == kStart);
	const std::vector<uint8_t> &config = encoded.run->config;
	REQUIRE(config.size() == 5);
	CHECK(config[0] >> 3 == 2);
	CHECK((config[1] >> 3 & 0xf) == expected.number);

	const DecodedSamples decoded = decodeSlice(sliceOf(encoded));
	REQUIRE(decoded.planes.size() == format.channels);
	for (size_t plane = 0; plane < format.channels; ++plane) {
		// Half a second, away from where the tones start and end.
		const std::span<const float> samples =
			std::span(decoded.planes[plane]).subspan(sampleRate / 4, sampleRate / 2);
		for (size_t i = 0; i < format.channels; ++i) {
			CAPTURE(plane, i);
			const double amplitude = amplitudeOf(frequencies[i], samples, sampleRate);
			CHECK(std::abs(amplitude - (i == plane ? 0.2 : 0.0)) < 0.01);
		}
	}
}

TEST_CASE("A click comes back at its time within a sample")
{
	const uint32_t sampleRate = GENERATE(44100u, 48000u);
	// In the first frame, on either side of a border between two, and in the last one,
	// which is short.
	const size_t at = GENERATE(size_t{0}, size_t{700}, size_t{4095}, size_t{4096}, size_t{9900});
	CAPTURE(sampleRate, at);
	Planes audio = silence(2, 10'000);
	audio[0][at] = 0.9f;
	audio[1][at] = 0.9f;

	AacEncoder encoder;
	const Encoded encoded = encodeRun(encoder, {sampleRate, 2, 2}, audio);
	const DecodedSamples decoded = decodeSlice(sliceOf(encoded));
	const Nanoseconds sample{1'000'000'000 / sampleRate};
	REQUIRE(decoded.planes.size() == 2);
	for (const std::vector<float> &plane : decoded.planes) {
		const auto loudest = std::max_element(plane.begin(), plane.end(),
						      [](float a, float b) { return std::abs(a) < std::abs(b); });
		CHECK(std::abs(*loudest) > 0.5f);
		const auto index = static_cast<size_t>(loudest - plane.begin());
		// All parts but the last are whole packets.
		const DecodedPart &part = decoded.parts[index / 1024];
		const Nanoseconds heard = part.time + static_cast<int64_t>(index % 1024) * sample;
		const Nanoseconds clicked = kStart + Nanoseconds{static_cast<int64_t>(at) * 1'000'000'000 / sampleRate};
		CHECK(std::chrono::abs(heard - clicked) <= sample);
	}
}

TEST_CASE("The packets of a run play what went in and no more")
{
	struct Case {
		uint32_t frames;
		// Before finish() and in all.
		size_t before;
		size_t after;
		uint32_t last;
	};
	const Case expected = GENERATE(Case{0, 0, 0, 0}, Case{1, 0, 2, 1}, Case{1023, 0, 2, 1023},
				       Case{1024, 0, 2, 1024}, Case{1025, 0, 3, 1}, Case{2047, 0, 3, 1023},
				       Case{2048, 1, 3, 1024}, Case{2049, 1, 4, 1}, Case{5000, 3, 6, 904});
	const uint32_t sampleRate = GENERATE(44100u, 48000u);
	CAPTURE(expected.frames, sampleRate);
	AacEncoder encoder;
	CollectedAudio audio;
	REQUIRE(encoder.start({sampleRate, 2, 2}, kStart) == AudioEncodeStatus::Ok);
	REQUIRE(encodeSilence(encoder, expected.frames, audio) == AudioEncodeStatus::Ok);
	CHECK(audio.packets.size() == expected.before);
	CHECK(encoder.run() != nullptr);

	REQUIRE(encoder.finish(audio) == AudioEncodeStatus::Ok);
	CHECK(encoder.run() == nullptr);
	REQUIRE(audio.packets.size() == expected.after);
	int64_t next = -kPacket;
	for (const CollectedAudio::Packet &packet : audio.packets) {
		CHECK(packet.preroll == (next < 0));
		CHECK(packet.time == kStart + Nanoseconds{next * 1'000'000'000 / sampleRate});
		CHECK_FALSE(packet.data.empty());
		next += packet.samples;
	}
	if (!audio.packets.empty()) {
		CHECK(next == expected.frames);
		CHECK(audio.packets.front().samples == kPacket);
		CHECK(audio.packets.back().samples == expected.last);
	}
}

TEST_CASE("The AAC packets do not depend on how the audio is cut up")
{
	const Planes audio = program(2, 48000, 10'000);
	AacEncoder encoder;
	const std::vector<CollectedAudio::Packet> whole = encodeRun(encoder, kStereo, audio).packets;
	REQUIRE(whole.size() == 11);

	const std::vector<size_t> calls = GENERATE(std::vector<size_t>{10'000}, std::vector<size_t>{9'999, 1},
						   std::vector<size_t>{1, 479, 0, 1024, 1025, 3, 5000, 1023, 1445},
						   std::vector<size_t>(625, 16));
	CollectedAudio collected;
	REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
	size_t at = 0;
	for (const size_t frames : calls) {
		REQUIRE(encodePart(encoder, audio, at, frames, collected) == AudioEncodeStatus::Ok);
		at += frames;
	}
	REQUIRE(at == 10'000);
	REQUIRE(encoder.finish(collected) == AudioEncodeStatus::Ok);
	CHECK(collected.packets == whole);
}

TEST_CASE("A second AAC run has nothing of the first")
{
	constexpr AudioFormat kMono{44100, 1, 1};
	const Planes audio = program(1, 44100, 5'000);
	AacEncoder fresh;
	const Encoded alone = encodeRun(fresh, kMono, audio, 1s);

	AacEncoder encoder;
	CollectedAudio collected;
	REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
	const std::shared_ptr<const AudioRun> first = encoder.run();
	REQUIRE(encodePart(encoder, program(2, 48000, 3'500), 0, 3'500, collected) == AudioEncodeStatus::Ok);
	CHECK(collected.packets.size() == 2);
	if (GENERATE(true, false)) {
		REQUIRE(encoder.finish(collected) == AudioEncodeStatus::Ok);
		CHECK(collected.packets.size() == 5);
	}
	const Encoded second = encodeRun(encoder, kMono, audio, 1s);

	CHECK(second.run->format == kMono);
	CHECK(second.run->start == 1s);
	CHECK(second.run->config == alone.run->config);
	CHECK(second.packets == alone.packets);
	CHECK(first->format == kStereo);
	CHECK(first->start == kStart);
	CHECK(first->config != second.run->config);
}

TEST_CASE("The AAC of a layout takes the bitrate that is planned for it")
{
	const uint32_t layout = GENERATE(1u, 2u, 3u, 4u, 5u, 6u, 8u);
	const uint32_t sampleRate = GENERATE(44100u, 48000u);
	CAPTURE(layout, sampleRate);
	constexpr size_t kSeconds = 5;
	AacEncoder encoder;
	const Encoded encoded =
		encodeRun(encoder, {sampleRate, layout, layout}, program(layout, sampleRate, kSeconds * sampleRate));
	size_t bytes = 0;
	for (const CollectedAudio::Packet &packet : encoded.packets) {
		bytes += packet.data.size();
	}
	const double kbps = static_cast<double>(bytes) * 8.0 / 1000.0 / static_cast<double>(kSeconds);
	const auto planned = static_cast<double>(replayAudioBitrateKbps(layout));
	CAPTURE(kbps, planned);
	CHECK(kbps < planned * 1.05);
	CHECK(kbps > planned * 0.9);
}

TEST_CASE("The AAC encoder refuses a format it does not have")
{
	const AudioFormat refused = GENERATE(AudioFormat{44056, 2, 2}, AudioFormat{0, 2, 2}, AudioFormat{192000, 2, 2},
					     AudioFormat{48000, 7, 7}, AudioFormat{48000, 3, 2},
					     AudioFormat{48000, 0, 0});
	CAPTURE(refused.sampleRate, refused.channels, refused.layout);
	AacEncoder encoder;
	CollectedAudio audio;
	CHECK(encoder.start(refused, kStart) == AudioEncodeStatus::Unsupported);
	CHECK(encoder.run() == nullptr);

	// In place of a run too, which is over.
	REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
	CHECK(encoder.start(refused, kStart) == AudioEncodeStatus::Unsupported);
	CHECK(encoder.run() == nullptr);
	CHECK(encodeSilence(encoder, 5000, audio) == AudioEncodeStatus::Failed);
	CHECK(encoder.finish(audio) == AudioEncodeStatus::Failed);
	CHECK(audio.packets.empty());

	REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
	CHECK(encoder.run() != nullptr);
}

TEST_CASE("A failed call to the AAC encoder ends the run")
{
	AacEncoder encoder;
	CollectedAudio audio;
	CHECK(encoder.run() == nullptr);
	CHECK(encodeSilence(encoder, 1024, audio) == AudioEncodeStatus::Failed);
	CHECK(encoder.finish(audio) == AudioEncodeStatus::Failed);

	// These two stop before FFmpeg, which has no packet to make of so few samples.
	SECTION("with a plane short")
	{
		REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
		CHECK(encodePart(encoder, silence(1, 100), 0, 100, audio) == AudioEncodeStatus::Failed);
	}
	SECTION("with a plane too many")
	{
		REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
		CHECK(encodePart(encoder, silence(3, 100), 0, 100, audio) == AudioEncodeStatus::Failed);
	}
	SECTION("with samples that are not finite")
	{
		const float broken =
			GENERATE(std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity());
		Planes samples = silence(2, 5000);
		samples[1][500] = broken;
		REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
		CHECK(encodePart(encoder, samples, 0, 5000, audio) == AudioEncodeStatus::Failed);
	}
	SECTION("with samples that are not finite, found at the end")
	{
		Planes samples = silence(2, 700);
		samples[0][500] = std::numeric_limits<float>::quiet_NaN();
		REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
		REQUIRE(encodePart(encoder, samples, 0, 700, audio) == AudioEncodeStatus::Ok);
		CHECK(encoder.finish(audio) == AudioEncodeStatus::Failed);
	}
	CHECK(encoder.run() == nullptr);
	CHECK(encodeSilence(encoder, 1024, audio) == AudioEncodeStatus::Failed);
	CHECK(encoder.finish(audio) == AudioEncodeStatus::Failed);

	// The next run is as good as any.
	const Encoded next = encodeRun(encoder, kStereo, silence(2, 5000));
	CHECK(next.packets.size() == 6);
}

TEST_CASE("The AAC encoder takes finite samples of any size")
{
	// What a filter whose feedback runs away can send. FFmpeg alone never comes back from most
	// of these, so without the bound it is the time limit of ctest that ends the test.
	struct Signal {
		const char *name;
		float (*sample)(size_t frame, uint32_t channel, float noise, float peak);
	};
	const Signal signal = GENERATE(values<Signal>({
		{"noise",
		 [](size_t, uint32_t, float noise, float peak) {
			 return noise * peak;
		 }},
		{"random signs",
		 [](size_t, uint32_t, float noise, float peak) {
			 return std::copysign(peak, noise);
		 }},
		{"alternating signs",
		 [](size_t frame, uint32_t, float, float peak) {
			 return frame % 2 == 0 ? peak : -peak;
		 }},
		{"one loud channel",
		 [](size_t, uint32_t channel, float noise, float peak) {
			 return channel == 0 ? std::copysign(peak, noise) : 0.0f;
		 }},
		{"a jump from silence",
		 [](size_t frame, uint32_t, float noise, float peak) {
			 return frame < 5000 ? 0.0f : std::copysign(peak, noise);
		 }},
		{"a jump from denormals",
		 [](size_t frame, uint32_t, float noise, float peak) {
			 return std::copysign(frame < 5000 ? std::numeric_limits<float>::denorm_min() : peak, noise);
		 }},
	}));
	const float peak = GENERATE(1e6f, std::numeric_limits<float>::max());
	const uint32_t layout = GENERATE(1u, 2u, 6u, 8u);
	const uint32_t sampleRate = GENERATE(44100u, 48000u);
	CAPTURE(signal.name, peak, layout, sampleRate);

	std::minstd_rand random;
	std::uniform_real_distribution<float> noise(-1.0f, 1.0f);
	Planes audio = silence(layout, 12'000);
	for (size_t frame = 0; frame < audio.front().size(); ++frame) {
		for (uint32_t channel = 0; channel < layout; ++channel) {
			audio[channel][frame] = signal.sample(frame, channel, noise(random), peak);
		}
	}
	AacEncoder encoder;
	const Encoded encoded = encodeRun(encoder, {sampleRate, layout, layout}, audio);
	CHECK(encoded.packets.size() == 13);
	for (const CollectedAudio::Packet &packet : encoded.packets) {
		// AAC allows 6144 bits for each channel.
		CHECK(packet.data.size() <= size_t{768} * layout);
	}
}

TEST_CASE("A sound over full scale is encoded without cutting its peaks")
{
	// FFmpeg turns it down as a whole. Cut at full scale it would be nearly a square wave, with
	// a third of the tone again at three times its frequency.
	AacEncoder encoder;
	const Encoded encoded = encodeRun(encoder, {48000, 1, 1}, {tone(1000.0, 10.0, 48000, 48000)});
	const DecodedSamples decoded = decodeSlice(sliceOf(encoded));
	REQUIRE(decoded.planes.size() == 1);
	const std::span<const float> samples = std::span(decoded.planes[0]).subspan(12'000, 24'000);
	const double loudness = amplitudeOf(1000.0, samples, 48000);
	const double overtone = amplitudeOf(3000.0, samples, 48000);
	CAPTURE(loudness, overtone);
	CHECK(loudness > 0.8);
	CHECK(overtone < 0.01 * loudness);
}

TEST_CASE("The AAC encoder prints only what goes wrong")
{
	// FFmpeg has one callback for the whole process and gives it no pointer of ours.
	static int printed;
	printed = 0;
	av_log_set_callback([](void *, int level, const char *, va_list) noexcept {
		// What FFmpeg's own callback goes by.
		printed += level <= av_log_get_level();
	});
	const uint32_t layout = GENERATE(1u, 2u, 6u, 8u);
	CAPTURE(layout);
	{
		AacEncoder encoder;
		encodeRun(encoder, {48000, layout, layout}, program(layout, 48000, 5000));
		encodeRun(encoder, {48000, layout, layout}, program(layout, 48000, 5000));
	}
	CHECK(printed == 0);
	{
		AacEncoder encoder;
		CollectedAudio audio;
		REQUIRE(encoder.start({48000, 1, 1}, kStart) == AudioEncodeStatus::Ok);
		const std::vector<float> plane(5000, std::numeric_limits<float>::quiet_NaN());
		const std::array<const float *, 1> planes{plane.data()};
		CHECK(encoder.encode(planes, 5000, audio) == AudioEncodeStatus::Failed);
	}
	CHECK(printed > 0);
	av_log_set_callback(av_log_default_callback);
}

TEST_CASE("The AAC encoder reports that memory ran out")
{
	AacEncoder encoder;
	CollectedAudio audio;

	SECTION("for FFmpeg, on opening")
	{
		av_max_alloc(4096);
		const AudioEncodeStatus status = encoder.start(kStereo, kStart);
		av_max_alloc(INT_MAX);
		CHECK(status == AudioEncodeStatus::OutOfMemory);
	}
	SECTION("for FFmpeg, on encoding")
	{
		REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
		av_max_alloc(16);
		const AudioEncodeStatus status = encodeSilence(encoder, 5000, audio);
		av_max_alloc(INT_MAX);
		CHECK(status == AudioEncodeStatus::OutOfMemory);
	}
	SECTION("for the run")
	{
		if (!kAllocationFailures) {
			return;
		}
		size_t failed = 0;
		AudioEncodeStatus status = AudioEncodeStatus::Failed;
		bool triggered = true;
		while (triggered) {
			const AllocationFailure failure(failed);
			status = encoder.start(kStereo, kStart);
			triggered = failure.triggered();
			if (triggered) {
				++failed;
				CHECK(status == AudioEncodeStatus::OutOfMemory);
				CHECK(encoder.run() == nullptr);
			}
		}
		CHECK(failed > 0);
		CHECK(status == AudioEncodeStatus::Ok);
		return;
	}
	CHECK(encoder.run() == nullptr);
	CHECK(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);
}

TEST_CASE("The AAC encoder allocates nothing of ours once it runs")
{
	if (!kAllocationHooks) {
		return;
	}
	class Count final : public AudioPacketSink {
	public:
		void take(const EncodedAudioPacket &) noexcept override { ++packets; }
		size_t packets = 0;
	};
	const Planes audio = program(2, 48000, 480);
	const std::array<const float *, 2> planes{audio[0].data(), audio[1].data()};
	AacEncoder encoder;
	Count sink;
	REQUIRE(encoder.start(kStereo, kStart) == AudioEncodeStatus::Ok);

	int failed = 0;
	size_t allocations = 0;
	{
		const AllocationCounter counter;
		for (int i = 0; i < 1000; ++i) {
			if (encoder.encode(planes, 480, sink) != AudioEncodeStatus::Ok) {
				++failed;
			}
		}
		allocations = counter.count();
	}
	CHECK(failed == 0);
	CHECK(sink.packets == 467);
	CHECK(allocations == 0);
}
